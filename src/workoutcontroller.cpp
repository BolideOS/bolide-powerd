#include "workoutcontroller.h"

#include "healthmonitor.h"
#include "kernelwakelock.h"
#include "profilemanager.h"
#include "sensorcontroller.h"
#include "sensorleasemanager.h"
#include "subsystemcontroller.h"
#include "subsystempolicy.h"

#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QScopedValueRollback>
#include <QUuid>
#include <QDebug>
#include <algorithm>
#include <iterator>
#include <limits>

const QString WorkoutController::kWorkoutCaller =
    QStringLiteral("bolide-powerd-workout");

namespace {

const char kWakeLockName[] = "bolide-workout";

int heartRateInterval(SensorMode mode)
{
    switch (mode) {
    case SensorMode::Workout: return 1000;
    case SensorMode::High: return 60000;
    case SensorMode::Medium: return 300000;
    case SensorMode::Low: return 1800000;
    case SensorMode::Off: return 0;
    }
    return 0;
}

int barometerInterval(BaroMode mode)
{
    switch (mode) {
    case BaroMode::High: return 60000;
    case BaroMode::Low: return 600000;
    case BaroMode::Off: return 0;
    }
    return 0;
}

const qint64 MAX_HEART_RATE_COVER_MS = 300000;
const qint64 STRAP_HEART_RATE_VALID_MS = 10000;

QJsonObject idleMetrics()
{
    QJsonObject result;
    result[QStringLiteral("heart_rate")] = 0;
    result[QStringLiteral("distance_m")] = 0.0;
    result[QStringLiteral("elevation_gain_m")] = 0.0;
    result[QStringLiteral("altitude_m")] = 0.0;
    result[QStringLiteral("calories")] = 0;
    result[QStringLiteral("steps")] = 0;
    result[QStringLiteral("current_pace")] = 0.0;
    result[QStringLiteral("speed_mps")] = 0.0;
    result[QStringLiteral("latitude")] = 0.0;
    result[QStringLiteral("longitude")] = 0.0;
    result[QStringLiteral("accuracy_m")] = 0.0;
    result[QStringLiteral("pressure_pa")] = 0.0;
    return result;
}

} // namespace

QJsonObject WorkoutController::SamplingPolicy::toJson() const
{
    QJsonObject result;
    result[QStringLiteral("step_interval_ms")] = stepIntervalMs;
    result[QStringLiteral("heart_rate_required")] = heartRateRequired;
    result[QStringLiteral("heart_rate_moving_ms")] = heartRateMovingMs;
    result[QStringLiteral("heart_rate_stationary_ms")] =
        heartRateStationaryMs;
    result[QStringLiteral("gps_required")] = gpsRequired;
    result[QStringLiteral("gps_moving_ms")] = gpsMovingMs;
    result[QStringLiteral("gps_stationary_ms")] = gpsStationaryMs;
    result[QStringLiteral("barometer_required")] = barometerRequired;
    result[QStringLiteral("barometer_ms")] = barometerMs;
    result[QStringLiteral("lease_ttl_ms")] = leaseTtlMs;
    result[QStringLiteral("motion_source")] =
        QStringLiteral("step_counter");
    return result;
}

WorkoutController::WorkoutController(
    ProfileManager *profiles, SubsystemController *subsystems,
    SensorController *sensors, SensorLeaseManager *leases,
    HealthMonitor *health, HealthStore *store, QObject *parent)
    : QObject(parent)
    , m_active(false)
    , m_paused(false)
    , m_startPhase(StartPhase::Idle)
    , m_profileRequirementsVerified(false)
    , m_completingResume(false)
    , m_startTimestampMs(0)
    , m_pauseTimestampMs(0)
    , m_elapsedBeforeResumeMs(0)
    , m_resumeTimestampMs(0)
    , m_lastHeartbeatMs(0)
    , m_lastPersistedMs(0)
    , m_lastPublishedMs(0)
    , m_lastMovementMs(0)
    , m_lastStepCounter(-1)
    , m_lastStepSourceTs(0)
    , m_lastStepSequence(0)
    , m_lastHeartRateBackendGeneration(0)
    , m_lastHeartRateSessionMarker(0)
    , m_lastHeartRateSequence(0)
    , m_lastHeartRateMs(0)
    , m_gpsVerified(false)
    , m_barometerVerified(false)
    , m_moving(false)
    , m_pauseGraceMs(DEFAULT_PAUSE_GRACE_MS)
    , m_recoveryMaxAgeMs(DEFAULT_RECOVERY_MAX_AGE_MS)
    , m_profiles(profiles)
    , m_subsystems(subsystems)
    , m_sensors(sensors)
    , m_leases(leases)
    , m_health(health)
    , m_store(store)
    , m_metrics(idleMetrics())
    , m_heartbeatTimer()
    , m_pauseGraceTimer()
    , m_startVerificationTimer()
    , m_startVerificationDeadlineMs(0)
    , m_lastStartLeaseRenewalMs(0)
    , m_advancingStart(false)
    , m_startVerificationTimeoutMs(
          DEFAULT_START_VERIFICATION_TIMEOUT_MS)
{
    m_heartbeatTimer.setTimerType(Qt::CoarseTimer);
    m_heartbeatTimer.setInterval(HEARTBEAT_INTERVAL_MS);
    connect(&m_heartbeatTimer, &QTimer::timeout,
            this, &WorkoutController::onHeartbeat);
    m_pauseGraceTimer.setSingleShot(true);
    m_pauseGraceTimer.setTimerType(Qt::CoarseTimer);
    connect(&m_pauseGraceTimer, &QTimer::timeout,
            this, &WorkoutController::onPauseGraceElapsed);
    m_startVerificationTimer.setTimerType(Qt::CoarseTimer);
    m_startVerificationTimer.setInterval(START_VERIFICATION_POLL_MS);
    connect(&m_startVerificationTimer, &QTimer::timeout,
            this, &WorkoutController::onStartVerificationTick);
    if (m_leases) {
        connect(m_leases, &SensorLeaseManager::leaseExpired,
                this, &WorkoutController::onLeaseExpired);
        connect(m_leases, &SensorLeaseManager::leasesChanged,
                this, &WorkoutController::onLeaseStateChanged);
    }
    if (m_subsystems) {
        connect(m_subsystems, &SubsystemController::requirementsApplied,
                this, &WorkoutController::onRequirementsApplied);
        connect(m_subsystems, &SubsystemController::transitionFailed,
                this, &WorkoutController::onSubsystemTransitionFailed);
    }
    if (m_sensors) {
        connect(m_sensors, &SensorController::backendChanged,
                this, &WorkoutController::onBackendChanged);
        connect(m_sensors, &SensorController::sensorError,
                this, [this](const QString &sensor, const QString &error) {
            if (m_active || !m_sessionId.isEmpty())
                recordFault(sensor, error);
        });
        // A High workout asks for 1 Hz heart rate; the heartbeat alone would
        // keep only one reading per tick.
        connect(m_sensors, &SensorController::heartRateReadingAvailable,
                this, [this](const SensorController::SensorReading &reading) {
            if (m_active && !m_paused && reading.valid &&
                m_policy.heartRateRequired &&
                m_policy.heartRateMovingMs <= 1000) {
                collectHeartRateMetric(
                    reading, QDateTime::currentMSecsSinceEpoch());
            }
        });
        connect(m_sensors, &SensorController::gpsReadingAvailable,
                this, [this](const SensorController::SensorReading &reading) {
            if (m_active && !m_paused && m_policy.gpsRequired)
                collectGpsMetric(
                    reading, QDateTime::currentMSecsSinceEpoch());
        });
    }
}

WorkoutController::~WorkoutController()
{
    releaseWakeLock();
    // Until recover() has run, only the saved state is complete.
    if (m_recoveryPending)
        return;
    const QString status =
        m_state.value(QStringLiteral("status")).toString();
    if (!m_active && status != QLatin1String("starting") &&
        status != QLatin1String("resuming")) {
        return;
    }
    m_startVerificationTimer.stop();
    m_lastHeartbeatMs = QDateTime::currentMSecsSinceEpoch();
    applySensorConfig(pausedSensorConfig(), true);
    releaseAllLeases();
    flushSamples();
    persistState();
}

QString WorkoutController::profileForWorkout(
    const QString &workoutType) const
{
    if (!m_profiles)
        return QString();
    const QString global =
        m_profiles->workoutProfileId(workoutType);
    if (!global.isEmpty())
        return global;
    const PowerProfile active = m_profiles->activeProfile();
    if (active.automation.workout_profiles.contains(workoutType))
        return active.automation.workout_profiles.value(workoutType);
    return QString();
}

WorkoutController::SamplingPolicy WorkoutController::samplingPolicy(
    const QString &workoutType, const PowerProfile &profile) const
{
    SamplingPolicy policy;
    // A day out: enough points for a track, without running the receiver all
    // the time.
    if (profile.id == QLatin1String("hike_balanced")) {
        policy.heartRateRequired = true;
        policy.heartRateMovingMs = 15000;
        policy.heartRateStationaryMs = 60000;
        policy.gpsRequired = true;
        policy.gpsMovingMs = 60000;
        policy.gpsStationaryMs = 300000;
        policy.barometerRequired = true;
        policy.barometerMs = 600000;
        return policy;
    }

    policy.heartRateRequired =
        profile.sensors.heart_rate != SensorMode::Off;
    // "High" records continuously during a workout; its 60 s interval is for
    // all-day monitoring. Lower modes keep their battery-saving interval.
    policy.heartRateMovingMs =
        profile.sensors.heart_rate == SensorMode::High
            ? 1000
            : qMax(1000, heartRateInterval(profile.sensors.heart_rate));
    policy.heartRateStationaryMs = policy.heartRateMovingMs;
    policy.gpsRequired = profile.sensors.gps != GpsMode::Off;
    policy.gpsMovingMs =
        profile.sensors.gps == GpsMode::Continuous ? 1000 : 60000;
    policy.gpsStationaryMs =
        profile.sensors.gps == GpsMode::Continuous ? 1000 : 300000;
    policy.barometerRequired =
        profile.sensors.barometer != BaroMode::Off;
    // The receiver keeps the system awake anyway, so follow the climbs.
    policy.barometerMs = profile.sensors.gps == GpsMode::Continuous
        ? 10000
        : qMax(60000, barometerInterval(profile.sensors.barometer));
    return policy;
}

