#ifndef RADIOSYNCSCHEDULER_H
#define RADIOSYNCSCHEDULER_H

#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QObject>
#include <QString>
#include <functional>

class QSocketNotifier;

// Turns Bluetooth or Wi-Fi on at a set time of day, then every so often, so
// the watch can reach the phone and sync without the radio staying up for
// good. The radio is switched on as the user's own request, so the idle
// shutdown takes it off again once it has been idle for two minutes; nothing
// here ever forces a radio off.
//
// A schedule is an interval (30 min, 1 h, 2 h, 4 h, 6 h, 8 h, 12 h or 24 h) and a
// start time. Every interval divides the day evenly, so the radio comes on at
// the start time and at each interval from it, every day. The alarm is a
// wall-clock one that wakes the system from suspend.
//
// Bluetooth can be INSTANT instead: no alarm at all, PhoneSync stays connected.
class RadioSyncScheduler : public QObject
{
    Q_OBJECT
    Q_DISABLE_COPY(RadioSyncScheduler)

public:
    static constexpr int INSTANT = -1;

    struct Schedule {
        // Zero means off.
        int intervalMinutes = 0;
        // Minute of the local day, 0..1439.
        int startMinute = 0;
        bool enabled() const { return intervalMinutes > 0; }
    };

    // Switch the radio ("bluetooth" or "wifi") on for a sync. Returns what
    // happened: "started", "already_on", "airplane" or "failed".
    using Starter = std::function<QString(const QString &radio)>;
    using Clock = std::function<qint64()>;

    explicit RadioSyncScheduler(const QString &statePath,
                                QObject *parent = nullptr);
    ~RadioSyncScheduler() override;

    static QList<int> intervals();
    static bool isRadio(const QString &radio);
    // The first time after afterMs (milliseconds since the epoch) the
    // schedule calls for, in local time; -1 when it is off.
    static qint64 nextFireMs(const Schedule &schedule, qint64 afterMs);

    void setStarter(Starter starter);
    void setClock(Clock clock);
    // Accept INSTANT for Bluetooth. To be called before start().
    void setInstantAllowed() { m_instantAllowed = true; }
    // Arms the alarm for the schedules read from the state file.
    void start();
    // The clock or the time zone changed: work the fire times out again.
    void reschedule();

    Schedule schedule(const QString &radio) const;
    // Persists the change; false when the values are not allowed or cannot
    // be saved, in which case nothing changes.
    bool setSchedule(const QString &radio, int intervalMinutes,
                     int startMinute);

    QJsonObject toJson() const;
    QJsonObject diagnostics() const;

signals:
    void scheduleChanged();

private:
    struct Outcome {
        qint64 atMs = 0;
        QString result;
    };

    bool isAllowed(const QString &radio, const Schedule &schedule) const;
    void load();
    bool save() const;
    void arm();
    bool openTimer();
    void closeTimer();
    void onTimerEvents();
    void fireDue(qint64 nowMs);

    QString m_statePath;
    Starter m_starter;
    Clock m_clock;
    bool m_instantAllowed = false;
    QMap<QString, Schedule> m_schedules;
    QMap<QString, qint64> m_nextMs;
    QMap<QString, Outcome> m_lastOutcome;
    int m_timerFd = -1;
    int m_epollFd = -1;
    QSocketNotifier *m_notifier = nullptr;
    // False when the process may not arm a suspend-waking alarm and fell
    // back to a plain wall-clock timer.
    bool m_wakesFromSuspend = false;
    QString m_fault;

    friend class TestRadioSyncScheduler;
};

#endif // RADIOSYNCSCHEDULER_H
