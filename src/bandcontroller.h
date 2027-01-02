#ifndef BANDCONTROLLER_H
#define BANDCONTROLLER_H

#include <QDBusConnection>
#include <QDBusServiceWatcher>
#include <QFileSystemWatcher>
#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QTimer>

#include <functional>

class QSocketNotifier;

// A one-shot alarm on the wall clock. The real one is a timerfd; tests swap
// in a fake so they can fire it by hand.
class BandTimer : public QObject
{
    Q_OBJECT

public:
    explicit BandTimer(QObject *parent = nullptr) : QObject(parent) {}

    // Fire once at the absolute wall-clock time, in ms since the epoch.
    virtual void arm(qint64 wallMs) = 0;
    virtual void disarm() = 0;
    virtual bool armed() const = 0;

signals:
    // clockWasSet is true when the wall clock was set while the alarm was
    // pending: the due time has to be worked out again.
    void fired(bool clockWasSet);
};

// CLOCK_REALTIME_ALARM timerfd, the same way RadioSyncScheduler holds one:
// no descriptor exists while nothing is armed.
class TimerFdAlarm : public BandTimer
{
    Q_OBJECT

public:
    explicit TimerFdAlarm(QObject *parent = nullptr);
    ~TimerFdAlarm() override;

    void arm(qint64 wallMs) override;
    void disarm() override;
    bool armed() const override { return m_armed; }

private slots:
    void onTimerEvents();

private:
    bool open();
    void close();

    int m_timerFd = -1;
    int m_epollFd = -1;
    QSocketNotifier *m_notifier = nullptr;
    bool m_wakesFromSuspend = false;
    bool m_armed = false;
    qint64 m_atMs = 0;
};

struct BandAlarmInfo
{
    // False when the alarm times could not be read (or are out of date):
    // the next alarm is then unknown, and BAND must not guess.
    bool known = false;
    // Epoch seconds of the next user alarm; 0 when there is none.
    qint64 nextEpoch = 0;
};

// Keeps the epoch of the next user alarm, which the existing alarm-presence
// cache does not have. It reads timed's get_alarm_triggers (a{uu}: cookie ->
// epoch seconds) and reads it again when an alarm changes.
class TimedAlarmWatcher : public QObject
{
    Q_OBJECT

public:
    explicit TimedAlarmWatcher(const QDBusConnection &bus,
                               QObject *parent = nullptr);

    void start();
    // The smallest trigger after nowEpoch. A trigger that is already in the
    // past means the cache is out of date: it reports unknown and reads the
    // times again.
    BandAlarmInfo info(qint64 nowEpoch);

signals:
    void changed();

private slots:
    void refresh();
    void onServiceUnregistered();

private:
    void parseReply(const QDBusMessage &reply);

    QDBusConnection m_bus;
    QDBusServiceWatcher m_serviceWatcher;
    bool m_known = false;
    bool m_pending = false;
    bool m_dirty = false;
    QList<qint64> m_triggers;
};

class BandController : public QObject
{
    Q_OBJECT

public:
    enum class State {
        Disabled,
        Armed,
        WaitingIdle,
        Entering,
        Failed,
        Suppressed
    };

    struct Paths
    {
        // Policy and the last entry, a JSON file next to the other powerd
        // settings.
        QString statePath;
        // Holds the request file the root helper reads and the abort file
        // it writes.
        QString requestDir = QStringLiteral("/run/bolide/band");
        QString exitLog =
            QStringLiteral("/var/lib/bolide-power-saver/exit.log");
        QString helper = QStringLiteral("/usr/libexec/bolide-band-enter");
        QString exitHook = QStringLiteral("/usr/libexec/bolide-band-exit");
        // Present only on a watch whose MCU firmware has the BAND heart rate
        // patch (POWER_SAVER_MCU_PLAN.md 2.13.31); without it the request
        // does not mention heart rate and the toggle is not offered.
        QString heartRateMarker =
            QStringLiteral("/var/lib/bolide-power-saver/band-hr-ok");
        QStringList unitFiles = {
            QStringLiteral("/lib/systemd/system/bolide-band-enter.service"),
            QStringLiteral("/usr/lib/systemd/system/bolide-band-enter.service"),
            QStringLiteral("/etc/systemd/system/bolide-band-enter.service")};

        // Every system path moved below root, for tests.
        static Paths underRoot(const QString &root, const QString &statePath);
    };

    struct Policy
    {
        bool enabled = true;
        int bedtimeMinute = 22 * 60;
        int wakeMinute = 8 * 60;
        int minBatteryPercent = 10;
        // Keep recording heart rate while the AP is off. The MCU has one
        // persisted switch for NORMAL and BAND, so a BAND entry with this
        // off turns it off and the exit hook turns it back on.
        bool heartRate = false;
        // Let a wrist lift light the BAND face. Off means only the side
        // button does, which also costs less battery. Like heart rate it is a
        // switch the MCU keeps, so the exit hook turns it back on.
        bool tiltToWake = false;
        int idleBeforeEnterS = 600;
    };

    // What powerd knows about the rest of the watch. The defaults are
    // cautious: every one of them vetoes BAND.
    struct Probes
    {
        std::function<bool()> displayOn;
        std::function<bool()> leaseActive;
        std::function<bool()> chargerPresent;
        // Negative when unknown.
        std::function<int()> batteryPercent;
        std::function<BandAlarmInfo(qint64 nowEpoch)> alarm;
    };

    struct Window
    {
        bool valid = false;
        qint64 startMs = 0;
        qint64 endMs = 0;
    };

    explicit BandController(const Paths &paths, QObject *parent = nullptr);
    ~BandController() override;

