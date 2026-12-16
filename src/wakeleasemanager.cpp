#include "wakeleasemanager.h"
#include "kernelwakelock.h"
#include "monotonic.h"

#include <QDebug>
#include <QJsonArray>
#include <QRegularExpression>
#include <QUuid>
#include <QVector>

namespace {
const QByteArray kWakeLockName = QByteArrayLiteral("bolide_wake_lease");
// Slack past the last expiry, so the lock never lapses before the lease does.
constexpr int kWakeLockMarginMs = 2000;
}

// qBound() binds these by reference, so C++14 needs a definition.
constexpr int WakeLeaseManager::MIN_LEASE_TTL_MS;
constexpr int WakeLeaseManager::MAX_LEASE_TTL_MS;

WakeLeaseManager::WakeLeaseManager(QObject *parent)
    : QObject(parent)
    , m_callerWatcher(this)
{
    m_expiryTimer.setSingleShot(true);
    m_expiryTimer.setTimerType(Qt::CoarseTimer);
    connect(&m_expiryTimer, &QTimer::timeout,
            this, &WakeLeaseManager::expireLeases);
    m_callerWatcher.setWatchMode(QDBusServiceWatcher::WatchForUnregistration);
    connect(&m_callerWatcher, &QDBusServiceWatcher::serviceUnregistered,
            this, &WakeLeaseManager::onCallerVanished);
}

void WakeLeaseManager::setBusConnection(const QDBusConnection &bus)
{
    m_callerWatcher.setConnection(bus);
}

void WakeLeaseManager::setWakeLockDirectory(const QString &directory)
{
    m_wakeLockDirectory = directory;
    syncWakeLock();
}

// Expiry uses the monotonic clock so a wall-clock step (RTC or phone time
// sync) cannot cut a transfer short or hold the system awake.
qint64 WakeLeaseManager::nowMs()
{
    return monotonicNanoseconds() / 1000000;
}

bool WakeLeaseManager::validPurpose(const QString &purpose)
{
    static const QRegularExpression token(
        QStringLiteral("^[A-Za-z0-9][A-Za-z0-9._:-]*$"));
    return !purpose.isEmpty() && purpose.size() <= MAX_PURPOSE_LENGTH &&
        token.match(purpose).hasMatch();
}

QJsonObject WakeLeaseManager::reply(bool ok, const QString &leaseId,
                                    int ttlMs, const QString &reason)
{
    QJsonObject result;
    result[QStringLiteral("ok")] = ok;
    result[QStringLiteral("leaseId")] = leaseId;
    result[QStringLiteral("ttlMs")] = ttlMs;
    result[QStringLiteral("reason")] = reason;
    return result;
}

QJsonObject WakeLeaseManager::acquire(
    const QString &caller, const QString &purposeArg, int ttlMs)
{
    const QString purpose = purposeArg.trimmed();
    if (caller.trimmed().isEmpty())
        return reply(false, QString(), 0, QStringLiteral("caller-required"));
    if (!validPurpose(purpose))
        return reply(false, QString(), 0,
                     QStringLiteral("invalid-purpose"));
    expireLeases();
    if (m_leases.size() >= MAX_LEASES)
        return reply(false, QString(), 0,
                     QStringLiteral("too-many-leases"));

    const int ttl = qBound(MIN_LEASE_TTL_MS, ttlMs, MAX_LEASE_TTL_MS);
    Lease lease;
    lease.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    lease.caller = caller;
    lease.purpose = purpose;
    lease.ttlMs = ttl;
    lease.expiresAtMs = nowMs() + ttl;
    m_leases.insert(lease.id, lease);
    watchCaller(caller);
    update();
    emit leasesChanged();
    return reply(true, lease.id, ttl, QString());
}

QJsonObject WakeLeaseManager::renew(
    const QString &, const QString &leaseIdArg, int ttlMs)
{
    const QString leaseId = leaseIdArg.trimmed();
    expireLeases();
    auto it = m_leases.find(leaseId);
    if (it == m_leases.end())
        return reply(false, leaseId, 0, QStringLiteral("unknown-lease"));

    const int ttl = qBound(MIN_LEASE_TTL_MS, ttlMs, MAX_LEASE_TTL_MS);
    it->ttlMs = ttl;
    it->expiresAtMs = nowMs() + ttl;
    update();
    emit leasesChanged();
    return reply(true, leaseId, ttl, QString());
}

QJsonObject WakeLeaseManager::release(
    const QString &, const QString &leaseIdArg)
{
    const QString leaseId = leaseIdArg.trimmed();
    auto it = m_leases.find(leaseId);
    if (it == m_leases.end())
        return reply(false, leaseId, 0, QStringLiteral("unknown-lease"));

    const QString caller = it->caller;
    m_leases.erase(it);
    unwatchCallerIfIdle(caller);
    update();
    emit leasesChanged();
    return reply(true, leaseId, 0, QString());
}

