#include "audioleasemanager.h"
#include "kernelwakelock.h"
#include "monotonic.h"
#include "subsystemcontroller.h"

#include <QDateTime>
#include <QDebug>
#include <QJsonArray>
#include <QRegularExpression>
#include <QSet>
#include <QUuid>

namespace {
const QString kOwner = QStringLiteral("audio-lease");
const QString kSubsystem = QStringLiteral("audio");
const QByteArray kWakeLockName = QByteArrayLiteral("bolide_audio_lease");
// Slack past the last expiry, so the lock never lapses before the lease does.
constexpr int kWakeLockMarginMs = 2000;
}

// qBound() binds these by reference, so C++14 needs a definition.
constexpr int AudioLeaseManager::MIN_LEASE_TTL_MS;
constexpr int AudioLeaseManager::MAX_LEASE_TTL_MS;
constexpr int AudioLeaseManager::MAX_DETACHED_LEASE_TTL_MS;

AudioLeaseManager::AudioLeaseManager(SubsystemController *subsystems,
                                     QObject *parent)
    : QObject(parent)
    , m_subsystems(subsystems)
    , m_callerWatcher(this)
{
    m_expiryTimer.setSingleShot(true);
    m_expiryTimer.setTimerType(Qt::CoarseTimer);
    connect(&m_expiryTimer, &QTimer::timeout,
            this, &AudioLeaseManager::expireLeases);
    m_callerWatcher.setWatchMode(QDBusServiceWatcher::WatchForUnregistration);
    connect(&m_callerWatcher, &QDBusServiceWatcher::serviceUnregistered,
            this, &AudioLeaseManager::onCallerVanished);
}

void AudioLeaseManager::setBusConnection(const QDBusConnection &bus)
{
    m_callerWatcher.setConnection(bus);
}

void AudioLeaseManager::setWakeLockDirectory(const QString &directory)
{
    m_wakeLockDirectory = directory;
    syncWakeLock();
}

// Lease expiry uses the monotonic clock so a wall-clock step (RTC or phone
// time sync) cannot cut a ringing alarm short or leave audio on.
qint64 AudioLeaseManager::nowMs()
{
    return monotonicNanoseconds() / 1000000;
}

bool AudioLeaseManager::validPurpose(const QString &purpose)
{
    static const QRegularExpression token(
        QStringLiteral("^[A-Za-z0-9][A-Za-z0-9._:-]*$"));
    return !purpose.isEmpty() && purpose.size() <= MAX_PURPOSE_LENGTH &&
        token.match(purpose).hasMatch();
}

QJsonObject AudioLeaseManager::reply(bool ok, const QString &leaseId,
                                     int ttlMs, const QString &reason) const
{
    QJsonObject result;
    const SubsystemController::State audio = m_subsystems
        ? m_subsystems->state(kSubsystem) : SubsystemController::State();
    result[QStringLiteral("ok")] = ok;
    result[QStringLiteral("leaseId")] = leaseId;
    result[QStringLiteral("ttlMs")] = ttlMs;
    result[QStringLiteral("state")] = audio.value;
    result[QStringLiteral("reason")] = ok && reason.isEmpty()
        ? audio.reason : reason;
    return result;
}

QJsonObject AudioLeaseManager::acquire(
    const QString &caller, const QString &purpose, int ttlMs)
{
    return create(caller, purpose, ttlMs, false);
}

QJsonObject AudioLeaseManager::acquireDetached(
    const QString &caller, const QString &purpose, int ttlMs)
{
    return create(caller, purpose, ttlMs, true);
}