QJsonArray WorkoutController::profileChoices() const
{
    static const struct { const char *id, *name, *description; } kChoices[] = {
        {"week", "Normal",
         "Steps, and heart rate every 10 minutes. Same as every day."},
        {"health_indoor", "GPS off",
         "Steps, and heart rate every second. For walks and indoors."},
        {"health_outdoor", "GPS on",
         "Steps, heart rate every second and GPS."},
        {"hike_balanced", "GPS on, long hike",
         "GPS every minute, heart rate every 15 seconds. Saves battery."},
        {"ultra_saver_outdoor", "GPS on, ultra hike",
         "GPS every minute, heart rate every 30 minutes. Lasts longest."},
        {"performance_outdoor", "GPS on, phone linked",
         "Like GPS on, and Bluetooth stays on. Uses the most battery."},
    };
    QJsonArray choices;
    if (!m_profiles)
        return choices;
    const auto append = [&](const PowerProfile &profile, const QString &name,
                            const QString &description) {
        const SamplingPolicy policy = samplingPolicy(QString(), profile);
        choices.append(QJsonObject{
            {QStringLiteral("id"), profile.id},
            {QStringLiteral("name"), name},
            {QStringLiteral("description"), description},
            {QStringLiteral("heart_rate_ms"),
             policy.heartRateRequired ? policy.heartRateMovingMs : 0},
            {QStringLiteral("gps_ms"),
             policy.gpsRequired ? policy.gpsMovingMs : 0}});
    };
    for (const auto &choice : kChoices) {
        const PowerProfile profile =
            m_profiles->profile(QString::fromLatin1(choice.id));
        if (profile.isValid())
            append(profile, QString::fromLatin1(choice.name),
                   QString::fromLatin1(choice.description));
    }
    const QList<QString> assigned = m_profiles->workoutProfiles().values();
    for (const PowerProfile &profile : m_profiles->profiles()) {
        const bool listed = std::any_of(
            std::begin(kChoices), std::end(kChoices), [&](const auto &choice) {
                return profile.id == QLatin1String(choice.id);
            });
        if (!listed && (!profile.builtin || assigned.contains(profile.id)))
            append(profile, profile.name, profile.description);
    }
    return choices;
}

SensorConfig WorkoutController::pausedSensorConfig() const
{
    return SensorConfig();
}

bool WorkoutController::startWorkout(const QString &workoutType)
{
    if (!m_profiles || !m_sensors || !m_leases || !m_store) {
        recordFault(QStringLiteral("controller"), QStringLiteral("unavailable"));
        return false;
    }
    if (workoutType.isEmpty()) {
        recordFault(QStringLiteral("workout"), QStringLiteral("empty_type"));
        return false;
    }
    if (m_active || m_recoveryPending || m_startPhase != StartPhase::Idle ||
        m_state.value(QStringLiteral("status")).toString() ==
            QLatin1String("starting") ||
        m_state.value(QStringLiteral("status")).toString() ==
            QLatin1String("resuming")) {
        recordFault(QStringLiteral("workout"), QStringLiteral("already_active"));
        return false;
    }

    const QString profileId = profileForWorkout(workoutType);
    const PowerProfile profile = m_profiles->profile(profileId);
    if (profileId.isEmpty() || !profile.isValid()) {
        recordFault(QStringLiteral("profile"), QStringLiteral("mapping_missing"));
        return false;
    }

    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    m_sessionId = QStringLiteral("workout-") +
        QUuid::createUuid().toString(QUuid::WithoutBraces);
    m_workoutType = workoutType;
    m_profileId = profile.id;
    m_previousProfileId = m_profiles->activeProfileId();
    m_policy = samplingPolicy(workoutType, profile);
    m_active = false;
    m_paused = false;
    m_startPhase = StartPhase::Idle;
    m_profileRequirementsVerified = false;
    m_completingResume = false;
    m_startTimestampMs = nowMs;
    m_pauseTimestampMs = 0;
    m_elapsedBeforeResumeMs = 0;
    m_resumeTimestampMs = nowMs;
    m_lastHeartbeatMs = nowMs;
    m_lastPersistedMs = 0;
    m_lastPublishedMs = 0;
    m_lastMovementMs = nowMs;
    m_lastStepCounter = -1;
    m_lastStepSourceTs = 0;
    m_lastStepSequence = 0;
    m_lastHeartRateBackendGeneration = 0;
    m_lastHeartRateSessionMarker = 0;
    m_lastHeartRateSequence = 0;
    m_lastHeartRateMs = 0;
    m_lastStrapHeartRateMs = 0;
    m_gpsCursor = SourceCursor();
    m_barometerCursor = SourceCursor();
    m_gpsVerified = false;
    m_barometerVerified = false;
    m_gpsSource.clear();
    m_barometerSource.clear();
    m_moving = false;
    m_faults = QJsonObject();
    m_metrics = idleMetrics();
    m_track.start(WorkoutTrack::maxSpeedFor(workoutType));
    m_pendingSamples.clear();
    m_leaseIds.clear();

    m_state = QJsonObject();
    m_state[QStringLiteral("active")] = false;
    m_state[QStringLiteral("paused")] = false;
    m_state[QStringLiteral("status")] = QStringLiteral("starting");
    m_state[QStringLiteral("recoverable")] = true;
    m_state[QStringLiteral("session_id")] = m_sessionId;
    m_state[QStringLiteral("workout_type")] = workoutType;
    m_state[QStringLiteral("profile_id")] = profile.id;
    m_state[QStringLiteral("previous_profile_id")] = m_previousProfileId;
    m_state[QStringLiteral("start_timestamp_ms")] =
        static_cast<double>(nowMs);
    m_state[QStringLiteral("last_heartbeat")] =
        static_cast<double>(nowMs);
    m_state[QStringLiteral("source")] = QStringLiteral("powerd");
    m_state[QStringLiteral("persistence_authoritative")] = false;
    m_state[QStringLiteral("sampling_policy")] = m_policy.toJson();
    m_startVerificationDeadlineMs =
        nowMs + m_startVerificationTimeoutMs;

    if (!persistState())
        return false;
    emit starting();
    if (!beginProfileTransaction(
            profile, QStringLiteral("workout start ") + workoutType)) {
        // The start step already rolled back with its specific reason.
        if (m_startPhase == StartPhase::Idle)
            return false;
        return rollbackStart(QStringLiteral("profile_transaction_failed"));
    }
    if (m_startPhase != StartPhase::Idle) {
        syncWakeLock();
        persistState();
        m_startVerificationTimer.start();
        m_heartbeatTimer.start();
        publishState(true);
    }
    return true;
}

bool WorkoutController::beginProfileTransaction(
    const PowerProfile &profile, const QString &reason)
{
    const QSet<QString> requirements =
        profileSubsystemRequirements(profile);
    if (!m_subsystems) {
        m_startPhase = StartPhase::ProfileRequirementsPending;
        m_profileRequirementsVerified = true;
        return advanceStartTransition();
    }

    m_startPhase = StartPhase::ProfileRequirementsPending;
    m_profileRequirementsVerified =
        m_subsystems->isRequirementsApplied(
            QStringLiteral("profile"), requirements);
    const bool accepted =
        m_subsystems->usesAsyncTransactions() ||
        m_subsystems->isTransitioning()
            ? m_subsystems->requestRequirements(
                QStringLiteral("profile"), requirements, reason)
            : m_subsystems->setRequirements(
                QStringLiteral("profile"), requirements, reason);
    if (!accepted) {
        m_subsystems->cancelPendingRequirements(
            QStringLiteral("profile"),
            QStringLiteral("workout transaction rejected"));
        return false;
    }
    if (m_subsystems->isRequirementsApplied(
            QStringLiteral("profile"), requirements)) {
        m_profileRequirementsVerified = true;
    }
    return advanceStartTransition();
}

bool WorkoutController::commitProfileTransaction()
{
    const PowerProfile profile = m_profiles
        ? m_profiles->profile(m_profileId) : PowerProfile();
    if (!profile.isValid())
        return false;
    if (!m_profiles->setActiveProfile(profile.id)) {
        if (m_subsystems) {
            m_subsystems->setRequirements(
                QStringLiteral("profile"),
                profileSubsystemRequirements(m_profiles->activeProfile()),
                QStringLiteral("workout profile rollback"));
        }
        return false;
    }
    if (!m_profiles->saveProfiles()) {
        m_profiles->setActiveProfile(m_previousProfileId);
        if (m_subsystems) {
            m_subsystems->setRequirements(
                QStringLiteral("profile"),
                profileSubsystemRequirements(m_profiles->activeProfile()),
                QStringLiteral("workout profile persistence rollback"));
        }
        return false;
    }
    applySensorConfig(profile.sensors, true);
    return true;
}

QString WorkoutController::startPhaseName() const
{
    switch (m_startPhase) {
    case StartPhase::ProfileRequirementsPending:
        return QStringLiteral("profile_requirements_pending");
    case StartPhase::LeaseVerificationPending:
        return QStringLiteral("lease_verification_pending");
    case StartPhase::Idle:
        return QString();
    }
    return QString();
}

QSet<QString> WorkoutController::requiredStartSensors() const
{
    QSet<QString> result{
        QStringLiteral("step_count")};
    if (m_paused && !m_completingResume)
        return result;
    if (m_policy.heartRateRequired)
        result.insert(QStringLiteral("heart_rate"));
    if (m_policy.gpsRequired)
        result.insert(QStringLiteral("gps"));
    if (m_policy.barometerRequired)
        result.insert(QStringLiteral("barometer"));
    return result;
}

bool WorkoutController::requiredLeasesVerified() const
{
    if (!m_leases)
        return false;
    const QSet<QString> required = requiredStartSensors();
    for (const QString &sensor : required) {
        const QString leaseId = m_leaseIds.value(sensor);
        if (leaseId.isEmpty() ||
            !m_leases->leaseStateVerified(leaseId)) {
            return false;
        }
    }
    return true;
}

bool WorkoutController::advanceStartTransition()
{
    if (m_startPhase == StartPhase::Idle)
        return m_active;

    // Renewing a lease emits leasesChanged, which calls back into this
    // function. Without the guard the renewal below recursed until the stack
    // overflowed whenever a start waited more than 30 s for a heart rate.
    if (m_advancingStart)
        return true;
    const QScopedValueRollback<bool> advancing(m_advancingStart, true);

    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    if (m_startVerificationDeadlineMs > 0 &&
        nowMs >= m_startVerificationDeadlineMs) {
        failStartVerification(QStringLiteral("verification_timeout"));
        return false;
    }

    if (m_startPhase == StartPhase::ProfileRequirementsPending) {
        const PowerProfile profile = m_profiles
            ? m_profiles->profile(m_profileId) : PowerProfile();
        const QSet<QString> requirements =
            profileSubsystemRequirements(profile);
        if (!m_profileRequirementsVerified ||
            (m_subsystems &&
             !m_subsystems->isRequirementsApplied(
                 QStringLiteral("profile"), requirements))) {
            return true;
        }
        // A required subsystem that can never come up (no GNSS provider)
        // no longer blocks the profile transaction, so the start must refuse
        // it here instead of running a GPS workout without GPS.
        if (m_subsystems) {
            for (const QString &subsystem : requirements) {
                const QString reason = m_subsystems->state(subsystem).reason;
                if (SubsystemController::isPermanentStartFailure(reason)) {
                    recordFault(subsystem, reason);
                    failStartVerification(
                        QStringLiteral("subsystem_unavailable"));
                    return false;
                }
            }
        }
        if (!commitProfileTransaction()) {
            failStartVerification(QStringLiteral("profile_commit_failed"));
            return false;
        }
        if (m_paused)
            applySensorConfig(pausedSensorConfig(), true);
        m_startPhase = StartPhase::LeaseVerificationPending;
        const bool leasesAcquired = m_paused
            ? acquireLease(
                QStringLiteral("step_count"), m_policy.stepIntervalMs, true)
            : acquireActiveLeases();
        if (!leasesAcquired) {
            failStartVerification(QStringLiteral("required_lease_failed"));
            return false;
        }
        m_lastStartLeaseRenewalMs = nowMs;
        persistState();
    }

    if (m_startPhase != StartPhase::LeaseVerificationPending)
        return true;

    if (m_lastStartLeaseRenewalMs == 0 ||
        nowMs - m_lastStartLeaseRenewalMs >= 30000) {
        for (auto it = m_leaseIds.constBegin();
             it != m_leaseIds.constEnd(); ++it) {
            if (!m_leases->renewLease(
                    it.value(), m_policy.leaseTtlMs, kWorkoutCaller)) {
                recordFault(
                    it.key(), QStringLiteral("lease_expired"));
                failStartVerification(
                    QStringLiteral("required_lease_expired"));
                return false;
            }
        }
        m_lastStartLeaseRenewalMs = nowMs;
    }

    if (!requiredLeasesVerified())
        return true;
    return completeVerifiedStart();
}

