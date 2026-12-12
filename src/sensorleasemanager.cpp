#include "sensorleasemanager.h"
#include "subsystemcontroller.h"

#include <QDateTime>
#include <QJsonArray>
#include <QUuid>
#include <QSet>
#include <climits>
#include <QDebug>

SensorLeaseManager::SensorLeaseManager(SensorController *controller, QObject *parent)
    : QObject(parent)
    , m_controller(controller)
    , m_subsystems(nullptr)
{
    m_expiryTimer.setSingleShot(true);
    m_expiryTimer.setTimerType(Qt::CoarseTimer);
    connect(&m_expiryTimer, &QTimer::timeout,
            this, &SensorLeaseManager::expireLeases);
    m_retryTimer.setTimerType(Qt::CoarseTimer);
    connect(&m_retryTimer, &QTimer::timeout,
            this, &SensorLeaseManager::retryPendingSensorStates);
    if (m_controller) {
        connect(m_controller, &SensorController::backendChanged,
                this, [this](const QString &) {
            expireLeases();
            applyProfileConfig(m_profileConfig);
        });
    }
}

void SensorLeaseManager::setSubsystemController(
    SubsystemController *subsystems)
{
    m_subsystems = subsystems;
}

QString SensorLeaseManager::canonicalSensorName(const QString &sensorName)
{
    QString name = sensorName.trimmed().toLower();
    if (name == QLatin1String("hr") ||
        name == QLatin1String("heartrate") ||
        name == QLatin1String("hrm") ||
        name == QLatin1String("hrmsensor")) {
        return QStringLiteral("heart_rate");
    }
    if (name == QLatin1String("steps") ||
        name == QLatin1String("stepcounter") ||
        name == QLatin1String("stepcountersensor")) {
        return QStringLiteral("step_count");
    }
    if (name == QLatin1String("als"))
        return QStringLiteral("ambient_light");
    return name;
}

QSet<QString> SensorLeaseManager::requiredSubsystems(
    const QString &sensorName)
{
    QSet<QString> result;
    result.insert(QStringLiteral("sensors"));
    if (canonicalSensorName(sensorName) == QLatin1String("gps"))
        result.insert(QStringLiteral("gnss"));
    return result;
}