QJsonObject AudioLeaseManager::create(
    const QString &caller, const QString &purposeArg, int ttlMs,
    bool detached)
{
    const QString purpose = purposeArg.trimmed();
    if (!m_subsystems)
        return reply(false, QString(), 0,
                     QStringLiteral("audio-subsystem-unavailable"));
    if (caller.trimmed().isEmpty())
        return reply(false, QString(), 0, QStringLiteral("caller-required"));
    if (!validPurpose(purpose))
        return reply(false, QString(), 0,
                     QStringLiteral("invalid-purpose"));
    expireLeases();
    if (m_leases.size() >= MAX_LEASES) {
        recordAudit(QStringLiteral("rejected"), QString(),
                    {{QStringLiteral("caller"), caller},
                     {QStringLiteral("purpose"), purpose},
                     {QStringLiteral("detached"), detached},
                     {QStringLiteral("reason"),
                      QStringLiteral("too-many-leases")}});
        return reply(false, QString(), 0,
                     QStringLiteral("too-many-leases"));
    }

    const int ttl = qBound(MIN_LEASE_TTL_MS, ttlMs, maxTtlMs(detached));
    if (!m_subsystems->requestRequirements(
            kOwner, QSet<QString>{kSubsystem},
            QStringLiteral("audio-lease:") + purpose)) {
        return reply(false, QString(), 0,
                     QStringLiteral("audio-requirement-rejected"));
    }
    m_requirementHeld = true;

    Lease lease;
    lease.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    lease.caller = caller;
    lease.purpose = purpose;
    lease.ttlMs = ttl;
    lease.acquiredAtMs = nowMs();
    lease.expiresAtMs = lease.acquiredAtMs + ttl;
    lease.detached = detached;
    m_leases.insert(lease.id, lease);
    if (!detached)
        watchCaller(caller);
    scheduleExpiry();
    recordAudit(QStringLiteral("acquired"), lease.id,
                {{QStringLiteral("caller"), caller},
                 {QStringLiteral("purpose"), purpose},
                 {QStringLiteral("detached"), detached},
                 {QStringLiteral("ttl_ms"), ttl}});
    emit leasesChanged();
    return reply(true, lease.id, ttl, QString());
}

QJsonObject AudioLeaseManager::renew(
    const QString &caller, const QString &leaseIdArg, int ttlMs)
{
    const QString leaseId = leaseIdArg.trimmed();
    expireLeases();
    auto it = m_leases.find(leaseId);
    if (it == m_leases.end())
        return reply(false, leaseId, 0, QStringLiteral("unknown-lease"));

    const int ttl = qBound(MIN_LEASE_TTL_MS, ttlMs, maxTtlMs(it->detached));
    it->ttlMs = ttl;
    it->expiresAtMs = nowMs() + ttl;
    scheduleExpiry();
    recordAudit(QStringLiteral("renewed"), leaseId,
                {{QStringLiteral("caller"), caller},
                 {QStringLiteral("ttl_ms"), ttl}});
    emit leasesChanged();
    return reply(true, leaseId, ttl, QString());
}

QJsonObject AudioLeaseManager::release(
    const QString &caller, const QString &leaseIdArg)
{
    const QString leaseId = leaseIdArg.trimmed();
    auto it = m_leases.find(leaseId);
    if (it == m_leases.end())
        return reply(false, leaseId, 0, QStringLiteral("unknown-lease"));

    const Lease lease = it.value();
    m_leases.erase(it);
    unwatchCallerIfIdle(lease.caller);
    scheduleExpiry();
    releaseRequirementIfIdle();
    recordAudit(QStringLiteral("released"), leaseId,
                {{QStringLiteral("caller"), caller},
                 {QStringLiteral("purpose"), lease.purpose},
                 {QStringLiteral("detached"), lease.detached}});
    emit leasesChanged();
    return reply(true, leaseId, 0, QString());
}

void AudioLeaseManager::expireLeases()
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
        scheduleExpiry();
        return;
    }
    for (const Lease &lease : expired) {
        unwatchCallerIfIdle(lease.caller);
        recordAudit(QStringLiteral("expired"), lease.id,
                    {{QStringLiteral("caller"), lease.caller},
                     {QStringLiteral("purpose"), lease.purpose},
                     {QStringLiteral("detached"), lease.detached}});
        if (lease.detached) {
            qInfo() << "detached audio lease expired:" << lease.purpose;
        } else {
            qWarning() << "audio lease expired without release:"
                       << lease.purpose << lease.caller;
        }
    }
    scheduleExpiry();
    releaseRequirementIfIdle();
    for (const Lease &lease : expired)
        emit leaseExpired(lease.id, lease.purpose);
    emit leasesChanged();
}

void AudioLeaseManager::onCallerVanished(const QString &service)
{
    // Detached leases deliberately outlive their acquiring connection.
    QVector<Lease> dropped;
    for (auto it = m_leases.begin(); it != m_leases.end();) {
        if (it->caller == service && !it->detached) {
            dropped.append(it.value());
            it = m_leases.erase(it);
        } else {
            ++it;
        }
    }
    m_callerWatcher.removeWatchedService(service);
    if (dropped.isEmpty())
        return;
    for (const Lease &lease : dropped) {
        recordAudit(QStringLiteral("caller-vanished"), lease.id,
                    {{QStringLiteral("caller"), lease.caller},
                     {QStringLiteral("purpose"), lease.purpose}});
    }
    scheduleExpiry();
    releaseRequirementIfIdle();
    emit leasesChanged();
}