bool WorkoutController::completeVerifiedStart()
{
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    if (!m_paused && m_policy.gpsRequired)
        collectGpsMetric(m_sensors->lastGpsReading(), nowMs);
    if (!m_paused && m_policy.barometerRequired)
        collectBarometerMetric(
            m_sensors->lastBarometerReading(), nowMs);

    m_active = true;
    if (m_completingResume) {
        m_paused = false;
        m_pauseTimestampMs = 0;
        m_resumeTimestampMs = nowMs;
    }
    const QString status =
        m_paused ? QStringLiteral("paused") : QStringLiteral("active");
    if (!persistTransition(status, true, m_paused)) {
        failStartVerification(QStringLiteral("active_checkpoint_failed"));
        return false;
    }
    m_startPhase = StartPhase::Idle;
    m_completingResume = false;
    m_startVerificationDeadlineMs = 0;
    m_startVerificationTimer.stop();
    if (!m_heartbeatTimer.isActive())
        m_heartbeatTimer.start();
    syncWakeLock();
    emit workoutActiveChanged(true, m_workoutType);
    publishState(true);
    return true;
}

// Suspend would drop the once-a-second heart rate a High workout records, and
// stretch a start or stop from seconds to minutes.
void WorkoutController::syncWakeLock()
{
    const QString status =
        m_state.value(QStringLiteral("status")).toString();
    // A stop that can't finish must not keep the watch awake for good.
    const bool changing = m_startPhase != StartPhase::Idle ||
        (status == QLatin1String("stopping") && !stopOverdue());
    const bool wanted = changing ||
        (m_active && !m_paused && status == QLatin1String("active") &&
         m_policy.heartRateRequired && m_policy.heartRateMovingMs <= 1000);
    if (!wanted) {
        releaseWakeLock();
        return;
    }
    if (m_wakeLockDirectory.isEmpty())
        return;
    QString error;
    if (KernelWakeLock::acquire(m_wakeLockDirectory, kWakeLockName,
                                WAKE_LOCK_TIMEOUT_MS, &error))
        m_wakeLockHeld = true;
    else
        qWarning() << "Workout wake lock not taken:" << error;
}

void WorkoutController::releaseWakeLock()
{
    if (!m_wakeLockHeld)
        return;
    m_wakeLockHeld = false;
    QString error;
    if (!KernelWakeLock::release(m_wakeLockDirectory, kWakeLockName, &error))
        qWarning() << "Workout wake lock not released:" << error;
}

void WorkoutController::failStartVerification(const QString &reason)
{
    m_startVerificationTimer.stop();
    m_startPhase = StartPhase::Idle;
    m_startVerificationDeadlineMs = 0;
    if (m_completingResume) {
        m_completingResume = false;
        applySensorConfig(pausedSensorConfig(), true);
        releaseHighPowerLeases();
        m_paused = true;
        m_resumeTimestampMs = 0;
        recordFault(QStringLiteral("resume"), reason);
        persistTransition(QStringLiteral("paused"), true, true);
        syncWakeLock();
        publishState(true);
        return;
    }
    rollbackStart(reason);
}

bool WorkoutController::acquireLease(
    const QString &sensorName, int intervalMs, bool required)
{
    if (intervalMs <= 0)
        return !required;
    const QString leaseId = m_leases->acquireLease(
        kWorkoutCaller, QStringLiteral("workout:") + m_sessionId +
            QLatin1Char(':') + sensorName,
        sensorName, intervalMs, m_policy.leaseTtlMs);
    if (leaseId.isEmpty()) {
        recordFault(sensorName, QStringLiteral("lease_unavailable"));
        return !required;
    }
    m_leaseIds[sensorName] = leaseId;
    const bool pendingAllowed = m_subsystems &&
        (m_subsystems->usesAsyncTransactions() ||
         m_subsystems->isTransitioning());
    if (required && !m_leases->leaseStateVerified(leaseId)) {
        if (pendingAllowed) {
            recordFault(
                sensorName, QStringLiteral("verification_pending"));
            return true;
        }
        bool pendingApply = false;
        for (const QJsonValue &value : m_leases->diagnostics().value(
                 QStringLiteral("pending_sensor_states")).toArray()) {
            if (value.toString() == sensorName) {
                pendingApply = true;
                break;
            }
        }
        m_leases->releaseLease(leaseId, kWorkoutCaller);
        m_leaseIds.remove(sensorName);
        recordFault(
            sensorName, pendingApply
                ? QStringLiteral("sensor_apply_pending")
                : QStringLiteral("lease_unavailable"));
        return false;
    }
    m_faults.remove(sensorName);
    return true;
}

bool WorkoutController::acquireActiveLeases()
{
    if (!m_leaseIds.contains(QStringLiteral("step_count")) &&
        !acquireLease(
            QStringLiteral("step_count"), m_policy.stepIntervalMs, true))
        return false;
    if (m_policy.heartRateRequired &&
        !m_leaseIds.contains(QStringLiteral("heart_rate")) &&
        !acquireLease(
            QStringLiteral("heart_rate"),
            m_moving ? m_policy.heartRateMovingMs
                     : m_policy.heartRateStationaryMs,
            true)) {
        return false;
    }
    if (m_policy.barometerRequired &&
        !m_leaseIds.contains(QStringLiteral("barometer")) &&
        !acquireLease(
            QStringLiteral("barometer"), m_policy.barometerMs, true)) {
        return false;
    }
    if (m_policy.gpsRequired &&
        !m_leaseIds.contains(QStringLiteral("gps")) &&
        !acquireLease(
            QStringLiteral("gps"),
            m_moving ? m_policy.gpsMovingMs
                     : m_policy.gpsStationaryMs,
            true)) {
        return false;
    }
    return true;
}

bool WorkoutController::rollbackStart(const QString &reason)
{
    m_startVerificationTimer.stop();
    m_startPhase = StartPhase::Idle;
    m_profileRequirementsVerified = false;
    m_completingResume = false;
    m_startVerificationDeadlineMs = 0;
    m_lastStartLeaseRenewalMs = 0;
    applySensorConfig(pausedSensorConfig(), true);
    releaseAllLeases();
    recordFault(QStringLiteral("start"), reason);
    if (!restoreProfileTransaction() && m_profiles) {
        const QString previous = m_profiles->hasProfile(m_previousProfileId)
            ? m_previousProfileId
            : QStringLiteral("week");
        if (m_profiles->hasProfile(previous)) {
            m_profiles->setActiveProfile(previous);
            m_profiles->saveProfiles();
        }
    }
    if (m_health) {
        m_health->setWorkoutActive(false);
        m_health->onProfileChanged(m_profiles->activeProfile().sensors);
    }
    m_active = false;
    m_paused = false;
    m_heartbeatTimer.stop();
    m_pauseGraceTimer.stop();
    persistTransition(QStringLiteral("failed"), false, false);
    syncWakeLock();
    publishState(true);
    return false;
}

void WorkoutController::applySensorConfig(
    const SensorConfig &config, bool workoutActive)
{
    if (m_health) {
        // A workout that doesn't record heart rate itself keeps the everyday
        // measurements running.
        m_health->setWorkoutActive(
            workoutActive && m_policy.heartRateRequired);
        m_health->onProfileChanged(config);
    }
    if (m_leases)
        m_leases->applyProfileConfig(config);
}

bool WorkoutController::pauseWorkout()
{
    if (!m_active || m_paused)
        return false;
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    m_elapsedBeforeResumeMs = elapsedMs(nowMs);
    m_pauseTimestampMs = nowMs;
    m_paused = true;
    m_resumeTimestampMs = 0;
    if (!persistTransition(QStringLiteral("paused"), true, true)) {
        m_paused = false;
        m_pauseTimestampMs = 0;
        m_resumeTimestampMs = nowMs;
        return false;
    }
    syncWakeLock();
    m_track.interrupt();
    m_lastHeartRateMs = 0;
    m_lastStrapHeartRateMs = 0;
    m_metrics[QStringLiteral("current_pace")] = 0.0;
    m_metrics[QStringLiteral("speed_mps")] = 0.0;
    applySensorConfig(pausedSensorConfig(), true);
    if (m_pauseGraceMs <= 0)
        onPauseGraceElapsed();
    else
        m_pauseGraceTimer.start(m_pauseGraceMs);
    publishState(true);
    return true;
}

void WorkoutController::onPauseGraceElapsed()
{
    if (!m_active || !m_paused)
        return;
    const bool released = releaseHighPowerLeases();
    if (released) {
        m_state[QStringLiteral("high_power_released_at_ms")] =
            static_cast<double>(QDateTime::currentMSecsSinceEpoch());
    } else {
        recordFault(
            QStringLiteral("leases"), QStringLiteral("pause_release_pending"));
    }
    persistState();
    publishState(true);
}

bool WorkoutController::resumeWorkout()
{
    if (!m_active || !m_paused)
        return false;
    m_pauseGraceTimer.stop();
    if (!persistTransition(QStringLiteral("resuming"), true, true))
        return false;
    const PowerProfile profile = m_profiles->profile(m_profileId);
    if (!profile.isValid()) {
        recordFault(QStringLiteral("profile"), QStringLiteral("missing"));
        persistState();
        return false;
    }
    applySensorConfig(profile.sensors, true);
    m_completingResume = true;
    if (!acquireActiveLeases()) {
        m_completingResume = false;
        applySensorConfig(pausedSensorConfig(), true);
        releaseHighPowerLeases();
        recordFault(QStringLiteral("resume"), QStringLiteral("lease_failed"));
        persistTransition(QStringLiteral("paused"), true, true);
        publishState(true);
        return false;
    }
    m_startVerificationDeadlineMs =
        QDateTime::currentMSecsSinceEpoch() +
        m_startVerificationTimeoutMs;
    m_lastStartLeaseRenewalMs =
        QDateTime::currentMSecsSinceEpoch();
    if (!requiredLeasesVerified()) {
        m_startPhase = StartPhase::LeaseVerificationPending;
        syncWakeLock();
        persistState();
        m_startVerificationTimer.start();
        if (!m_heartbeatTimer.isActive())
            m_heartbeatTimer.start();
        publishState(true);
        return true;
    }
    return completeVerifiedStart();
}

bool WorkoutController::releaseHighPowerLeases()
{
    bool success = true;
    for (const QString &sensor : {
            QStringLiteral("heart_rate"),
            QStringLiteral("gps"),
            QStringLiteral("barometer")}) {
        const QString leaseId = m_leaseIds.take(sensor);
        if (!leaseId.isEmpty())
            success &= m_leases->releaseLease(leaseId, kWorkoutCaller);
    }
    return success;
}