QString SensorLeaseManager::acquireLease(const QString &caller,
                                         const QString &purpose,
                                         const QString &sensorName,
                                         int minIntervalMs,
                                         int ttlMs)
{
    const QString sensor = canonicalSensorName(sensorName);
    const QString cleanCaller = caller.trimmed();
    const QString cleanPurpose = purpose.trimmed();

    QJsonObject details;
    details[QStringLiteral("caller")] = cleanCaller;
    details[QStringLiteral("purpose")] = cleanPurpose;
    details[QStringLiteral("requested_interval_ms")] = minIntervalMs;
    details[QStringLiteral("ttl_ms")] = ttlMs;

    if (!m_controller || cleanCaller.isEmpty() || cleanPurpose.isEmpty() ||
        sensor.isEmpty() || minIntervalMs <= 0 || ttlMs <= 0 ||
        ttlMs > MAX_LEASE_TTL_MS) {
        details[QStringLiteral("reason")] = !m_controller
            ? QStringLiteral("no_controller")
            : QStringLiteral("unsupported_or_invalid");
        recordAudit(QStringLiteral("lease_rejected"), sensor, details);
        return QString();
    }

    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    Lease lease;
    lease.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    lease.caller = cleanCaller;
    lease.purpose = cleanPurpose;
    lease.sensorName = sensor;
    lease.intervalMs = minIntervalMs;
    lease.ttlMs = ttlMs;
    lease.acquiredAtMs = nowMs;
    lease.expiresAtMs = nowMs + ttlMs;

    QString subsystemOwner;
    if (m_subsystems) {
        subsystemOwner = QStringLiteral("sensor-lease:") + lease.id;
        const bool accepted =
            m_subsystems->usesAsyncTransactions() ||
            m_subsystems->isTransitioning()
                ? m_subsystems->requestRequirements(
                    subsystemOwner, requiredSubsystems(sensor),
                    QStringLiteral("sensor lease %1/%2")
                        .arg(cleanCaller, cleanPurpose))
                : m_subsystems->setRequirements(
                    subsystemOwner, requiredSubsystems(sensor),
                    QStringLiteral("sensor lease %1/%2")
                        .arg(cleanCaller, cleanPurpose));
        if (!accepted) {
            m_subsystems->cancelPendingRequirements(
                subsystemOwner, QStringLiteral("lease rejected"));
            details[QStringLiteral("reason")] =
                QStringLiteral("subsystem_transaction_failed");
            recordAudit(QStringLiteral("lease_rejected"), sensor, details);
            return QString();
        }
    }

    if (!m_controller->isReady() && m_subsystems) {
        m_leases.insert(lease.id, lease);
        if (!subsystemOwner.isEmpty())
            m_leaseSubsystemOwners[lease.id] = subsystemOwner;
        details[QStringLiteral("lease_id")] = lease.id;
        details[QStringLiteral("state")] =
            QStringLiteral("pending_backend");
        recordAudit(QStringLiteral("lease_pending"), sensor, details);
        scheduleExpiry();
        emit leasesChanged();
        return lease.id;
    }

    if (!m_controller->isReady() || !m_controller->isAvailable(sensor)) {
        if (m_subsystems && !subsystemOwner.isEmpty()) {
            if (m_subsystems->usesAsyncTransactions() ||
                m_subsystems->isTransitioning()) {
                m_subsystems->requestRequirements(
                    subsystemOwner, QSet<QString>(),
                    QStringLiteral("sensor unavailable"));
            } else {
                m_subsystems->setRequirements(
                    subsystemOwner, QSet<QString>(),
                    QStringLiteral("sensor unavailable"));
            }
        }
        details[QStringLiteral("reason")] = !m_controller->isReady()
            ? QStringLiteral("backend_not_ready")
            : QStringLiteral("sensor_unavailable");
        recordAudit(QStringLiteral("lease_rejected"), sensor, details);
        return QString();
    }

    m_leases.insert(lease.id, lease);
    if (!subsystemOwner.isEmpty())
        m_leaseSubsystemOwners[lease.id] = subsystemOwner;

    if (!applyEffectiveState(sensor)) {
        details[QStringLiteral("lease_id")] = lease.id;
        details[QStringLiteral("reason")] = QStringLiteral("controller_apply_failed");
        details[QStringLiteral("state")] = QStringLiteral("pending_apply");
        recordAudit(QStringLiteral("lease_pending"), sensor, details);
        scheduleExpiry();
        emit leasesChanged();
        return lease.id;
    }

    details[QStringLiteral("lease_id")] = lease.id;
    details[QStringLiteral("effective_interval_ms")] = effectiveInterval(sensor);
    recordAudit(QStringLiteral("lease_acquired"), sensor, details);
    scheduleExpiry();
    emit leasesChanged();
    return lease.id;
}

bool SensorLeaseManager::releaseLease(const QString &leaseId,
                                      const QString &caller)
{
    const auto it = m_leases.constFind(leaseId);
    if (it == m_leases.constEnd() || (!caller.isEmpty() && it->caller != caller))
        return false;

    const Lease lease = *it;
    m_leases.remove(lease.id);
    const bool applied = applyEffectiveState(lease.sensorName);
    const QString subsystemOwner =
        m_leaseSubsystemOwners.value(lease.id);
    if (applied && !subsystemOwner.isEmpty()) {
        if (m_subsystems)
            m_subsystems->usesAsyncTransactions() ||
                m_subsystems->isTransitioning()
                ? m_subsystems->requestRequirements(
                    subsystemOwner, QSet<QString>(),
                    QStringLiteral("sensor lease released"))
                : m_subsystems->setRequirements(
                    subsystemOwner, QSet<QString>(),
                    QStringLiteral("sensor lease released"));
        m_leaseSubsystemOwners.remove(lease.id);
    } else if (!subsystemOwner.isEmpty()) {
        m_pendingSubsystemReleases[lease.sensorName].insert(subsystemOwner);
    }

    QJsonObject details;
    details[QStringLiteral("lease_id")] = lease.id;
    details[QStringLiteral("caller")] = lease.caller;
    details[QStringLiteral("purpose")] = lease.purpose;
    details[QStringLiteral("effective_interval_ms")] =
        effectiveInterval(lease.sensorName);
    recordAudit(QStringLiteral("lease_released"), lease.sensorName, details);
    scheduleExpiry();
    emit leasesChanged();
    return applied;
}

