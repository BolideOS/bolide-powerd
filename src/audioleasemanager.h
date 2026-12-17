#ifndef AUDIOLEASEMANAGER_H
#define AUDIOLEASEMANAGER_H

#include <QDBusConnection>
#include <QDBusServiceWatcher>
#include <QJsonObject>
#include <QMap>
#include <QObject>
#include <QString>
#include <QTimer>
#include <QVector>

#include <functional>
class SubsystemController;

// Expiring leases on the audio subsystem (ADSP, pulseaudio and ngfd). Audio is
// off in every power profile that does not need it, so a user-session app
// (alarm, music, calls) leases it only while it needs sound.
//
// Two kinds of lease share the same cap and bookkeeping. A normal lease is
// tied to the D-Bus connection that acquired it and is dropped when that name
// leaves the bus. A detached lease (for one-shot callers such as busctl in a
// shell script, whose connection ends with the call) is bounded only by its
// TTL and an explicit release. Renew and release work by lease id from any
// connection for both kinds.
//
// While at least one lease exists the "audio-lease" requirement owner asks the
// SubsystemController for {"audio"}; the controller unions owners, so a profile
// that needs audio keeps it after the last lease is gone. Nothing runs while
// there are no leases: the single-shot expiry timer is armed only for the
// earliest expiry of an existing lease, and there is no polling.
//
// A lease only says that a client is still alive, not that anything is
// playing: a client that keeps renewing keeps the audio stack (and the wake
// lock that blocks suspend) up for ever. So, while leases exist, an idle
// watchdog asks a probe every IDLE_POLL_MS whether any stream is running.
// After the probe has reported nothing running for the idle timeout, every
// lease except an alarm or a call is revoked: the requirement and the wake lock
// are dropped, and the lease's next renew is refused with "idle-revoked" so the
// client gives up instead of acquiring again. A probe that cannot tell (helper
// missing, PulseAudio not answering) never revokes. Only acquiring a lease
// restarts the idle clock; renewing one does not.
class AudioLeaseManager : public QObject
{
    Q_OBJECT

public:
    struct Lease {
        QString id;
        QString caller;
        QString purpose;
        int ttlMs = 0;
        qint64 acquiredAtMs = 0;
        qint64 expiresAtMs = 0;
        bool detached = false;
    };

    static constexpr int MIN_LEASE_TTL_MS = 1000;
    static constexpr int MAX_LEASE_TTL_MS = 10 * 60 * 1000;
    static constexpr int MAX_DETACHED_LEASE_TTL_MS = 5 * 60 * 1000;
    static constexpr int MAX_LEASES = 8;
    static constexpr int MAX_PURPOSE_LENGTH = 64;
    static constexpr int DEFAULT_IDLE_TIMEOUT_MS = 60 * 1000;
    static constexpr int DEFAULT_IDLE_POLL_MS = 15 * 1000;
    static constexpr int MAX_REVOKED_LEASES = 16;

    enum class Activity { Active, Idle, Unknown };
    using ActivityReport = std::function<void(Activity)>;
    // Reports once, asynchronously or not, whether anything is playing or
    // recording.
    using ActivityProbe = std::function<void(ActivityReport)>;

    explicit AudioLeaseManager(SubsystemController *subsystems,
                               QObject *parent = nullptr);

    // Turns the idle watchdog on. The helper prints nothing and exits 0 when a
    // stream is running, 1 when none is, anything else when it cannot tell.
    // Without a helper or a probe the watchdog is off.
    void setActivityHelper(const QString &program);
    void setActivityProbe(ActivityProbe probe);
    void setIdleTimeoutMs(int ms);
    void setIdlePollMs(int ms);

    // Leases owned by a bus name are dropped when that name leaves the bus.
    void setBusConnection(const QDBusConnection &bus);

    // Directory holding the kernel wake_lock/wake_unlock files; empty (the
    // default) disables it. The system suspends whenever no wake lock is
    // held (autosleep), so audio that has to keep playing with the screen off
    // needs one for as long as a lease exists.
    void setWakeLockDirectory(const QString &directory);

    // Each call returns {ok, leaseId, ttlMs, state, reason}. state/reason are
    // the audio subsystem state; when ok is false, reason is the rejection.
    // The caller is recorded for diagnostics; renew/release do not require it
    // to match the acquirer.
    QJsonObject acquire(const QString &caller, const QString &purpose,
                        int ttlMs);
    QJsonObject acquireDetached(const QString &caller, const QString &purpose,
                                int ttlMs);
    QJsonObject renew(const QString &caller, const QString &leaseId,
                      int ttlMs);
    QJsonObject release(const QString &caller, const QString &leaseId);

    // {active, audioState, audioReason, audioReady, leases:[...]}
    QJsonObject leaseState() const;
    QJsonObject diagnostics() const;

    int leaseCount() const { return m_leases.size(); }
    bool hasLease(const QString &leaseId) const
    {
        return m_leases.contains(leaseId);
    }

signals:
    void leasesChanged();
    void leaseExpired(const QString &leaseId, const QString &purpose);
    void leaseRevoked(const QString &leaseId, const QString &purpose);

private slots:
    void expireLeases();
    void onCallerVanished(const QString &service);
    void pollIdle();

private:
    static bool validPurpose(const QString &purpose);
    static int maxTtlMs(bool detached)
    {
        return detached ? MAX_DETACHED_LEASE_TTL_MS : MAX_LEASE_TTL_MS;
    }
    QJsonObject create(const QString &caller, const QString &purpose,
                       int ttlMs, bool detached);
    QJsonObject reply(bool ok, const QString &leaseId, int ttlMs,
                      const QString &reason) const;
    QJsonObject leaseToJson(const Lease &lease, qint64 nowMs) const;
    static qint64 nowMs();
    void releaseRequirementIfIdle();
    void syncWakeLock();
    void syncIdleWatch();
    void runHelperProbe(ActivityReport report);
    void onProbeResult(quint64 generation, Activity activity);
    void revokeIdleLeases(qint64 idleMs);
    static bool exemptFromIdleRevoke(const QString &purpose);
    static QString activityName(Activity activity);
    void scheduleExpiry();
    void watchCaller(const QString &caller);
    void unwatchCallerIfIdle(const QString &caller);
    void recordAudit(const QString &event, const QString &leaseId,
                     const QJsonObject &details = QJsonObject());

    SubsystemController *m_subsystems;
    QDBusServiceWatcher m_callerWatcher;
    QMap<QString, Lease> m_leases;
    QTimer m_expiryTimer;
    bool m_requirementHeld = false;
    QString m_wakeLockDirectory;
    bool m_wakeLockHeld = false;
    QVector<QJsonObject> m_auditEvents;

    ActivityProbe m_activityProbe;
    QString m_activityHelper;
    QTimer m_idleTimer;
    int m_idleTimeoutMs = DEFAULT_IDLE_TIMEOUT_MS;
    qint64 m_idleSinceMs = 0;
    bool m_probeInFlight = false;
    quint64 m_probeGeneration = 0;
    bool m_lastProbeKnown = true;
    QString m_lastActivity = QStringLiteral("none");
    int m_idleRevocations = 0;
    // Ids revoked for idleness, so the client's next renew can be told why.
    QMap<QString, qint64> m_revokedIds;

    static constexpr int MAX_AUDIT_EVENTS = 128;
    friend class TestSubsystems;
};

#endif // AUDIOLEASEMANAGER_H