bool WorkoutController::releaseAllLeases()
{
    bool success = releaseHighPowerLeases();
    const QString stepLease = m_leaseIds.take(QStringLiteral("step_count"));
    if (!stepLease.isEmpty())
        success &= m_leases->releaseLease(stepLease, kWorkoutCaller);
    return success;
}

bool WorkoutController::stopWorkout()
{
    if (m_recoveryPending) {
        // Sensors aren't back yet after a restart: save the end now and let
        // recover() finish it.
        if (m_state.value(QStringLiteral("status")).toString() !=
            QLatin1String("stopping")) {
            const QJsonObject unsaved = m_state;
            const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
            const bool paused =
                m_state.value(QStringLiteral("paused")).toBool();
            m_state[QStringLiteral("elapsed_ms")] = static_cast<double>(
                m_elapsedBeforeResumeMs + (paused ? 0
                    : qMax<qint64>(0, nowMs - m_lastHeartbeatMs)));
            m_state[QStringLiteral("end_timestamp_ms")] =
                static_cast<double>(nowMs);
            m_state[QStringLiteral("pending_final_status")] =
                QStringLiteral("completed");
            // An end that is not saved would be forgotten by recover().
            if (!persistTransition(
                    QStringLiteral("stopping"), false, paused))
                m_state = unsaved;
            publishState(true);
        }
        return false;
    }
    if (!m_active) {
        if (m_startPhase == StartPhase::Idle)
            return false;
        if (m_state.value(QStringLiteral("status")).toString() ==
            QLatin1String("starting")) {
            rollbackStart(QStringLiteral("cancelled"));
            return true;
        }
        m_active = true;
    } else if (m_state.value(QStringLiteral("status")).toString() ==
               QLatin1String("stopping")) {
        // Asking again must not move the end of the workout.
        return retryStopTransition();
    }
    m_startVerificationTimer.stop();
    m_startPhase = StartPhase::Idle;
    m_completingResume = false;
    m_pauseGraceTimer.stop();
    // The workout ends now, however long the sensors take to switch off.
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    m_elapsedBeforeResumeMs = elapsedMs(nowMs);
    m_resumeTimestampMs = 0;
    m_state[QStringLiteral("end_timestamp_ms")] =
        static_cast<double>(nowMs);
    m_state[QStringLiteral("pending_final_status")] =
        QStringLiteral("completed");
    if (!persistTransition(QStringLiteral("stopping"), true, m_paused))
        return false;
    if (!m_heartbeatTimer.isActive())
        m_heartbeatTimer.start();
    syncWakeLock();
    applySensorConfig(pausedSensorConfig(), true);
    return retryStopTransition();
}

bool WorkoutController::retryStopTransition()
{
    if (m_state.value(QStringLiteral("status")).toString() !=
        QLatin1String("stopping")) {
        return false;
    }

    releaseAllLeases();
    const QJsonArray pending = m_leases
        ? m_leases->diagnostics()
            .value(QStringLiteral("pending_sensor_states")).toArray()
        : QJsonArray();
    const bool overdue = stopOverdue();
    // Without a sensor backend nothing is left running to wait for.
    if (!pending.isEmpty() && !overdue && m_sensors && m_sensors->isReady()) {
        recordFault(QStringLiteral("leases"), QStringLiteral("release_pending"));
        persistState();
        publishState(true);
        return false;
    }
    // These two faults only describe a pending retry, not a failed stop.
    m_faults.remove(QStringLiteral("leases"));
    if (!restoreProfileTransaction(overdue)) {
        recordFault(QStringLiteral("profile"), QStringLiteral("restore_failed"));
        persistTransition(QStringLiteral("stopping"), m_active, m_paused);
        publishState(true);
        return false;
    }
    m_faults.remove(QStringLiteral("profile"));
    if (m_health) {
        m_health->setWorkoutActive(false);
        m_health->onProfileChanged(m_profiles->activeProfile().sensors);
    }
    if (!flushSamples()) {
        recordFault(QStringLiteral("persistence"), QStringLiteral("flush_failed"));
        persistState();
        publishState(true);
        return false;
    }
    const QString finalStatus = m_state.value(
        QStringLiteral("pending_final_status")).toString(
            QStringLiteral("completed"));
    const bool completed =
        finalizeStopped(finalStatus, QString());
    if (!completed) {
        persistTransition(QStringLiteral("stopping"), m_active, m_paused);
        m_heartbeatTimer.start();
        publishState(true);
        return false;
    }
    m_active = false;
    m_paused = false;
    m_heartbeatTimer.stop();
    syncWakeLock();
    emit workoutActiveChanged(false, m_workoutType);
    publishState(true);
    return true;
}

bool WorkoutController::stopOverdue() const
{
    return QDateTime::currentMSecsSinceEpoch() - m_state.value(
        QStringLiteral("end_timestamp_ms")).toVariant().toLongLong() >=
        STOP_LIMIT_MS;
}

bool WorkoutController::restoreProfileTransaction(bool force)
{
    if (!m_profiles)
        return false;
    QString profileId = m_previousProfileId;
    const QList<PowerProfile> profiles = m_profiles->profiles();
    if (!m_profiles->hasProfile(profileId)) {
        if (profiles.isEmpty())
            return false;
        profileId = m_profiles->hasProfile(QStringLiteral("week"))
            ? QStringLiteral("week") : profiles.first().id;
    }
    const PowerProfile profile = m_profiles->profile(profileId);
    if (!profile.isValid())
        return false;
    const QSet<QString> requirements =
        profileSubsystemRequirements(profile);
    const bool accepted = !m_subsystems ||
        (m_subsystems->usesAsyncTransactions() ||
         m_subsystems->isTransitioning()
            ? m_subsystems->requestRequirements(
                QStringLiteral("profile"),
                requirements,
                QStringLiteral("workout end"))
            : m_subsystems->setRequirements(
                QStringLiteral("profile"),
                requirements,
                QStringLiteral("workout end")));
    if (!force && m_subsystems &&
        (!accepted ||
         !m_subsystems->isRequirementsApplied(
             QStringLiteral("profile"), requirements))) {
        return false;
    }
    if (!m_profiles->setActiveProfile(profile.id))
        return false;
    if (!m_profiles->saveProfiles()) {
        recordFault(QStringLiteral("profile"), QStringLiteral("save_failed"));
        return false;
    }
    applySensorConfig(profile.sensors, false);
    return true;
}

void WorkoutController::onHeartbeat()
{
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    m_lastHeartbeatMs = nowMs;
    if (m_startPhase != StartPhase::Idle) {
        syncWakeLock();
        advanceStartTransition();
        if (nowMs - m_lastPersistedMs >= HEARTBEAT_INTERVAL_MS)
            persistState();
        if (nowMs - m_lastPublishedMs >= PUBLISH_INTERVAL_MS)
            publishState(false);
        return;
    }
    if (m_state.value(QStringLiteral("status")).toString() ==
        QLatin1String("stopping")) {
        syncWakeLock();
        retryStopTransition();
        if (nowMs - m_lastPersistedMs >= PERSIST_INTERVAL_MS)
            persistState();
        if (nowMs - m_lastPublishedMs >= PUBLISH_INTERVAL_MS)
            publishState(false);
        return;
    }
    if (!m_active)
        return;
    syncWakeLock();
    renewAndAdjustLeases();
    collectMetrics(nowMs);
    if (nowMs - m_lastPersistedMs >= PERSIST_INTERVAL_MS) {
        if (flushSamples())
            persistState();
        else
            recordFault(
                QStringLiteral("persistence"),
                QStringLiteral("flush_failed"));
    }
    if (nowMs - m_lastPublishedMs >= PUBLISH_INTERVAL_MS)
        publishState(false);
}

void WorkoutController::onStartVerificationTick()
{
    if (m_startPhase == StartPhase::Idle) {
        m_startVerificationTimer.stop();
        return;
    }
    m_lastHeartbeatMs = QDateTime::currentMSecsSinceEpoch();
    advanceStartTransition();
}

void WorkoutController::onRequirementsApplied(const QString &owner)
{
    if (m_startPhase == StartPhase::Idle) {
        // Queued because the restore itself can report its requirements.
        if (owner == QLatin1String("profile") &&
            m_state.value(QStringLiteral("status")).toString() ==
                QLatin1String("stopping")) {
            QTimer::singleShot(
                0, this, &WorkoutController::retryStopTransition);
        }
        return;
    }
    if (owner == QLatin1String("profile") &&
        m_startPhase == StartPhase::ProfileRequirementsPending) {
        m_profileRequirementsVerified = true;
    }
    advanceStartTransition();
}

void WorkoutController::onSubsystemTransitionFailed(
    const QString &subsystem, const QString &reason)
{
    // A start that depends on a subsystem that can never come up should fail
    // now instead of holding the profile transition until the deadline.
    if (m_startPhase != StartPhase::ProfileRequirementsPending ||
        !SubsystemController::isPermanentStartFailure(reason)) {
        return;
    }
    recordFault(subsystem, reason);
    failStartVerification(QStringLiteral("subsystem_unavailable"));
}

void WorkoutController::onLeaseStateChanged()
{
    if (m_startPhase == StartPhase::LeaseVerificationPending)
        advanceStartTransition();
}

void WorkoutController::onBackendChanged(const QString &)
{
    if (m_startPhase == StartPhase::LeaseVerificationPending)
        advanceStartTransition();
}

bool WorkoutController::renewAndAdjustLeases()
{
    if (!m_leases)
        return false;
    bool success = true;
    if (!m_leaseIds.contains(QStringLiteral("step_count"))) {
        success &= acquireLease(
            QStringLiteral("step_count"), m_policy.stepIntervalMs, true);
    }
    if (!m_paused && m_policy.heartRateRequired &&
        !m_leaseIds.contains(QStringLiteral("heart_rate"))) {
        success &= acquireLease(
            QStringLiteral("heart_rate"),
            m_moving ? m_policy.heartRateMovingMs
                     : m_policy.heartRateStationaryMs,
            true);
    }
    if (!m_paused && m_policy.gpsRequired &&
        !m_leaseIds.contains(QStringLiteral("gps"))) {
        success &= acquireLease(
            QStringLiteral("gps"),
            m_moving ? m_policy.gpsMovingMs
                     : m_policy.gpsStationaryMs,
            true);
    }
    if (!m_paused && m_policy.barometerRequired &&
        !m_leaseIds.contains(QStringLiteral("barometer"))) {
        success &= acquireLease(
            QStringLiteral("barometer"), m_policy.barometerMs, true);
    }

    const auto leaseIds = m_leaseIds;
    for (auto it = leaseIds.constBegin();
         it != leaseIds.constEnd(); ++it) {
        if (!m_leases->renewLease(
                it.value(), m_policy.leaseTtlMs, kWorkoutCaller)) {
            recordFault(it.key(), QStringLiteral("lease_expired"));
            m_leaseIds.remove(it.key());
            success = false;
        }
    }
    if (!m_paused && m_active &&
        m_leaseIds.contains(QStringLiteral("heart_rate"))) {
        const int interval = m_moving
            ? m_policy.heartRateMovingMs : m_policy.heartRateStationaryMs;
        const bool applied = m_leases->updateLeaseInterval(
            m_leaseIds.value(QStringLiteral("heart_rate")),
            interval, kWorkoutCaller);
        if (!applied)
            recordFault(
                QStringLiteral("heart_rate"), QStringLiteral("interval_apply_failed"));
        success &= applied;
    }
    if (!m_paused && m_active &&
        m_leaseIds.contains(QStringLiteral("gps"))) {
        const int interval = m_moving
            ? m_policy.gpsMovingMs : m_policy.gpsStationaryMs;
        const bool applied = m_leases->updateLeaseInterval(
            m_leaseIds.value(QStringLiteral("gps")),
            interval, kWorkoutCaller);
        if (applied) {
            m_faults.remove(QStringLiteral("gps"));
        } else {
            recordFault(
                QStringLiteral("gps"), QStringLiteral("interval_apply_failed"));
        }
        success &= applied;
    }
    return success;
}