bool SensorLeaseManager::renewLease(const QString &leaseId, int ttlMs,
                                    const QString &caller)
{
    if (ttlMs <= 0 || ttlMs > MAX_LEASE_TTL_MS)
        return false;

    auto it = m_leases.find(leaseId);
    if (it == m_leases.end() || (!caller.isEmpty() && it->caller != caller))
        return false;

    it->ttlMs = ttlMs;
    it->expiresAtMs = QDateTime::currentMSecsSinceEpoch() + ttlMs;
    QJsonObject details;
    details[QStringLiteral("lease_id")] = it->id;
    details[QStringLiteral("caller")] = it->caller;
    details[QStringLiteral("ttl_ms")] = ttlMs;
    recordAudit(QStringLiteral("lease_renewed"), it->sensorName, details);
    scheduleExpiry();
    emit leasesChanged();
    return true;
}

bool SensorLeaseManager::updateLeaseInterval(
    const QString &leaseId, int minIntervalMs, const QString &caller)
{
    if (minIntervalMs <= 0)
        return false;

    auto it = m_leases.find(leaseId);
    if (it == m_leases.end() || (!caller.isEmpty() && it->caller != caller))
        return false;

    const int previous = it->intervalMs;
    if (previous == minIntervalMs)
        return true;
    it->intervalMs = minIntervalMs;
    const bool applied = applyEffectiveState(it->sensorName);
    if (!applied) {
        it = m_leases.find(leaseId);
        if (it != m_leases.end()) {
            it->intervalMs = previous;
            applyEffectiveState(it->sensorName);
        }
        return false;
    }
    emit leasesChanged();
    return true;
}

bool SensorLeaseManager::applyProfileConfig(const SensorConfig &config)
{
    m_profileConfig = config;
    if (!m_controller)
        return false;

    QSet<QString> sensors;
    for (auto it = m_leases.constBegin(); it != m_leases.constEnd(); ++it)
        sensors.insert(it->sensorName);

    // Do not stop a leased sensor just to reapply its lease a moment later.
    bool applied = m_controller->applyConfig(config, sensors);
    for (const QString &sensor : sensors)
        applied = applyEffectiveState(sensor) && applied;

    QJsonObject details;
    details[QStringLiteral("backend")] = m_controller->backendName();
    details[QStringLiteral("applied")] = applied;
    recordAudit(QStringLiteral("profile_applied"), QString(), details);

    return applied;
}

int SensorLeaseManager::effectiveInterval(const QString &sensorName) const
{
    const QString sensor = canonicalSensorName(sensorName);
    int intervalMs = 0;
    for (auto it = m_leases.constBegin(); it != m_leases.constEnd(); ++it) {
        if (it->sensorName != sensor)
            continue;
        if (intervalMs == 0 || it->intervalMs < intervalMs)
            intervalMs = it->intervalMs;
    }
    return intervalMs;
}

int SensorLeaseManager::leaseCount(const QString &sensorName) const
{
    const QString sensor = canonicalSensorName(sensorName);
    int count = 0;
    for (auto it = m_leases.constBegin(); it != m_leases.constEnd(); ++it) {
        if (sensor.isEmpty() || it->sensorName == sensor)
            ++count;
    }
    return count;
}

bool SensorLeaseManager::hasLease(const QString &leaseId) const
{
    return m_leases.contains(leaseId);
}

bool SensorLeaseManager::leaseVerified(const QString &leaseId) const
{
    if (!m_leases.contains(leaseId))
        return false;
    const QString owner = m_leaseSubsystemOwners.value(leaseId);
    if (owner.isEmpty() || !m_subsystems)
        return true;
    const Lease lease = m_leases.value(leaseId);
    return m_subsystems->isRequirementsApplied(
        owner, requiredSubsystems(lease.sensorName));
}

bool SensorLeaseManager::leaseStateVerified(const QString &leaseId) const
{
    const auto it = m_leases.constFind(leaseId);
    if (it == m_leases.constEnd() || !m_controller ||
        !m_controller->isReady() ||
        !m_controller->isAvailable(it->sensorName) ||
        m_pendingSensorStates.contains(it->sensorName)) {
        return false;
    }
    if (!leaseVerified(leaseId))
        return false;
    const int applied =
        m_controller->appliedIntervalMs(it->sensorName);
    const int effective = effectiveInterval(it->sensorName);
    return effective > 0 && applied > 0 && applied <= effective;
}

