#ifndef WAKELEASEMANAGER_H
#define WAKELEASEMANAGER_H

#include <QDBusConnection>
#include <QDBusServiceWatcher>
#include <QJsonObject>
#include <QMap>
#include <QObject>
#include <QString>
#include <QTimer>

// Expiring leases that keep the CPU out of suspend without starting any
// subsystem. A user-session app (a Wi-Fi upload with the screen off) leases
// wake time for a bounded period; unlike AudioLeaseManager it asks the
// SubsystemController for nothing, so PulseAudio and the ADSP stay off.
//
// A lease is tied to the D-Bus connection that acquired it and is dropped when
// that name leaves the bus. Renew and release work by lease id from any
// connection.
//
// While at least one lease exists a timed kernel wake lock runs a little past
// the latest expiry; a holder that dies cannot keep the system awake longer
// than its lease would have. The single-shot expiry timer is armed only for
// the earliest expiry of an existing lease; with none, nothing is scheduled
// and there is no polling.
class WakeLeaseManager : public QObject
{
    Q_OBJECT

public:
    struct Lease {
        QString id;
        QString caller;
        QString purpose;
        int ttlMs = 0;
        qint64 expiresAtMs = 0;
    };

    static constexpr int MIN_LEASE_TTL_MS = 1000;
    static constexpr int MAX_LEASE_TTL_MS = 10 * 60 * 1000;
    static constexpr int MAX_LEASES = 4;
    static constexpr int MAX_PURPOSE_LENGTH = 64;

    explicit WakeLeaseManager(QObject *parent = nullptr);

    // Leases owned by a bus name are dropped when that name leaves the bus.
    void setBusConnection(const QDBusConnection &bus);

    // Directory holding the kernel wake_lock/wake_unlock files; empty (the
    // default) disables it.
    void setWakeLockDirectory(const QString &directory);

    // Each call returns {ok, leaseId, ttlMs, reason}; reason is the rejection
    // when ok is false. The acquiring caller owns the lease; renew/release
    // do not require it to match.
    QJsonObject acquire(const QString &caller, const QString &purpose,
                        int ttlMs);
    QJsonObject renew(const QString &caller, const QString &leaseId,
                      int ttlMs);
    QJsonObject release(const QString &caller, const QString &leaseId);

    // {active, leases:[{id, caller, purpose, expiresInMs}]}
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
    static qint64 nowMs();
    static QJsonObject reply(bool ok, const QString &leaseId, int ttlMs,
                             const QString &reason);
    void update();
    void armExpiryTimer();
    void syncWakeLock();
    void watchCaller(const QString &caller);
    void unwatchCallerIfIdle(const QString &caller);

    QDBusServiceWatcher m_callerWatcher;
    QMap<QString, Lease> m_leases;
    QTimer m_expiryTimer;
    QString m_wakeLockDirectory;
    bool m_wakeLockHeld = false;

    friend class TestWakeLease;
};

#endif // WAKELEASEMANAGER_H