void WorkoutController::updateMotionState(bool moving, qint64 nowMs)
{
    if (moving) {
        m_lastMovementMs = nowMs;
        m_moving = true;
    } else if (nowMs - m_lastMovementMs >= 120000) {
        m_moving = false;
    }
}

void WorkoutController::collectMetrics(qint64 nowMs)
{
    if (!m_sensors)
        return;

    collectStepMetric(m_sensors->lastStepCountReading(), nowMs);
    if (!m_paused) {
        collectHeartRateMetric(m_sensors->lastHeartRateReading(), nowMs);
        if (m_policy.gpsRequired)
            collectGpsMetric(m_sensors->lastGpsReading(), nowMs);
        if (m_policy.barometerRequired)
            collectBarometerMetric(
                m_sensors->lastBarometerReading(), nowMs);
    }
}

void WorkoutController::collectStepMetric(
    const SensorController::SensorReading &reading, qint64 nowMs)
{
    if (!reading.valid) {
        if (!reading.fault.isEmpty())
            recordFault(QStringLiteral("step_count"), reading.fault);
        return;
    }
    const qint64 counter = static_cast<qint64>(reading.value);
    bool moving = false;
    if (m_lastStepCounter >= 0 && counter > m_lastStepCounter) {
        const qint64 delta = counter - m_lastStepCounter;
        if (!m_paused) {
            m_metrics[QStringLiteral("steps")] =
                m_metrics.value(QStringLiteral("steps")).toDouble() + delta;
            moving = true;
            HealthStore::Sample sample;
            sample.ts = reading.sourceTimestampMs > 0
                ? reading.sourceTimestampMs : nowMs;
            sample.metric = QStringLiteral("workout_steps");
            sample.value = delta;
            sample.quality = reading.quality;
            sample.source = reading.source;
            sample.sourceTs = sample.ts;
            sample.workoutSessionId = m_sessionId;
            sample.metadata[QStringLiteral("absolute_counter")] =
                static_cast<double>(counter);
            sample.metadata[QStringLiteral("timestamp_origin")] =
                reading.timestampOrigin;
            appendSample(sample);
        }
    }
    m_lastStepCounter = counter;
    m_lastStepSourceTs = reading.sourceTimestampMs > 0
        ? reading.sourceTimestampMs : nowMs;
    m_lastStepSequence = static_cast<qint64>(reading.sequence);
    updateMotionState(moving, nowMs);
}

void WorkoutController::collectHeartRateMetric(
    const SensorController::SensorReading &reading, qint64 nowMs)
{
    if (!reading.valid || reading.quality > 0) {
        if (m_policy.heartRateRequired && !reading.fault.isEmpty())
            recordFault(QStringLiteral("heart_rate"), reading.fault);
        return;
    }
    const bool sameSession =
        reading.backendGeneration == m_lastHeartRateBackendGeneration &&
        reading.sessionMarker == m_lastHeartRateSessionMarker;
    if (!reading.fresh || (sameSession && reading.sequence > 0 &&
        reading.sequence <= m_lastHeartRateSequence)) {
        return;
    }
    m_lastHeartRateBackendGeneration = reading.backendGeneration;
    m_lastHeartRateSessionMarker = reading.sessionMarker;
    m_lastHeartRateSequence = reading.sequence;
    if (strapInUse(nowMs))
        return;

    HealthStore::Sample sample = recordHeartRate(
        reading.value,
        reading.sourceTimestampMs > 0 ? reading.sourceTimestampMs : nowMs,
        reading.source);
    sample.quality = reading.quality;
    sample.metadata[QStringLiteral("timestamp_origin")] =
        reading.timestampOrigin;
    sample.metadata[QStringLiteral("sequence")] =
        static_cast<qint64>(reading.sequence);
    sample.metadata[QStringLiteral("backend_generation")] =
        static_cast<qint64>(reading.backendGeneration);
    sample.metadata[QStringLiteral("session_marker")] =
        static_cast<qint64>(reading.sessionMarker);
    appendSample(sample);
}

HealthStore::Sample WorkoutController::recordHeartRate(
    double bpm, qint64 timestampMs, const QString &source)
{
    addToHeartRateStats(bpm, timestampMs);
    m_metrics[QStringLiteral("heart_rate")] = bpm;
    HealthStore::Sample sample;
    sample.ts = timestampMs;
    sample.metric = QStringLiteral("hr");
    sample.value = bpm;
    sample.source = source;
    sample.sourceTs = timestampMs;
    sample.workoutSessionId = m_sessionId;
    sample.metadata[QStringLiteral("workout_type")] = m_workoutType;
    return sample;
}

WorkoutController::HeartRateUse
WorkoutController::continuousHeartRate() const
{
    const QString status = m_state.value(QStringLiteral("status")).toString();
    // Bluetooth takes ten seconds to switch, and the workout's own sensors
    // would have to wait for it: not before they run, nor before they stop.
    if (!m_active || !m_policy.heartRateRequired ||
        m_policy.heartRateMovingMs > 1000 ||
        status == QLatin1String("starting")) {
        return HeartRateUse::None;
    }
    return m_paused || status == QLatin1String("stopping")
        ? HeartRateUse::Paused : HeartRateUse::Running;
}

void WorkoutController::addStrapHeartRate(int bpm, qint64 timestampMs)
{
    if (continuousHeartRate() != HeartRateUse::Running)
        return;
    m_lastStrapHeartRateMs = timestampMs;
    appendSample(recordHeartRate(bpm, timestampMs, QStringLiteral("strap")));
}

bool WorkoutController::strapInUse(qint64 nowMs) const
{
    return m_lastStrapHeartRateMs > 0 &&
        qAbs(nowMs - m_lastStrapHeartRateMs) < STRAP_HEART_RATE_VALID_MS;
}

// Weights by time, so the average stays right when the sampling interval
// changes. The totals live in the metrics, which are saved and restored with
// the workout.
void WorkoutController::addToHeartRateStats(double bpm, qint64 timestampMs)
{
    if (bpm < 30 || bpm > 240) {
        m_lastHeartRateMs = 0;
        return;
    }
    const double seconds = m_lastHeartRateMs > 0
        ? qBound<qint64>(0, timestampMs - m_lastHeartRateMs,
                         MAX_HEART_RATE_COVER_MS) / 1000.0
        : 0;
    const double previous =
        m_metrics.value(QStringLiteral("heart_rate")).toDouble();
    m_lastHeartRateMs = timestampMs;
    const double before =
        m_metrics.value(QStringLiteral("hr_seconds")).toDouble();
    const double average =
        m_metrics.value(QStringLiteral("avg_hr")).toDouble();
    const double total = before + seconds;
    m_metrics[QStringLiteral("avg_hr")] = total > 0
        ? (average * before + (previous + bpm) / 2 * seconds) / total
        : bpm;
    m_metrics[QStringLiteral("hr_seconds")] = total;
    m_metrics[QStringLiteral("max_hr")] =
        qMax(bpm, m_metrics.value(QStringLiteral("max_hr")).toDouble());
}

bool WorkoutController::acceptFreshReading(
    const QString &sensorName,
    const SensorController::SensorReading &reading,
    SourceCursor *cursor)
{
    if (!cursor)
        return false;

    const quint64 maxJsonInteger =
        static_cast<quint64>(std::numeric_limits<qint64>::max());
    if (reading.sequence == 0 ||
        reading.sequence > maxJsonInteger ||
        reading.backendGeneration > maxJsonInteger ||
        reading.sessionMarker > maxJsonInteger) {
        recordFault(
            sensorName, QStringLiteral("source_sequence_unavailable"));
        return false;
    }
    if (!reading.fresh)
        return false;

    const bool sameSession =
        cursor->accepted &&
        reading.backendGeneration == cursor->backendGeneration &&
        reading.sessionMarker == cursor->sessionMarker;
    if (sameSession && reading.sequence <= cursor->sequence &&
        !(cursor->restored &&
          reading.sourceTimestampMs > 0 &&
          reading.sourceTimestampMs != cursor->sourceTimestampMs)) {
        return false;
    }
    if (!cursor->restored && sameSession &&
        reading.sourceTimestampMs > 0 &&
        cursor->sourceTimestampMs > 0 &&
        reading.sourceTimestampMs < cursor->sourceTimestampMs) {
        recordFault(
            sensorName, QStringLiteral("source_timestamp_regressed"));
        return false;
    }

    cursor->accepted = true;
    cursor->restored = false;
    cursor->backendGeneration = reading.backendGeneration;
    cursor->sessionMarker = reading.sessionMarker;
    cursor->sequence = reading.sequence;
    cursor->sourceTimestampMs = reading.sourceTimestampMs;
    m_faults.remove(sensorName);
    return true;
}

void WorkoutController::collectGpsMetric(
    const SensorController::SensorReading &reading, qint64 nowMs)
{
    if (!reading.valid) {
        m_gpsVerified = false;
        recordFault(
            QStringLiteral("gps"),
            reading.fault.isEmpty()
                ? QStringLiteral("gps_readback_unavailable")
                : reading.fault);
        return;
    }
    if (reading.sourceTimestampMs <= 0) {
        m_gpsVerified = false;
        recordFault(
            QStringLiteral("gps"), QStringLiteral("source_timestamp_unavailable"));
        return;
    }

    const bool accepted =
        acceptFreshReading(QStringLiteral("gps"), reading, &m_gpsCursor);
    if (!accepted && m_faults.contains(QStringLiteral("gps"))) {
        m_gpsVerified = false;
        return;
    }
    m_gpsVerified = true;
    m_gpsSource = reading.source.isEmpty()
        ? QStringLiteral("gnss_hal") : reading.source;
    m_faults.remove(QStringLiteral("gps"));
    if (!accepted)
        return;

    const qint64 observedAtMs =
        reading.observedAtMs > 0 ? reading.observedAtMs : nowMs;
    m_metrics[QStringLiteral("latitude")] = reading.latitude;
    m_metrics[QStringLiteral("longitude")] = reading.longitude;
    m_metrics[QStringLiteral("altitude_m")] = reading.altitude;
    m_metrics[QStringLiteral("accuracy_m")] = reading.accuracy;
    const double moved = m_track.addFix(
        reading.sourceTimestampMs, reading.latitude, reading.longitude,
        reading.accuracy);
    addToMetric(QStringLiteral("distance_m"), moved);
    addToMetric(QStringLiteral("elevation_gain_m"),
                m_track.addGpsAltitude(reading.altitude));
    m_track.recordHeight(observedAtMs);
    m_metrics[QStringLiteral("current_pace")] = m_track.paceSecondsPerKm();
    m_metrics[QStringLiteral("speed_mps")] = m_track.speedMps();
    // Cycling moves without steps.
    if (moved > 0)
        updateMotionState(true, nowMs);

    HealthStore::Sample sample;
    sample.ts = observedAtMs;
    sample.metric = QStringLiteral("gps");
    sample.value = reading.accuracy;
    sample.quality = reading.quality;
    sample.source = m_gpsSource;
    sample.sourceTs = reading.sourceTimestampMs;
    sample.workoutSessionId = m_sessionId;
    sample.metadata[QStringLiteral("latitude")] = reading.latitude;
    sample.metadata[QStringLiteral("longitude")] = reading.longitude;
    sample.metadata[QStringLiteral("altitude_m")] = reading.altitude;
    sample.metadata[QStringLiteral("accuracy_m")] = reading.accuracy;
    sample.metadata[QStringLiteral("workout_type")] = m_workoutType;
    sample.metadata[QStringLiteral("workout_session_id")] = m_sessionId;
    sample.metadata[QStringLiteral("timestamp_origin")] =
        reading.timestampOrigin;
    sample.metadata[QStringLiteral("observed_at_ms")] = observedAtMs;
    sample.metadata[QStringLiteral("sequence")] =
        static_cast<qint64>(reading.sequence);
    sample.metadata[QStringLiteral("backend_generation")] =
        static_cast<qint64>(reading.backendGeneration);
    sample.metadata[QStringLiteral("session_marker")] =
        static_cast<qint64>(reading.sessionMarker);
    appendSample(sample);
}