void AudioLeaseManager::releaseRequirementIfIdle()
{
    if (!m_leases.isEmpty() || !m_requirementHeld || !m_subsystems)
        return;
    m_requirementHeld = false;
    m_subsystems->requestRequirements(
        kOwner, QSet<QString>(), QStringLiteral("audio-lease-released"));
}

// Only an existing lease arms the timer; with none, nothing is scheduled.
// Every change to the lease set ends here, so the wake lock follows it.
void AudioLeaseManager::scheduleExpiry()
{
    syncWakeLock();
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

// A timed kernel wake lock that runs a little past the latest lease expiry:
// a holder that dies without releasing cannot keep the system awake longer
// than its lease would have, and no timer is needed to drop it.
void AudioLeaseManager::syncWakeLock()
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
            qWarning() << "audio lease wake-lock release failed:" << error;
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
        qWarning() << "audio lease wake-lock acquire failed:" << error;
    }
}

// Unique bus names only: a well-known or "local-direct" caller has no
// per-connection lifetime to follow.
void AudioLeaseManager::watchCaller(const QString &caller)
{
    if (caller.startsWith(QLatin1Char(':')) &&
        m_callerWatcher.connection().isConnected())
        m_callerWatcher.addWatchedService(caller);
}

void AudioLeaseManager::unwatchCallerIfIdle(const QString &caller)
{
    for (auto it = m_leases.constBegin(); it != m_leases.constEnd(); ++it) {
        if (it->caller == caller && !it->detached)
            return;
    }
    if (m_callerWatcher.watchedServices().contains(caller))
        m_callerWatcher.removeWatchedService(caller);
}

QJsonObject AudioLeaseManager::leaseToJson(const Lease &lease,
                                           qint64 nowMs) const
{
    QJsonObject object;
    object[QStringLiteral("id")] = lease.id;
    object[QStringLiteral("caller")] = lease.caller;
    object[QStringLiteral("purpose")] = lease.purpose;
    object[QStringLiteral("detached")] = lease.detached;
    object[QStringLiteral("expiresInMs")] =
        static_cast<double>(qMax<qint64>(0, lease.expiresAtMs - nowMs));
    return object;
}

QJsonObject AudioLeaseManager::leaseState() const
{
    const qint64 now = nowMs();
    const SubsystemController::State audio = m_subsystems
        ? m_subsystems->state(kSubsystem) : SubsystemController::State();
    QJsonArray leases;
    for (auto it = m_leases.constBegin(); it != m_leases.constEnd(); ++it)
        leases.append(leaseToJson(*it, now));

    QJsonObject result;
    result[QStringLiteral("active")] = !m_leases.isEmpty();
    result[QStringLiteral("audioState")] = audio.value;
    result[QStringLiteral("audioReason")] = audio.reason;
    result[QStringLiteral("audioReady")] =
        m_subsystems && m_subsystems->isActive(kSubsystem);
    result[QStringLiteral("leases")] = leases;
    return result;
}

QJsonObject AudioLeaseManager::diagnostics() const
{
    QJsonObject result = leaseState();
    result[QStringLiteral("lease_count")] = m_leases.size();
    int detached = 0;
    for (auto it = m_leases.constBegin(); it != m_leases.constEnd(); ++it)
        detached += it->detached ? 1 : 0;
    result[QStringLiteral("detached_count")] = detached;
    result[QStringLiteral("max_leases")] = MAX_LEASES;
    result[QStringLiteral("requirement_held")] = m_requirementHeld;
    result[QStringLiteral("wake_lock_held")] = m_wakeLockHeld;
    result[QStringLiteral("expiry_timer_active")] = m_expiryTimer.isActive();
    QJsonArray audit;
    for (const QJsonObject &event : m_auditEvents)
        audit.append(event);
    result[QStringLiteral("audit")] = audit;
    return result;
}

void AudioLeaseManager::recordAudit(const QString &event,
                                    const QString &leaseId,
                                    const QJsonObject &details)
{
    QJsonObject entry;
    entry[QStringLiteral("ts_ms")] = QDateTime::currentMSecsSinceEpoch();
    entry[QStringLiteral("event")] = event;
    if (!leaseId.isEmpty())
        entry[QStringLiteral("lease_id")] = leaseId;
    entry[QStringLiteral("details")] = details;
    m_auditEvents.append(entry);
    while (m_auditEvents.size() > MAX_AUDIT_EVENTS)
        m_auditEvents.removeFirst();
}