    // Wall clock and CLOCK_BOOTTIME in ms. The idle period is measured on
    // the boot clock so a clock change cannot shorten or stretch it.
    void setClock(std::function<qint64()> wallMs,
                  std::function<qint64()> bootMs);
    void setTimerFactory(std::function<BandTimer *(QObject *)> factory);
    void setProbes(const Probes &probes);
    // Starts bolide-band-enter.service without waiting for it.
    void setLauncher(std::function<bool()> launcher);
    // Turns the panel off, for an "idle" manual entry.
    void setBlanker(std::function<void()> blank) { m_blank = blank; }
    // Calls back with the unit's ActiveState once it is known.
    void setUnitStateProbe(
        std::function<void(std::function<void(const QString &)>)> probe);
    // A clock before this is taken as not yet set.
    void setMinValidEpoch(qint64 epoch) { m_minValidEpoch = epoch; }
    // The policy used when there is no usable state file.
    void setDefaultPolicy(const Policy &policy) { m_defaultPolicy = policy; }

    // Loads the policy and works out what the last BAND did.
    void start();

    // Anything that can change a veto or the idle state happened (display,
    // lease, charger, battery, alarm). Cheap; the caller does not need to
    // filter.
    void onEnvironmentChanged();

    QJsonObject toJson();
    // Partial update of enabled, bedtime_minute, wake_minute,
    // min_battery_percent, heart_rate and tilt_to_wake (bools; they only
    // apply from the next entry and leave the window state alone). Anything
    // else, or any out-of-range value, changes nothing.
    bool setSchedule(const QString &json);
    // {"ok": bool, "detail": string}. "manual[:s]" enters now; "idle[:s]"
    // turns the panel off first and enters once it is off.
    QJsonObject enterBand(const QString &reason);
    bool cancel();

    State state() const { return m_state; }
    Policy policy() const { return m_policy; }
    bool heartRateSupported() const;

    // The window that contains nowMs, if any. Local wall-clock based, so a
    // DST change moves the boundaries with the clock, and an overnight
    // window runs past midnight.
    static Window windowAt(int bedtimeMinute, int wakeMinute, qint64 nowMs);
    // The first window start after nowMs, or -1.
    static qint64 nextStartMs(int bedtimeMinute, int wakeMinute,
                              qint64 nowMs);
    static QString stateName(State state);

signals:
    // The state, the policy, the planned times or the last result changed.
    // The vetoes alone do not raise it: they change with every screen
    // wake, so a reader asks for them when it shows them.
    void changed();

private slots:
    void onWindowTimer(bool clockWasSet);
    void onEntryTimer(bool clockWasSet);
    void onRequestDirChanged();
    void onUnitCheck();

private:
    friend class TestBandController;

    enum class EntryKind { Status, Window, Manual };

    struct Evaluation
    {
        QStringList vetoes;
        qint64 wakeEpoch = 0;
    };

    struct Last
    {
        qint64 entryEpoch = 0;
        qint64 wakeEpoch = 0;
        QString reason = QStringLiteral("unknown");
        QString exitCause = QStringLiteral("unknown");
        QString hook = QStringLiteral("unknown");
        QString detail;
    };

    struct Verdict
    {
        bool present = false;
        qint64 epoch = 0;
        bool pass = false;
        QString text;
        QString cause;
    };

    bool loadState();
    bool saveState() const;
    void deriveExit();
    Verdict readVerdict();

    bool helperPresent() const;
    bool hookPresent() const;
    bool available() const;
    bool isQuiet() const;
    void updateQuiet(bool reset);
    bool suppressedIn(const Window &window);
    Evaluation evaluate(EntryKind kind, qint64 nowMs, qint64 manualDeltaS);
    qint64 wakeEpochFor(EntryKind kind, qint64 atMs, qint64 manualDeltaS,
                        const Window &window,
                        const BandAlarmInfo &alarm) const;

    void reevaluate();
    void enterPending();
    void publish();
    bool commit(qint64 wakeEpoch, const QString &reason, QString *error);
    // automatic: a window entry, which waits before it is tried again.
    void failEntry(const QString &detail, bool automatic);
    void endEntering();
    QString readAbortLine() const;
    QString requestPath() const;
    QString abortPath() const;

    Paths m_paths;
    Policy m_policy;
    Probes m_probes;
    std::function<qint64()> m_wallMs;
    std::function<qint64()> m_bootMs;
    std::function<BandTimer *(QObject *)> m_timerFactory;
    std::function<bool()> m_launcher;
    std::function<void(std::function<void(const QString &)>)> m_unitProbe;
    qint64 m_minValidEpoch = 0;
    Policy m_defaultPolicy;
    int m_unitCheckDelayMs = 90000;

    BandTimer *m_windowTimer = nullptr;
    BandTimer *m_entryTimer = nullptr;
    QTimer m_unitCheckTimer;
    QFileSystemWatcher m_requestWatcher;

    State m_state = State::Disabled;
    bool m_started = false;
    bool m_entering = false;
    bool m_entryBlocked = false;
    bool m_chargerAtStart = false;
    qint64 m_quietSinceBootMs = -1;
    qint64 m_retryBootMs = 0;
    qint64 m_entryDueWallMs = 0;
    qint64 m_cancelledWindowStartMs = 0;
    std::function<void()> m_blank;
    // A pending "idle" entry waits for the panel until this; 0 when none.
    qint64 m_idleUntilBootMs = 0;
    qint64 m_idleDeltaS = 0;

    Last m_last;
    QString m_abortDetail;
    Verdict m_verdict;
    qint64 m_exitLogSize = -1;
    qint64 m_exitLogMtimeMs = -1;
    QByteArray m_published;
};

#endif // BANDCONTROLLER_H