void WorkoutController::collectBarometerMetric(
    const SensorController::SensorReading &reading, qint64 nowMs)
{
    if (!reading.valid) {
        m_barometerVerified = false;
        recordFault(
            QStringLiteral("barometer"),
            reading.fault.isEmpty()
                ? QStringLiteral("barometer_readback_unavailable")
                : reading.fault);
        return;
    }
    if (reading.sourceTimestampMs <= 0 || reading.observedAtMs <= 0) {
        m_barometerVerified = false;
        recordFault(
            QStringLiteral("barometer"),
            QStringLiteral("source_timestamp_unavailable"));
        return;
    }

    const bool accepted = acceptFreshReading(
        QStringLiteral("barometer"), reading, &m_barometerCursor);
    if (!accepted &&
        m_faults.contains(QStringLiteral("barometer"))) {
        m_barometerVerified = false;
        return;
    }
    m_barometerVerified = true;
    m_barometerSource = reading.source.isEmpty()
        ? QStringLiteral("sensorfw") : reading.source;
    m_faults.remove(QStringLiteral("barometer"));
    if (!accepted)
        return;

    m_metrics[QStringLiteral("pressure_pa")] = reading.value;
    addToMetric(QStringLiteral("elevation_gain_m"),
                m_track.addPressure(reading.value));
    m_track.recordHeight(reading.observedAtMs);

    HealthStore::Sample sample;
    sample.ts = reading.observedAtMs;
    sample.metric = QStringLiteral("barometer");
    sample.value = reading.value;
    sample.quality = reading.quality;
    sample.source = m_barometerSource;
    sample.sourceTs = reading.sourceTimestampMs;
    sample.workoutSessionId = m_sessionId;
    sample.metadata[QStringLiteral("pressure_pa")] = reading.value;
    sample.metadata[QStringLiteral("workout_type")] = m_workoutType;
    sample.metadata[QStringLiteral("workout_session_id")] = m_sessionId;
    sample.metadata[QStringLiteral("timestamp_origin")] =
        reading.timestampOrigin;
    sample.metadata[QStringLiteral("observed_at_ms")] =
        reading.observedAtMs;
    sample.metadata[QStringLiteral("sequence")] =
        static_cast<qint64>(reading.sequence);
    sample.metadata[QStringLiteral("backend_generation")] =
        static_cast<qint64>(reading.backendGeneration);
    sample.metadata[QStringLiteral("session_marker")] =
        static_cast<qint64>(reading.sessionMarker);
    appendSample(sample);
    Q_UNUSED(nowMs);
}

void WorkoutController::addToMetric(const QString &name, double amount)
{
    if (amount > 0)
        m_metrics[name] = m_metrics.value(name).toDouble() + amount;
}

void WorkoutController::appendSample(const HealthStore::Sample &sample)
{
    if (m_pendingSamples.size() >= MAX_PENDING_SAMPLES) {
        recordFault(
            QStringLiteral("persistence"),
            QStringLiteral("sample_buffer_bounded"));
        return;
    }
    m_pendingSamples.append(sample);
}

bool WorkoutController::flushSamples()
{
    if (!m_store || m_pendingSamples.isEmpty())
        return true;
    const bool wasOpen = m_store->isOpen();
    if (!wasOpen && !m_store->open())
        return false;
    const bool success = m_store->writeSamples(m_pendingSamples);
    if (!wasOpen)
        m_store->close();
    if (success)
        m_pendingSamples.clear();
    return success;
}

void WorkoutController::onLeaseExpired(
    const QString &leaseId, const QString &sensorName)
{
    auto it = m_leaseIds.constFind(sensorName);
    if (it == m_leaseIds.constEnd() || it.value() != leaseId)
        return;
    m_leaseIds.remove(sensorName);
    recordFault(sensorName, QStringLiteral("lease_expired"));
}

qint64 WorkoutController::elapsedMs(qint64 nowMs) const
{
    if (!m_active && m_startPhase == StartPhase::Idle)
        return m_state.value(QStringLiteral("elapsed_ms")).toVariant().toLongLong();
    if (m_paused)
        return m_elapsedBeforeResumeMs;
    if (m_resumeTimestampMs <= 0)
        return m_elapsedBeforeResumeMs;
    return m_elapsedBeforeResumeMs + qMax<qint64>(
        0, nowMs - m_resumeTimestampMs);
}

void WorkoutController::recordFault(
    const QString &component, const QString &reason)
{
    m_faults[component] = reason;
}

bool WorkoutController::persistTransition(
    const QString &status, bool active, bool paused)
{
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    m_state[QStringLiteral("active")] = active;
    m_state[QStringLiteral("paused")] = paused;
    m_state[QStringLiteral("status")] = status;
    m_state[QStringLiteral("recoverable")] =
        active || status == QLatin1String("starting") ||
        status == QLatin1String("resuming") ||
        status == QLatin1String("stopping");
    m_state[QStringLiteral("elapsed_ms")] =
        static_cast<double>(elapsedMs(nowMs));
    m_state[QStringLiteral("last_heartbeat")] =
        static_cast<double>(m_lastHeartbeatMs > 0
            ? m_lastHeartbeatMs : nowMs);
    return persistState();
}

bool WorkoutController::persistState()
{
    if (!m_store || m_sessionId.isEmpty())
        return false;
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    m_state[QStringLiteral("session_id")] = m_sessionId;
    m_state[QStringLiteral("workout_type")] = m_workoutType;
    m_state[QStringLiteral("profile_id")] = m_profileId;
    m_state[QStringLiteral("previous_profile_id")] = m_previousProfileId;
    m_state[QStringLiteral("start_timestamp_ms")] =
        static_cast<double>(m_startTimestampMs);
    m_state[QStringLiteral("pause_timestamp_ms")] =
        static_cast<double>(m_pauseTimestampMs);
    m_state[QStringLiteral("elapsed_ms")] =
        static_cast<double>(elapsedMs(nowMs));
    m_state[QStringLiteral("elapsed_seconds")] =
        static_cast<double>(elapsedMs(nowMs) / 1000);
    m_state[QStringLiteral("last_heartbeat")] =
        static_cast<double>(m_lastHeartbeatMs > 0
            ? m_lastHeartbeatMs : nowMs);
    m_state[QStringLiteral("updated_at_ms")] =
        static_cast<double>(nowMs);
    m_state[QStringLiteral("sampling_policy")] = m_policy.toJson();
    m_state[QStringLiteral("start_phase")] = startPhaseName();
    m_state[QStringLiteral("start_verification_deadline_ms")] =
        static_cast<double>(m_startVerificationDeadlineMs);
    m_state[QStringLiteral("metrics")] = m_metrics;
    m_state[QStringLiteral("faults")] = m_faults;
    m_state[QStringLiteral("step_counter_baseline")] =
        static_cast<double>(m_lastStepCounter);
    m_state[QStringLiteral("step_source_ts_ms")] =
        static_cast<double>(m_lastStepSourceTs);
    QJsonObject sourceSequences;
    auto cursorJson = [](const SourceCursor &cursor) {
        QJsonObject result;
        result[QStringLiteral("accepted")] = cursor.accepted;
        result[QStringLiteral("backend_generation")] =
            static_cast<qint64>(cursor.backendGeneration);
        result[QStringLiteral("session_marker")] =
            static_cast<qint64>(cursor.sessionMarker);
        result[QStringLiteral("sequence")] =
            static_cast<qint64>(cursor.sequence);
        result[QStringLiteral("source_timestamp_ms")] =
            cursor.sourceTimestampMs;
        return result;
    };
    sourceSequences[QStringLiteral("gps")] = cursorJson(m_gpsCursor);
    sourceSequences[QStringLiteral("barometer")] =
        cursorJson(m_barometerCursor);
    m_state[QStringLiteral("source_sequences")] = sourceSequences;
    QJsonObject sensorTruth;
    sensorTruth[QStringLiteral("gps_verified")] =
        m_active && !m_paused && m_gpsVerified &&
        m_leaseIds.contains(QStringLiteral("gps"));
    sensorTruth[QStringLiteral("gps_source")] = m_gpsSource;
    sensorTruth[QStringLiteral("barometer_verified")] =
        m_active && !m_paused && m_barometerVerified &&
        m_leaseIds.contains(QStringLiteral("barometer"));
    sensorTruth[QStringLiteral("barometer_source")] =
        m_barometerSource;
    m_state[QStringLiteral("sensor_truth")] = sensorTruth;
    m_state[QStringLiteral("source")] = QStringLiteral("powerd");
    m_state[QStringLiteral("sensor_backend")] = m_sensors
        ? m_sensors->backendName() : QStringLiteral("none");
    m_state[QStringLiteral("persistence_authoritative")] = true;
    m_state[QStringLiteral("lease_ids")] = [&]() {
        QJsonObject result;
        for (auto it = m_leaseIds.constBegin();
             it != m_leaseIds.constEnd(); ++it)
            result[it.key()] = it.value();
        return result;
    }();

    const bool wasOpen = m_store->isOpen();
    if (!wasOpen && !m_store->open()) {
        m_state[QStringLiteral("persistence_authoritative")] = false;
        return false;
    }
    const bool saved = m_store->saveWorkoutState(m_state);
    if (!wasOpen)
        m_store->close();
    if (saved) {
        m_state[QStringLiteral("persistence_authoritative")] = true;
        m_lastPersistedMs = nowMs;
    } else {
        m_state[QStringLiteral("persistence_authoritative")] = false;
    }
    return saved;
}

bool WorkoutController::finalizeStopped(
    const QString &status, const QString &reason)
{
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    if (!m_state.contains(QStringLiteral("end_timestamp_ms"))) {
        m_state[QStringLiteral("end_timestamp_ms")] =
            static_cast<double>(nowMs);
    }
    m_state[QStringLiteral("recoverable")] = false;
    if (!reason.isEmpty())
        recordFault(QStringLiteral("finalization"), reason);
    persistTransition(status, false, false);
    return persistState();
}