void WakeLeaseManager::expireLeases()
{
    const qint64 now = nowMs();
    QVector<Lease> expired;
    for (auto it = m_leases.begin(); it != m_leases.end();) {
        if (it->expiresAtMs <= now) {
            expired.append(it.value());
            it = m_leases.erase(it);
        } else {
            ++it;
        }
    }
    if (expired.isEmpty()) {
        // A coarse timer may fire slightly early.
        armExpiryTimer();
        return;
    }
    for (const Lease &lease : expired) {
        unwatchCallerIfIdle(lease.caller);
        qWarning() << "wake lease expired without release:"
                   << lease.purpose << lease.caller;
    }
    update();
    for (const Lease &lease : expired)
        emit leaseExpired(lease.id, lease.purpose);
    emit leasesChanged();
}

void WakeLeaseManager::onCallerVanished(const QString &service)
{
    bool dropped = false;
    for (auto it = m_leases.begin(); it != m_leases.end();) {
        if (it->caller == service) {
            it = m_leases.erase(it);
            dropped = true;
        } else {
            ++it;
        }
    }
    m_callerWatcher.removeWatchedService(service);
    if (!dropped)
        return;
    update();
    emit leasesChanged();
}

// Every change to the lease set ends here, so the timer and wake lock follow it.
void WakeLeaseManager::update()
{
    armExpiryTimer();
    syncWakeLock();
}

// Only an existing lease arms the timer; with none, nothing is scheduled.
void WakeLeaseManager::armExpiryTimer()
{
    if (m_leases.isEmpty()) {
        m_expiryTimer.stop();
        return;
    }
    qint64 nextExpiry = m_leases.constBegin()->expiresAtMs;
    for (auto it = m_leases.constBegin(); it != m_leases.constEnd(); ++it)
        nextExpiry = qMin(nextExpiry, it->expiresAtMs);
    m_expiryTimer.start(
        static_cast<int>(qMax<qint64>(1, nextExpiry - nowMs())));
}

// A timed kernel wake lock that runs a little past the latest lease expiry,
// so no timer is needed to drop it if this process dies.
void WakeLeaseManager::syncWakeLock()
{
    if (m_wakeLockDirectory.isEmpty())
        return;
    QString error;
    if (m_leases.isEmpty()) {
        if (!m_wakeLockHeld)
            return;
        m_wakeLockHeld = false;
        if (!KernelWakeLock::release(m_wakeLockDirectory, kWakeLockName,
                                     &error))
            qWarning() << "wake lease wake-lock release failed:" << error;
        return;
    }
    qint64 latestExpiry = 0;
    for (auto it = m_leases.constBegin(); it != m_leases.constEnd(); ++it)
        latestExpiry = qMax(latestExpiry, it->expiresAtMs);
    const int timeoutMs = static_cast<int>(
        qMax<qint64>(1, latestExpiry - nowMs()) + kWakeLockMarginMs);
    if (KernelWakeLock::acquire(m_wakeLockDirectory, kWakeLockName, timeoutMs,
                                &error)) {
        m_wakeLockHeld = true;
    } else {
        qWarning() << "wake lease wake-lock acquire failed:" << error;
    }
}

// Unique bus names only: a well-known or "local-direct" caller has no
// per-connection lifetime to follow.
void WakeLeaseManager::watchCaller(const QString &caller)
{
    if (caller.startsWith(QLatin1Char(':')) &&
        m_callerWatcher.connection().isConnected())
        m_callerWatcher.addWatchedService(caller);
}

void WakeLeaseManager::unwatchCallerIfIdle(const QString &caller)
{
    for (auto it = m_leases.constBegin(); it != m_leases.constEnd(); ++it) {
        if (it->caller == caller)
            return;
    }
    if (m_callerWatcher.watchedServices().contains(caller))
        m_callerWatcher.removeWatchedService(caller);
}

QJsonObject WakeLeaseManager::leaseState() const
{
    const qint64 now = nowMs();
    QJsonArray leases;
    for (auto it = m_leases.constBegin(); it != m_leases.constEnd(); ++it) {
        QJsonObject object;
        object[QStringLiteral("id")] = it->id;
        object[QStringLiteral("caller")] = it->caller;
        object[QStringLiteral("purpose")] = it->purpose;
        object[QStringLiteral("expiresInMs")] =
            static_cast<double>(qMax<qint64>(0, it->expiresAtMs - now));
        leases.append(object);
    }
    QJsonObject result;
    result[QStringLiteral("active")] = !m_leases.isEmpty();
    result[QStringLiteral("leases")] = leases;
    return result;
}

QJsonObject WakeLeaseManager::diagnostics() const
{
    QJsonObject result = leaseState();
    result[QStringLiteral("lease_count")] = m_leases.size();
    result[QStringLiteral("max_leases")] = MAX_LEASES;
    result[QStringLiteral("wake_lock_held")] = m_wakeLockHeld;
    result[QStringLiteral("expiry_timer_active")] = m_expiryTimer.isActive();
    return result;
}