bool SensorLeaseManager::applyEffectiveState(const QString &sensorName)
{
    if (!m_controller)
        return false;

    const int intervalMs = effectiveInterval(sensorName);
    const bool applied = m_controller->setSensorInterval(sensorName, intervalMs);
    QJsonObject details;
    details[QStringLiteral("requested_interval_ms")] = intervalMs;
    details[QStringLiteral("applied_interval_ms")] =
        m_controller->appliedIntervalMs(sensorName);
    details[QStringLiteral("backend")] = m_controller->backendName();
    details[QStringLiteral("applied")] = applied;
    recordAudit(QStringLiteral("sensor_state_applied"), sensorName, details);
    if (applied) {
        m_pendingSensorStates.remove(sensorName);
        const QSet<QString> pendingOwners =
            m_pendingSubsystemReleases.value(sensorName);
        if (m_subsystems) {
            for (const QString &owner : pendingOwners)
                m_subsystems->usesAsyncTransactions() ||
                    m_subsystems->isTransitioning()
                    ? m_subsystems->requestRequirements(
                        owner, QSet<QString>(),
                        QStringLiteral("sensor state restored"))
                    : m_subsystems->setRequirements(
                        owner, QSet<QString>(),
                        QStringLiteral("sensor state restored"));
        }
        m_pendingSubsystemReleases.remove(sensorName);
        for (auto it = m_leaseSubsystemOwners.begin();
             it != m_leaseSubsystemOwners.end();) {
            if (pendingOwners.contains(it.value()))
                it = m_leaseSubsystemOwners.erase(it);
            else
                ++it;
        }
        if (m_pendingSensorStates.isEmpty())
            m_retryTimer.stop();
    } else {
        m_pendingSensorStates.insert(sensorName);
        if (!m_retryTimer.isActive())
            m_retryTimer.start(5000);
    }
    return applied;
}

void SensorLeaseManager::retryPendingSensorStates()
{
    const QList<QString> pending = m_pendingSensorStates.toList();
    for (const QString &sensor : pending) {
        QJsonObject details;
        details[QStringLiteral("retry")] = true;
        details[QStringLiteral("requested_interval_ms")] =
            effectiveInterval(sensor);
        recordAudit(QStringLiteral("sensor_state_retry"), sensor, details);
        applyEffectiveState(sensor);
    }
    if (m_pendingSensorStates.isEmpty())
        m_retryTimer.stop();
}

void SensorLeaseManager::expireLeases()
{
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    QVector<Lease> expired;
    for (auto it = m_leases.constBegin(); it != m_leases.constEnd(); ++it) {
        if (it->expiresAtMs <= nowMs)
            expired.append(*it);
    }

    QSet<QString> changedSensors;
    for (const Lease &lease : expired) {
        m_leases.remove(lease.id);
        changedSensors.insert(lease.sensorName);
        const QString subsystemOwner =
            m_leaseSubsystemOwners.value(lease.id);
        if (!subsystemOwner.isEmpty())
            m_pendingSubsystemReleases[lease.sensorName]
                .insert(subsystemOwner);
        QJsonObject details;
        details[QStringLiteral("lease_id")] = lease.id;
        details[QStringLiteral("caller")] = lease.caller;
        details[QStringLiteral("purpose")] = lease.purpose;
        details[QStringLiteral("expired_at_ms")] = lease.expiresAtMs;
        recordAudit(QStringLiteral("lease_expired"), lease.sensorName, details);
        emit leaseExpired(lease.id, lease.sensorName);
    }

    for (const QString &sensor : changedSensors)
        applyEffectiveState(sensor);

    if (!expired.isEmpty())
        emit leasesChanged();
    scheduleExpiry();
}