bool WorkoutController::finalizeStale(
    const QJsonObject &state, qint64 nowMs)
{
    m_state = state;
    m_sessionId = state.value(QStringLiteral("session_id")).toString();
    m_workoutType = state.value(QStringLiteral("workout_type")).toString();
    m_profileId = state.value(QStringLiteral("profile_id")).toString();
    m_previousProfileId =
        state.value(QStringLiteral("previous_profile_id")).toString();
    m_startTimestampMs =
        state.value(QStringLiteral("start_timestamp_ms")).toVariant().toLongLong();
    m_elapsedBeforeResumeMs =
        state.value(QStringLiteral("elapsed_ms")).toVariant().toLongLong();
    m_faults = state.value(QStringLiteral("faults")).toObject();
    m_metrics = state.value(QStringLiteral("metrics")).toObject();
    if (m_metrics.isEmpty())
        m_metrics = idleMetrics();
    m_active = false;
    m_paused = false;
    // It ended when the watch went down, not when it came back.
    const double heartbeat =
        state.value(QStringLiteral("last_heartbeat")).toDouble();
    m_state[QStringLiteral("end_timestamp_ms")] =
        heartbeat > 0 ? heartbeat : static_cast<double>(nowMs);
    recordFault(QStringLiteral("recovery"), QStringLiteral("stale_session"));
    m_state[QStringLiteral("pending_final_status")] =
        QStringLiteral("stale_finalized");
    if (!restoreProfileTransaction()) {
        recordFault(QStringLiteral("profile"), QStringLiteral("restore_pending"));
        persistTransition(QStringLiteral("stopping"), false, false);
        m_heartbeatTimer.start();
        publishState(true);
        return false;
    }
    if (m_health)
        m_health->setWorkoutActive(false);
    persistTransition(QStringLiteral("stale_finalized"), false, false);
    emit workoutActiveChanged(false, m_workoutType);
    publishState(true);
    return true;
}

bool WorkoutController::restoreRecoveryState(
    const QJsonObject &state, qint64 nowMs)
{
    m_state = state;
    m_sessionId = state.value(QStringLiteral("session_id")).toString();
    m_workoutType = state.value(QStringLiteral("workout_type")).toString();
    m_profileId = state.value(QStringLiteral("profile_id")).toString();
    m_previousProfileId =
        state.value(QStringLiteral("previous_profile_id")).toString();
    m_startTimestampMs =
        state.value(QStringLiteral("start_timestamp_ms")).toVariant().toLongLong();
    m_pauseTimestampMs =
        state.value(QStringLiteral("pause_timestamp_ms")).toVariant().toLongLong();
    m_elapsedBeforeResumeMs =
        state.value(QStringLiteral("elapsed_ms")).toVariant().toLongLong();
    m_resumeTimestampMs =
        state.value(QStringLiteral("paused")).toBool()
        ? 0 : state.value(QStringLiteral("last_heartbeat"))
                 .toVariant().toLongLong();
    m_lastHeartbeatMs = nowMs;
    m_lastStepCounter = state.value(
        QStringLiteral("step_counter_baseline")).toVariant().toLongLong();
    if (!state.contains(QStringLiteral("step_counter_baseline")))
        m_lastStepCounter = -1;
    m_lastStepSourceTs = state.value(
        QStringLiteral("step_source_ts_ms")).toVariant().toLongLong();
    m_lastHeartRateBackendGeneration = 0;
    m_lastHeartRateSessionMarker = 0;
    m_lastHeartRateSequence = 0;
    m_lastHeartRateMs = 0;
    m_lastStrapHeartRateMs = 0;
    m_gpsCursor = SourceCursor();
    m_barometerCursor = SourceCursor();
    const QJsonObject sourceSequences =
        state.value(QStringLiteral("source_sequences")).toObject();
    auto restoreCursor = [](const QJsonObject &value) {
        SourceCursor cursor;
        cursor.accepted =
            value.value(QStringLiteral("accepted")).toBool(false);
        const qint64 generation = value.value(
            QStringLiteral("backend_generation")).toVariant().toLongLong();
        const qint64 marker = value.value(
            QStringLiteral("session_marker")).toVariant().toLongLong();
        const qint64 sequence = value.value(
            QStringLiteral("sequence")).toVariant().toLongLong();
        if (generation >= 0 && marker >= 0 && sequence >= 0) {
            cursor.backendGeneration = static_cast<quint64>(generation);
            cursor.sessionMarker = static_cast<quint64>(marker);
            cursor.sequence = static_cast<quint64>(sequence);
        } else {
            cursor.accepted = false;
        }
        cursor.sourceTimestampMs = value.value(
            QStringLiteral("source_timestamp_ms")).toVariant().toLongLong();
        return cursor;
    };
    m_gpsCursor = restoreCursor(
        sourceSequences.value(QStringLiteral("gps")).toObject());
    m_barometerCursor = restoreCursor(
        sourceSequences.value(QStringLiteral("barometer")).toObject());
    m_gpsCursor.restored = m_gpsCursor.accepted;
    m_barometerCursor.restored = m_barometerCursor.accepted;
    m_gpsVerified = false;
    m_barometerVerified = false;
    m_gpsSource.clear();
    m_barometerSource.clear();
    m_faults = state.value(QStringLiteral("faults")).toObject();
    m_metrics = state.value(QStringLiteral("metrics")).toObject();
    if (m_metrics.isEmpty())
        m_metrics = idleMetrics();
    m_policy = samplingPolicy(
        m_workoutType, m_profiles->profile(m_profileId));
    const QJsonObject persistedPolicy =
        state.value(QStringLiteral("sampling_policy")).toObject();
    if (!persistedPolicy.isEmpty()) {
        m_policy.heartRateRequired = persistedPolicy.value(
            QStringLiteral("heart_rate_required")).toBool(
                m_policy.heartRateRequired);
        m_policy.heartRateMovingMs = persistedPolicy.value(
            QStringLiteral("heart_rate_moving_ms")).toInt(
                m_policy.heartRateMovingMs);
        m_policy.heartRateStationaryMs = persistedPolicy.value(
            QStringLiteral("heart_rate_stationary_ms")).toInt(
                m_policy.heartRateStationaryMs);
        m_policy.gpsRequired = persistedPolicy.value(
            QStringLiteral("gps_required")).toBool(m_policy.gpsRequired);
        m_policy.gpsMovingMs = persistedPolicy.value(
            QStringLiteral("gps_moving_ms")).toInt(m_policy.gpsMovingMs);
        m_policy.gpsStationaryMs = persistedPolicy.value(
            QStringLiteral("gps_stationary_ms")).toInt(
                m_policy.gpsStationaryMs);
        m_policy.barometerRequired = persistedPolicy.value(
            QStringLiteral("barometer_required")).toBool(
                m_policy.barometerRequired);
        m_policy.barometerMs = persistedPolicy.value(
            QStringLiteral("barometer_ms")).toInt(m_policy.barometerMs);
        m_policy.stepIntervalMs = persistedPolicy.value(
            QStringLiteral("step_interval_ms")).toInt(
                m_policy.stepIntervalMs);
        m_policy.leaseTtlMs = persistedPolicy.value(
            QStringLiteral("lease_ttl_ms")).toInt(m_policy.leaseTtlMs);
    }
    m_leaseIds.clear();
    m_pendingSamples.clear();
    m_active = false;
    m_paused = state.value(QStringLiteral("paused")).toBool();
    m_track.start(WorkoutTrack::maxSpeedFor(m_workoutType));
    if (!m_paused && m_gpsCursor.accepted)
        m_track.resumeFrom(
            m_gpsCursor.sourceTimestampMs,
            m_metrics.value(QStringLiteral("latitude")).toDouble(),
            m_metrics.value(QStringLiteral("longitude")).toDouble());
    m_startPhase = StartPhase::Idle;
    m_profileRequirementsVerified = false;
    m_startVerificationDeadlineMs =
        state.value(QStringLiteral(
            "start_verification_deadline_ms")).toVariant().toLongLong();
    if (m_startVerificationDeadlineMs <= nowMs ||
        m_startVerificationDeadlineMs == 0) {
        m_startVerificationDeadlineMs =
            nowMs + m_startVerificationTimeoutMs;
    }

    const PowerProfile profile = m_profiles->profile(m_profileId);
    if (!profile.isValid()) {
        m_active = false;
        recordFault(QStringLiteral("profile"), QStringLiteral("missing"));
        persistTransition(QStringLiteral("recovery_failed"), false, false);
        return false;
    }
    if (state.value(QStringLiteral("status")).toString() !=
        QLatin1String("starting")) {
        persistTransition(QStringLiteral("resuming"), false, m_paused);
    }
    if (!beginProfileTransaction(
            profile, QStringLiteral("workout recovery ") + m_sessionId)) {
        m_active = false;
        recordFault(QStringLiteral("profile"), QStringLiteral("transaction_failed"));
        persistTransition(QStringLiteral("recovery_failed"), false, false);
        return false;
    }
    if (m_startPhase != StartPhase::Idle) {
        syncWakeLock();
        persistState();
        m_startVerificationTimer.start();
        m_heartbeatTimer.start();
    }
    publishState(true);
    return true;
}

QJsonObject WorkoutController::unfinishedState() const
{
    if (!m_store || !m_profiles)
        return QJsonObject();
    const bool wasOpen = m_store->isOpen();
    if (!wasOpen && !m_store->open())
        return QJsonObject();
    const QJsonObject state = m_store->latestUnfinishedWorkoutState();
    if (!wasOpen)
        m_store->close();
    return state;
}

void WorkoutController::expectRecovery()
{
    const QJsonObject state = unfinishedState();
    const qint64 heartbeat =
        state.value(QStringLiteral("last_heartbeat")).toVariant().toLongLong();
    if (state.isEmpty() || heartbeat <= 0 ||
        QDateTime::currentMSecsSinceEpoch() - heartbeat > m_recoveryMaxAgeMs)
        return;
    m_recoveryPending = true;
    m_state = state;
    if (state.value(QStringLiteral("status")).toString() !=
        QLatin1String("stopping"))
        m_state[QStringLiteral("status")] = QStringLiteral("resuming");
    m_sessionId = state.value(QStringLiteral("session_id")).toString();
    m_workoutType = state.value(QStringLiteral("workout_type")).toString();
    m_profileId = state.value(QStringLiteral("profile_id")).toString();
    m_previousProfileId =
        state.value(QStringLiteral("previous_profile_id")).toString();
    m_startTimestampMs =
        state.value(QStringLiteral("start_timestamp_ms")).toVariant().toLongLong();
    m_pauseTimestampMs =
        state.value(QStringLiteral("pause_timestamp_ms")).toVariant().toLongLong();
    m_elapsedBeforeResumeMs =
        state.value(QStringLiteral("elapsed_ms")).toVariant().toLongLong();
    m_lastHeartbeatMs = heartbeat;
    m_faults = state.value(QStringLiteral("faults")).toObject();
    const QJsonObject metrics =
        state.value(QStringLiteral("metrics")).toObject();
    if (!metrics.isEmpty())
        m_metrics = metrics;
}

