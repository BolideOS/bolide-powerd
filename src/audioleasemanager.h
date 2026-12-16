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

    explicit AudioLeaseManager(SubsystemController *subsystems,
                               QObject *parent = nullptr);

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

private slots:
    void expireLeases();
    void onCallerVanished(const QString &service);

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

    static constexpr int MAX_AUDIT_EVENTS = 128;
    friend class TestSubsystems;
};

#endif // AUDIOLEASEMANAGER_H