void SensorLeaseManager::scheduleExpiry()
{
    qint64 nextExpiry = 0;
    for (auto it = m_leases.constBegin(); it != m_leases.constEnd(); ++it) {
        if (nextExpiry == 0 || it->expiresAtMs < nextExpiry)
            nextExpiry = it->expiresAtMs;
    }

    if (nextExpiry == 0) {
        m_expiryTimer.stop();
        return;
    }

    const qint64 delayMs = qMax<qint64>(
        1, nextExpiry - QDateTime::currentMSecsSinceEpoch());
    m_expiryTimer.start(static_cast<int>(qMin<qint64>(delayMs, INT_MAX)));
}

QJsonObject SensorLeaseManager::leaseToJson(const Lease &lease) const
{
    QJsonObject object;
    object[QStringLiteral("lease_id")] = lease.id;
    object[QStringLiteral("caller")] = lease.caller;
    object[QStringLiteral("purpose")] = lease.purpose;
    object[QStringLiteral("sensor")] = lease.sensorName;
    object[QStringLiteral("interval_ms")] = lease.intervalMs;
    object[QStringLiteral("ttl_ms")] = lease.ttlMs;
    object[QStringLiteral("acquired_at_ms")] = lease.acquiredAtMs;
    object[QStringLiteral("expires_at_ms")] = lease.expiresAtMs;
    return object;
}

void SensorLeaseManager::recordAudit(const QString &event,
                                     const QString &sensorName,
                                     const QJsonObject &details)
{
    QJsonObject entry;
    entry[QStringLiteral("ts_ms")] = QDateTime::currentMSecsSinceEpoch();
    entry[QStringLiteral("event")] = event;
    if (!sensorName.isEmpty())
        entry[QStringLiteral("sensor")] = sensorName;
    entry[QStringLiteral("details")] = details;
    m_auditEvents.append(entry);
    while (m_auditEvents.size() > MAX_AUDIT_EVENTS)
        m_auditEvents.removeFirst();
}

QJsonObject SensorLeaseManager::diagnostics() const
{
    QJsonObject result;
    QJsonArray leases;
    QJsonObject applied;
    QSet<QString> sensors;
    for (auto it = m_leases.constBegin(); it != m_leases.constEnd(); ++it) {
        leases.append(leaseToJson(*it));
        sensors.insert(it->sensorName);
    }
    sensors.unite(m_pendingSensorStates);
    for (const QString &sensor : sensors) {
        QJsonObject state;
        const int effective = effectiveInterval(sensor);
        const int interval = m_controller
            ? m_controller->appliedIntervalMs(sensor) : 0;
        state[QStringLiteral("effective_interval_ms")] = effective;
        state[QStringLiteral("applied_interval_ms")] = interval;
        state[QStringLiteral("lease_count")] = leaseCount(sensor);
        state[QStringLiteral("state_verified")] =
            !m_pendingSensorStates.contains(sensor) &&
            (effective <= 0 || (interval > 0 && interval <= effective));
        applied[sensor] = state;
    }

    QJsonArray available;
    if (m_controller) {
        for (const QString &sensor : m_controller->availableSensors())
            available.append(sensor);
    }

    QJsonArray audit;
    for (const QJsonObject &event : m_auditEvents)
        audit.append(event);

    result[QStringLiteral("backend")] = m_controller
        ? m_controller->backendName() : QStringLiteral("none");
    result[QStringLiteral("backend_ready")] = m_controller
        ? m_controller->isReady() : false;
    if (m_controller) {
        QJsonObject motionGate;
        motionGate[QStringLiteral("capabilities")] =
            m_controller->motionGateCapabilities().toJson();
        motionGate[QStringLiteral("reading")] =
            m_controller->lastMotionGateReading().toJson();
        result[QStringLiteral("motion_gate")] = motionGate;
    } else {
        SensorController::MotionGateCapabilities capabilities;
        SensorController::MotionGateReading reading;
        QJsonObject motionGate;
        motionGate[QStringLiteral("capabilities")] =
            capabilities.toJson();
        motionGate[QStringLiteral("reading")] = reading.toJson();
        result[QStringLiteral("motion_gate")] = motionGate;
    }
    result[QStringLiteral("available_sensors")] = available;
    result[QStringLiteral("leases")] = leases;
    result[QStringLiteral("applied")] = applied;
    QJsonArray pending;
    for (const QString &sensor : m_pendingSensorStates)
        pending.append(sensor);
    result[QStringLiteral("pending_sensor_states")] = pending;
    result[QStringLiteral("audit")] = audit;
    return result;
}