bool WorkoutController::recover(qint64 nowMs)
{
    if (nowMs <= 0)
        nowMs = QDateTime::currentMSecsSinceEpoch();
    QJsonObject state = unfinishedState();
    // The database may be unreadable for a moment; expectRecovery() read it.
    if (state.isEmpty() && m_recoveryPending)
        state = m_state;
    m_recoveryPending = false;
    if (state.isEmpty())
        return false;

    const qint64 heartbeat =
        state.value(QStringLiteral("last_heartbeat")).toVariant().toLongLong();
    // A stop has its own end time, however long ago that was.
    const bool stopping =
        state.value(QStringLiteral("status")).toString() ==
        QLatin1String("stopping");
    if (!stopping &&
        (heartbeat <= 0 || nowMs - heartbeat > m_recoveryMaxAgeMs))
        return finalizeStale(state, nowMs);
    if (stopping) {
        m_state = state;
        m_sessionId = state.value(QStringLiteral("session_id")).toString();
        m_workoutType = state.value(QStringLiteral("workout_type")).toString();
        m_profileId = state.value(QStringLiteral("profile_id")).toString();
        m_previousProfileId =
            state.value(QStringLiteral("previous_profile_id")).toString();
        m_startTimestampMs = state.value(
            QStringLiteral("start_timestamp_ms")).toVariant().toLongLong();
        m_pauseTimestampMs = state.value(
            QStringLiteral("pause_timestamp_ms")).toVariant().toLongLong();
        m_elapsedBeforeResumeMs =
            state.value(QStringLiteral("elapsed_ms")).toVariant().toLongLong();
        m_resumeTimestampMs = 0;
        m_lastHeartbeatMs = nowMs;
        m_metrics = state.value(QStringLiteral("metrics")).toObject();
        if (m_metrics.isEmpty())
            m_metrics = idleMetrics();
        m_faults = state.value(QStringLiteral("faults")).toObject();
        if (!m_state.contains(QStringLiteral("pending_final_status"))) {
            m_state[QStringLiteral("pending_final_status")] =
                QStringLiteral("completed_after_restart");
        }
        m_active = true;
        m_paused = state.value(QStringLiteral("paused")).toBool();
        applySensorConfig(pausedSensorConfig(), true);
        m_heartbeatTimer.start();
        const bool completed = retryStopTransition();
        if (!completed)
            publishState(true);
        return completed;
    }
    return restoreRecoveryState(state, nowMs);
}

QJsonArray WorkoutController::heartRateHistory() const
{
    QJsonArray history;
    if (!m_store || m_sessionId.isEmpty())
        return history;
    const bool wasOpen = m_store->isOpen();
    if (!wasOpen && !m_store->open())
        return history;
    const QJsonArray samples =
        m_store->queryWorkoutSamples(m_sessionId, QStringLiteral("hr"), 60);
    if (!wasOpen)
        m_store->close();
    for (const QJsonValue &value : samples) {
        const QJsonObject sample = value.toObject();
        QJsonObject entry;
        entry[QStringLiteral("timestamp")] = sample.value(QStringLiteral("ts"));
        entry[QStringLiteral("bpm")] = sample.value(QStringLiteral("value"));
        entry[QStringLiteral("quality")] =
            sample.value(QStringLiteral("quality"));
        entry[QStringLiteral("source")] = sample.value(QStringLiteral("source"));
        entry[QStringLiteral("source_ts")] =
            sample.value(QStringLiteral("source_ts"));
        history.append(entry);
    }
    return history;
}

QJsonArray WorkoutController::stepHistory() const
{
    if (!m_store || m_sessionId.isEmpty())
        return QJsonArray();
    const bool wasOpen = m_store->isOpen();
    if (!wasOpen && !m_store->open())
        return QJsonArray();
    const QJsonArray result = m_store->queryWorkoutSamples(
        m_sessionId, QStringLiteral("workout_steps"), 120);
    if (!wasOpen)
        m_store->close();
    return result;
}

QJsonArray WorkoutController::gpsHistory() const
{
    if (!m_store || m_sessionId.isEmpty())
        return QJsonArray();
    const bool wasOpen = m_store->isOpen();
    if (!wasOpen && !m_store->open())
        return QJsonArray();
    const QJsonArray result = m_store->queryWorkoutSamples(
        m_sessionId, QStringLiteral("gps"), 120);
    if (!wasOpen)
        m_store->close();
    return result;
}

QJsonArray WorkoutController::barometerHistory() const
{
    if (!m_store || m_sessionId.isEmpty())
        return QJsonArray();
    const bool wasOpen = m_store->isOpen();
    if (!wasOpen && !m_store->open())
        return QJsonArray();
    const QJsonArray result = m_store->queryWorkoutSamples(
        m_sessionId, QStringLiteral("barometer"), 120);
    if (!wasOpen)
        m_store->close();
    return result;
}

QJsonArray WorkoutController::recentWorkouts() const
{
    if (!m_store)
        return QJsonArray();
    const bool wasOpen = m_store->isOpen();
    if (!wasOpen && !m_store->open())
        return QJsonArray();
    const QJsonArray result = m_store->recentWorkouts(10);
    if (!wasOpen)
        m_store->close();
    return result;
}

QJsonObject WorkoutController::appliedState() const
{
    QJsonObject applied;
    applied[QStringLiteral("profile_id")] = m_profileId;
    applied[QStringLiteral("backend")] = m_sensors
        ? m_sensors->backendName() : QStringLiteral("none");
    applied[QStringLiteral("backend_ready")] =
        m_sensors ? m_sensors->isReady() : false;
    QJsonArray leases;
    for (auto it = m_leaseIds.constBegin();
         it != m_leaseIds.constEnd(); ++it) {
        QJsonObject lease;
        lease[QStringLiteral("sensor")] = it.key();
        lease[QStringLiteral("lease_id")] = it.value();
        lease[QStringLiteral("effective_interval_ms")] =
            m_leases ? m_leases->effectiveInterval(it.key()) : 0;
        leases.append(lease);
    }
    applied[QStringLiteral("leases")] = leases;
    if (m_subsystems)
        applied[QStringLiteral("subsystems")] = m_subsystems->diagnostics();
    const bool gpsVerified =
        m_active && !m_paused && m_gpsVerified &&
        m_leaseIds.contains(QStringLiteral("gps"));
    const bool barometerVerified =
        m_active && !m_paused && m_barometerVerified &&
        m_leaseIds.contains(QStringLiteral("barometer"));
    QJsonObject provenance;
    provenance[QStringLiteral("heart_rate")] = QStringLiteral(
        "sensor_controller_quality_sample");
    provenance[QStringLiteral("steps")] = QStringLiteral(
        "hardware_step_counter");
    provenance[QStringLiteral("gps")] =
        gpsVerified && !m_gpsSource.isEmpty()
            ? m_gpsSource
            : QStringLiteral("gnss_readback_unavailable");
    provenance[QStringLiteral("gps_position_exposed")] = gpsVerified;
    provenance[QStringLiteral("gps_verified")] = gpsVerified;
    provenance[QStringLiteral("barometer")] =
        barometerVerified && !m_barometerSource.isEmpty()
            ? m_barometerSource
            : QStringLiteral("sensorfw_readback_unavailable");
    provenance[QStringLiteral("barometer_verified")] =
        barometerVerified;
    if (m_gpsCursor.accepted) {
        provenance[QStringLiteral("gps_source_sequence")] =
            static_cast<qint64>(m_gpsCursor.sequence);
        provenance[QStringLiteral("gps_session_marker")] =
            static_cast<qint64>(m_gpsCursor.sessionMarker);
    }
    if (m_barometerCursor.accepted) {
        provenance[QStringLiteral("barometer_source_sequence")] =
            static_cast<qint64>(m_barometerCursor.sequence);
        provenance[QStringLiteral("barometer_session_marker")] =
            static_cast<qint64>(m_barometerCursor.sessionMarker);
    }
    applied[QStringLiteral("provenance")] = provenance;
    return applied;
}

QJsonObject WorkoutController::stateForClient(bool withLists) const
{
    const bool closeStore =
        m_store && !m_store->isOpen() && m_store->open();
    QJsonObject state = m_state;
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    const qint64 elapsed = elapsedMs(nowMs);
    state[QStringLiteral("active")] = m_active;
    state[QStringLiteral("paused")] = m_active && m_paused;
    QString status =
        state.value(QStringLiteral("status")).toString(QStringLiteral("idle"));
    if (status != QLatin1String("starting") &&
        status != QLatin1String("resuming") &&
        status != QLatin1String("stopping")) {
        status = m_active
            ? (m_paused ? QStringLiteral("paused") : QStringLiteral("active"))
            : status;
    }
    state[QStringLiteral("status")] = status;
    state[QStringLiteral("session_id")] = m_sessionId;
    state[QStringLiteral("workout_type")] = m_workoutType;
    state[QStringLiteral("profile_id")] = m_profileId;
    state[QStringLiteral("elapsed_ms")] = static_cast<double>(elapsed);
    state[QStringLiteral("elapsed_seconds")] =
        static_cast<double>(elapsed / 1000);
    state[QStringLiteral("start_timestamp_ms")] =
        static_cast<double>(m_startTimestampMs);
    state[QStringLiteral("pause_timestamp_ms")] =
        static_cast<double>(m_pauseTimestampMs);
    state[QStringLiteral("last_heartbeat")] =
        static_cast<double>(m_lastHeartbeatMs);
    state[QStringLiteral("sampling_policy")] = m_policy.toJson();
    state[QStringLiteral("source")] = QStringLiteral("powerd");
    state[QStringLiteral("persistence_authoritative")] =
        m_sessionId.isEmpty()
        ? true
        : state.value(QStringLiteral("persistence_authoritative")).toBool(false);
    if (m_active)
        state[QStringLiteral("heart_rate_source")] =
            strapInUse(nowMs) ? QStringLiteral("strap")
                              : QStringLiteral("watch");
    else
        state.remove(QStringLiteral("heart_rate_source"));
    state[QStringLiteral("metrics")] = m_metrics;
    state[QStringLiteral("faults")] = m_faults;
    state[QStringLiteral("hr_history")] = heartRateHistory();
    QJsonArray heights;
    if (m_active) {
        for (const double height : m_track.heights())
            heights.append(qRound(height * 10) / 10.0);
    }
    state[QStringLiteral("elevation_history")] = heights;
    if (withLists) {
        QJsonObject samples;
        samples[QStringLiteral("heart_rate")] =
            state.value(QStringLiteral("hr_history"));
        samples[QStringLiteral("steps")] = stepHistory();
        samples[QStringLiteral("gps")] = gpsHistory();
        samples[QStringLiteral("barometer")] = barometerHistory();
        state[QStringLiteral("samples")] = samples;
        state[QStringLiteral("recent_workouts")] = recentWorkouts();
    }
    state[QStringLiteral("applied")] = appliedState();
    if (closeStore)
        m_store->close();
    return state;
}

QJsonObject WorkoutController::state() const
{
    return stateForClient();
}

QString WorkoutController::stateJson(bool withLists) const
{
    return QString::fromUtf8(
        QJsonDocument(stateForClient(withLists))
            .toJson(QJsonDocument::Compact));
}

void WorkoutController::publishState(bool force)
{
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    if (!force && nowMs - m_lastPublishedMs < PUBLISH_INTERVAL_MS)
        return;
    m_lastPublishedMs = nowMs;
    // The five-second update leaves out the lists, which cost several
    // database queries and most of the message.
    emit workoutStateChanged(stateJson(force));
}
