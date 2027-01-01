#ifndef RADIOIDLEWATCH_H
#define RADIOIDLEWATCH_H

#include <QByteArray>
#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QTimer>
#include <functional>
#include "helperprobe.h"

// A radio the user switched on does not stay on for good: once it has been
// idle for a while (nothing connected, nothing scanning, nothing else needing
// it) it is switched off again. A running radio keeps the WCNSS subsystem
// powered, which costs far more than it looks.
//
// One watch per radio. It runs only while the user's request is on, so an
// idle system pays nothing for it.
class RadioIdleWatch : public QObject
{
    Q_OBJECT
    Q_DISABLE_COPY(RadioIdleWatch)

public:
    static constexpr int DEFAULT_TIMEOUT_MS = 2 * 60 * 1000;
    static constexpr int DEFAULT_POLL_MS = 15 * 1000;
    static constexpr int SWITCH_OFF_MS = 60 * 1000;
    using Activity = HelperProbe::Activity;
    using Report = std::function<void(Activity)>;
    using Probe = std::function<void(Report)>;

    // What the watch needs to know about its radio.
    struct Owner {
        // The user's request for the radio is on.
        std::function<bool()> requested;
        // A profile, a workout or a sync window holds the radio on through
        // its own requirement. The user's request is not what keeps it up
        // then, so it is not the watch's to cut and the toggle must not be
        // flipped off under a radio that stays on.
        std::function<bool()> heldByPolicy;
        // Switch the user's request off.
        std::function<void()> shutdown;
    };

    RadioIdleWatch(const QString &radio, const QByteArray &wakeLockName,
                   Owner owner, QObject *parent = nullptr);

    // The helper exits 0 when the radio is in use, 1 when it is not, anything
    // else when it cannot tell. Without a helper or a probe the watch is off.
    void setHelper(const QString &program);
    void setProbe(Probe probe);
    void setTimeoutMs(int ms);
    void setPollMs(int ms);
    // After this many checks that could not tell, with no use seen in between,
    // the radio goes off as well. Without it, never.
    void setMostUnclear(int checks);
    // True while something other than the radio itself still needs it.
    void setBusyGuard(std::function<bool()> busy);
    // The system suspends the moment nothing holds a wake lock, which would
    // freeze the idle clock with the radio still on. A timed lock under this
    // directory (the kernel's /sys/power) bridges the countdown.
    void setWakeLockDirectory(const QString &directory);

    // The user's request changed: start or stop watching, optionally from a
    // fresh clock. Switching off takes a while: the wake lock stays for that,
    // until noteSettled() or for SWITCH_OFF_MS.
    void sync(bool restartClock);
    // The radio is off, or could not be switched off.
    void noteSettled();
    // Cue to look again right away, e.g. when an audio lease ends.
    void activityMayHaveChanged();
    QJsonObject diagnostics() const;

public slots:
    void poll();

private:
    void restartClock();
    void noteBusy(const QString &why);
    void onProbeResult(quint64 generation, Activity activity);
    void shutdown(const QString &why);
    void holdWakeLock(qint64 ms);
    void releaseWakeLock();

    QString m_radio;
    QByteArray m_wakeLockName;
    Owner m_owner;
    QTimer m_timer;
    Probe m_probe;
    std::function<bool()> m_busy;
    QString m_wakeLockDirectory;
    bool m_wakeLockHeld = false;
    bool m_probeInFlight = false;
    quint64 m_probeGeneration = 0;
    int m_timeoutMs = DEFAULT_TIMEOUT_MS;
    int m_pollMs = DEFAULT_POLL_MS;
    int m_mostUnclear = 0;
    int m_unclear = 0;
    qint64 m_idleSinceMs = -1;
    qint64 m_kickUntilMs = 0;
    qint64 m_wakeLockUntilMs = 0;
    int m_shutdowns = 0;
    QString m_lastActivity = QStringLiteral("none");

    friend class TestSubsystems;
};

#endif // RADIOIDLEWATCH_H
