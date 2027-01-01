#include "healthmonitor.h"
#include "kernelwakelock.h"
#include "batterymonitor.h"
#include "statefile.h"
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QDate>
#include <QDateTime>
#include <QDebug>
#include <QSaveFile>
#include <QSocketNotifier>
#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <linux/capability.h>
#include <sys/epoll.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <unistd.h>

// ─── HealthSettings serialization ───────────────────────────────────────────

namespace {

constexpr int MAX_HEALTH_SETTINGS_BYTES = 16 * 1024;
struct MetricSetting {
    const char *name;
    HealthMetricConfig HealthSettings::*field;
};
constexpr MetricSetting metricSettings[] = {
    {"heart_rate", &HealthSettings::heartRate},
    {"steps", &HealthSettings::steps},
    {"hrv", &HealthSettings::hrv},
    {"spo2", &HealthSettings::spo2},
};

} // namespace

static QJsonObject metricConfigToJson(const HealthMetricConfig &c)
{
    QJsonObject obj;
    obj[QLatin1String("enabled")] = c.enabled;
    obj[QLatin1String("minimum_mode")] = sensorModeToString(c.minimumMode);
    obj[QLatin1String("sampling_mode")] = c.samplingMode;
    if (c.cadenceSeconds > 0)
        obj[QLatin1String("cadence_seconds")] = c.cadenceSeconds;
    obj[QLatin1String("skip_when_charging")] = c.skipWhenCharging;
    return obj;
}

// Allowed HR cadences in periodic "ten_minute_burst" mode (seconds).
// Historically hardcoded to 600; now user-configurable within this set.
static bool isAllowedHeartRateCadenceSeconds(int seconds)
{
    static const int kAllowed[] = {300, 600, 900, 1800, 3600};
    for (int v : kAllowed) {
        if (v == seconds)
            return true;
    }
    return false;
}

static HealthMetricConfig metricConfigFromJson(const QJsonObject &obj)
{
    HealthMetricConfig c;
    c.enabled = obj.value(QLatin1String("enabled")).toBool(false);
    QString modeStr = obj.value(QLatin1String("minimum_mode")).toString(QStringLiteral("low"));
    c.minimumMode = sensorModeFromString(modeStr);
    if (c.minimumMode == SensorMode::Off)
        c.minimumMode = SensorMode::Low;  // minimum_mode should never be Off
    c.samplingMode = obj.value(
        QLatin1String("sampling_mode")).toString(QStringLiteral("profile"));
    if (c.samplingMode == QLatin1String("10m_burst"))
        c.samplingMode = QStringLiteral("ten_minute_burst");
    c.cadenceSeconds = obj.value(
        QLatin1String("cadence_seconds")).toInt(0);
    if (c.samplingMode == QLatin1String("ten_minute_burst") &&
        !isAllowedHeartRateCadenceSeconds(c.cadenceSeconds)) {
        c.cadenceSeconds = 600;  // default when unset/invalid
    }
    c.skipWhenCharging = obj.value(
        QLatin1String("skip_when_charging")).toBool(false);
    return c;
}

static QJsonObject activityConfigToJson(const HealthActivityConfig &c)
{
    QJsonObject obj;
    obj[QStringLiteral("enabled")] = c.enabled;
    obj[QStringLiteral("diagnostics")] = c.diagnostics;
    obj[QStringLiteral("accelerometer_interval_ms")] =
        c.accelerometerIntervalMs;
    obj[QStringLiteral("burst_duration_ms")] = c.burstDurationMs;
    obj[QStringLiteral("active_hr_cadence_seconds")] =
        c.activeHeartRateCadenceSeconds;
    obj[QStringLiteral("recheck_seconds")] = c.recheckSeconds;
    obj[QStringLiteral("active_deviation_mg")] = c.activeDeviationMg;
    obj[QStringLiteral("quiet_deviation_mg")] = c.quietDeviationMg;
    obj[QStringLiteral("active_ratio")] = c.activeRatio;
    obj[QStringLiteral("quiet_ratio")] = c.quietRatio;
    obj[QStringLiteral("minimum_active_streak")] =
        c.minimumActiveStreak;
    obj[QStringLiteral("active_steps_per_minute")] =
        c.activeStepsPerMinute;
    obj[QStringLiteral("active_minutes_required")] =
        c.activeMinutesRequired;
    obj[QStringLiteral("fallback_window_steps")] =
        c.fallbackWindowSteps;
    obj[QStringLiteral("fallback_consecutive_window_steps")] =
        c.fallbackConsecutiveWindowSteps;
    obj[QStringLiteral("fresh_step_evidence_seconds")] =
        c.freshStepEvidenceSeconds;
    obj[QStringLiteral("probe_minimum_steps")] =
        c.probeMinimumSteps;
    obj[QStringLiteral("renewal_steps_per_minute")] =
        c.renewalStepsPerMinute;
    obj[QStringLiteral("renewal_window_minutes")] =
        c.renewalWindowMinutes;
    obj[QStringLiteral("renewal_minutes_required")] =
        c.renewalMinutesRequired;
    obj[QStringLiteral("low_steps_per_minute")] =
        c.lowStepsPerMinute;
    obj[QStringLiteral("low_bins_to_exit")] = c.lowBinsToExit;
    obj[QStringLiteral("active_hold_seconds")] =
        c.activeHoldSeconds;
    obj[QStringLiteral("cooldown_seconds")] = c.cooldownSeconds;
    obj[QStringLiteral("max_probes_per_hour")] =
        c.maxProbesPerHour;
    obj[QStringLiteral("low_battery_percent")] =
        c.lowBatteryPercent;
    obj[QStringLiteral("sleep_movement_enabled")] =
        c.sleepMovementEnabled;
    obj[QStringLiteral("movement_burst_duration_ms")] =
        c.movementBurstDurationMs;
    return obj;
}

static HealthActivityConfig activityConfigFromJson(
    const QJsonObject &obj)
{
    HealthActivityConfig c;
    c.enabled = obj.value(QStringLiteral("enabled")).toBool(c.enabled);
    c.diagnostics =
        obj.value(QStringLiteral("diagnostics")).toBool(c.diagnostics);
    c.accelerometerIntervalMs = obj.value(
        QStringLiteral("accelerometer_interval_ms"))
            .toInt(c.accelerometerIntervalMs);
    c.burstDurationMs = obj.value(
        QStringLiteral("burst_duration_ms")).toInt(c.burstDurationMs);
    c.activeHeartRateCadenceSeconds = obj.value(
        QStringLiteral("active_hr_cadence_seconds"))
            .toInt(c.activeHeartRateCadenceSeconds);
    c.recheckSeconds = obj.value(
        QStringLiteral("recheck_seconds")).toInt(c.recheckSeconds);
    c.activeDeviationMg = obj.value(
        QStringLiteral("active_deviation_mg")).toDouble(c.activeDeviationMg);
    c.quietDeviationMg = obj.value(
        QStringLiteral("quiet_deviation_mg")).toDouble(c.quietDeviationMg);
    c.activeRatio = obj.value(
        QStringLiteral("active_ratio")).toDouble(c.activeRatio);
    c.quietRatio = obj.value(
        QStringLiteral("quiet_ratio")).toDouble(c.quietRatio);
    c.minimumActiveStreak = obj.value(
        QStringLiteral("minimum_active_streak"))
            .toInt(c.minimumActiveStreak);
    c.activeStepsPerMinute = obj.value(
        QStringLiteral("active_steps_per_minute"))
            .toInt(c.activeStepsPerMinute);
    c.activeMinutesRequired = obj.value(
        QStringLiteral("active_minutes_required"))
            .toInt(c.activeMinutesRequired);
    c.fallbackWindowSteps = obj.value(
        QStringLiteral("fallback_window_steps"))
            .toInt(c.fallbackWindowSteps);
    c.fallbackConsecutiveWindowSteps = obj.value(
        QStringLiteral("fallback_consecutive_window_steps"))
            .toInt(c.fallbackConsecutiveWindowSteps);
    c.freshStepEvidenceSeconds = obj.value(
        QStringLiteral("fresh_step_evidence_seconds"))
            .toInt(c.freshStepEvidenceSeconds);
    c.probeMinimumSteps = obj.value(
        QStringLiteral("probe_minimum_steps"))
            .toInt(c.probeMinimumSteps);
    c.renewalStepsPerMinute = obj.value(
        QStringLiteral("renewal_steps_per_minute"))
            .toInt(c.renewalStepsPerMinute);
    c.renewalWindowMinutes = obj.value(
        QStringLiteral("renewal_window_minutes"))
            .toInt(c.renewalWindowMinutes);
    c.renewalMinutesRequired = obj.value(
        QStringLiteral("renewal_minutes_required"))
            .toInt(c.renewalMinutesRequired);
    c.lowStepsPerMinute = obj.value(
        QStringLiteral("low_steps_per_minute"))
            .toInt(c.lowStepsPerMinute);
    c.lowBinsToExit = obj.value(
        QStringLiteral("low_bins_to_exit")).toInt(c.lowBinsToExit);
    c.activeHoldSeconds = obj.value(
        QStringLiteral("active_hold_seconds")).toInt(c.activeHoldSeconds);
    c.cooldownSeconds = obj.value(
        QStringLiteral("cooldown_seconds")).toInt(c.cooldownSeconds);
    c.maxProbesPerHour = obj.value(
        QStringLiteral("max_probes_per_hour")).toInt(c.maxProbesPerHour);
    c.lowBatteryPercent = obj.value(
        QStringLiteral("low_battery_percent")).toInt(c.lowBatteryPercent);
    c.sleepMovementEnabled = obj.value(
        QStringLiteral("sleep_movement_enabled"))
            .toBool(c.sleepMovementEnabled);
    c.movementBurstDurationMs = obj.value(
        QStringLiteral("movement_burst_duration_ms"))
            .toInt(c.movementBurstDurationMs);
    return c;
}

QJsonObject HealthSettings::toJson() const
{
    QJsonObject obj;
    obj[QLatin1String("enabled")] = enabled;
    for (const auto &metric : metricSettings)
        obj[QLatin1String(metric.name)] = metricConfigToJson(this->*metric.field);
    obj[QStringLiteral("activity")] = activityConfigToJson(activity);
    obj[QLatin1String("retention_days")] = retentionDays;
    return obj;
}

HealthSettings::HealthSettings()
{
    enabled = true;
    heartRate.enabled = true;
    heartRate.samplingMode = QStringLiteral("ten_minute_burst");
    heartRate.cadenceSeconds = 600;
    steps.enabled = true;
}

HealthSettings HealthSettings::fromJson(const QJsonObject &obj)
{
    HealthSettings s;
    if (obj.contains(QLatin1String("enabled")))
        s.enabled = obj.value(QLatin1String("enabled")).toBool();
    for (const auto &metric : metricSettings) {
        const auto value = obj.value(QLatin1String(metric.name));
        if (value.isObject())
            s.*metric.field = metricConfigFromJson(value.toObject());
    }
    const auto activity = obj.value(QStringLiteral("activity"));
    if (activity.isObject())
        s.activity = activityConfigFromJson(activity.toObject());
    if (obj.contains(QLatin1String("retention_days")))
        s.retentionDays =
            obj.value(QLatin1String("retention_days")).toInt(30);
    return s;
}

bool HealthSettings::parseJson(const QByteArray &json, HealthSettings &settings,
                               QString &fault)
{
    auto reject = [&fault](const QString &reason) {
        fault = reason;
        return false;
    };
    if (json.size() > MAX_HEALTH_SETTINGS_BYTES)
        return reject(QStringLiteral("health settings exceed 16 KiB"));
    QJsonParseError error;
    const auto doc = QJsonDocument::fromJson(json, &error);
    if (error.error != QJsonParseError::NoError)
        return reject(error.errorString());
    if (!doc.isObject())
        return reject(QStringLiteral("health settings must be an object"));
    const auto obj = doc.object();
    if (!obj.value(QLatin1String("enabled")).isBool() ||
        !obj.value(QLatin1String("heart_rate")).isObject() ||
        !obj.value(QLatin1String("steps")).isObject()) {
        return reject(QStringLiteral("enabled, heart_rate and steps are required"));
    }
    const auto retention = obj.value(QLatin1String("retention_days"));
    const int retentionDays = retention.toInt(settings.retentionDays);
    if ((!retention.isUndefined() && retention.toInt(-1) < 1) ||
        retentionDays < 1 || retentionDays > 365) {
        return reject(QStringLiteral("retention_days must be an integer from 1 to 365"));
    }
    QStringList fields{
        QStringLiteral("enabled"), QStringLiteral("retention_days"),
        QStringLiteral("activity")
    };
    for (const auto &metric : metricSettings) {
        const QString name = QString::fromLatin1(metric.name);
        fields.append(name);
        const auto value = obj.value(name);
        if (value.isUndefined())
            continue;
        const auto spec = value.toObject();
        if (!spec.value(QLatin1String("enabled")).isBool())
            return reject(name + QStringLiteral(".enabled must be a boolean"));
        for (auto it = spec.constBegin(); it != spec.constEnd(); ++it) {
            if (it.key() != QLatin1String("enabled") &&
                it.key() != QLatin1String("minimum_mode") &&
                it.key() != QLatin1String("sampling_mode") &&
                it.key() != QLatin1String("cadence_seconds") &&
                it.key() != QLatin1String("skip_when_charging")) {
                return reject(name + QStringLiteral(" contains an unknown field"));
            }
        }
        const auto minimum = spec.value(QLatin1String("minimum_mode"));
        const QString mode = minimum.toString().trimmed().toLower();
        if (!minimum.isUndefined() && mode != QLatin1String("low") &&
            mode != QLatin1String("medium") && mode != QLatin1String("high")) {
            return reject(name + QStringLiteral(".minimum_mode is unsupported"));
        }
        const auto sampling = spec.value(QLatin1String("sampling_mode"));
        const QString samplingMode = sampling.toString();
        const bool burst = metric.field == &HealthSettings::heartRate &&
            (samplingMode == QLatin1String("ten_minute_burst") ||
             samplingMode == QLatin1String("10m_burst"));
        if (!sampling.isUndefined() && samplingMode != QLatin1String("profile") && !burst)
            return reject(name + QStringLiteral(".sampling_mode is unsupported"));
        const auto cadence = spec.value(QLatin1String("cadence_seconds"));
        if (!cadence.isUndefined() && cadence.toInt(-1) != 0 &&
            !(burst && isAllowedHeartRateCadenceSeconds(cadence.toInt(-1)))) {
            return reject(name + QStringLiteral(".cadence_seconds does not match the mode"));
        }
        const auto skipCharging = spec.value(QLatin1String("skip_when_charging"));
        if (!skipCharging.isUndefined() && !skipCharging.isBool()) {
            return reject(name + QStringLiteral(".skip_when_charging must be a boolean"));
        }
        const auto activity = obj.value(QStringLiteral("activity"));
        if (!activity.isUndefined()) {
            if (!activity.isObject())
                return reject(QStringLiteral("activity must be an object"));
            const QJsonObject spec = activity.toObject();
            for (auto it = spec.constBegin(); it != spec.constEnd(); ++it) {
                static const QStringList allowed{
                    QStringLiteral("enabled"),
                    QStringLiteral("diagnostics"),
                    QStringLiteral("accelerometer_interval_ms"),
                    QStringLiteral("burst_duration_ms"),
                    QStringLiteral("active_hr_cadence_seconds"),
                    QStringLiteral("recheck_seconds"),
                    QStringLiteral("active_deviation_mg"),
                    QStringLiteral("quiet_deviation_mg"),
                    QStringLiteral("active_ratio"),
                    QStringLiteral("quiet_ratio"),
                    QStringLiteral("minimum_active_streak"),
                    QStringLiteral("active_steps_per_minute"),
                    QStringLiteral("active_minutes_required"),
                    QStringLiteral("fallback_window_steps"),
                    QStringLiteral("fallback_consecutive_window_steps"),
                    QStringLiteral("fresh_step_evidence_seconds"),
                    QStringLiteral("probe_minimum_steps"),
                    QStringLiteral("renewal_steps_per_minute"),
                    QStringLiteral("renewal_window_minutes"),
                    QStringLiteral("renewal_minutes_required"),
                    QStringLiteral("low_steps_per_minute"),
                    QStringLiteral("low_bins_to_exit"),
                    QStringLiteral("active_hold_seconds"),
                    QStringLiteral("cooldown_seconds"),
                    QStringLiteral("max_probes_per_hour"),
                    QStringLiteral("low_battery_percent"),
                    QStringLiteral("sleep_movement_enabled"),
                    QStringLiteral("movement_burst_duration_ms")
                };
                if (!allowed.contains(it.key()))
                    return reject(
                        QStringLiteral("activity contains an unknown field"));
            }
            for (const QString &name :
                 QStringList{QStringLiteral("enabled"),
                             QStringLiteral("diagnostics"),
                             QStringLiteral("sleep_movement_enabled")}) {
                const auto value = spec.value(name);
                if (!value.isUndefined() && !value.isBool())
                    return reject(name + QStringLiteral(" must be a boolean"));
            }
            const int accelInterval = spec.value(
                QStringLiteral("accelerometer_interval_ms"))
                .toInt(settings.activity.accelerometerIntervalMs);
            const int burstDuration = spec.value(
                QStringLiteral("burst_duration_ms"))
                .toInt(settings.activity.burstDurationMs);
            const int activeCadence = spec.value(
                QStringLiteral("active_hr_cadence_seconds"))
                .toInt(settings.activity.activeHeartRateCadenceSeconds);
            const int recheck = spec.value(
                QStringLiteral("recheck_seconds"))
                .toInt(settings.activity.recheckSeconds);
            const double activeDeviation = spec.value(
                QStringLiteral("active_deviation_mg"))
                .toDouble(settings.activity.activeDeviationMg);
            const double quietDeviation = spec.value(
                QStringLiteral("quiet_deviation_mg"))
                .toDouble(settings.activity.quietDeviationMg);
            if (accelInterval < 40 || accelInterval > 80)
                return reject(QStringLiteral(
                    "activity.accelerometer_interval_ms must be 40..80"));
            if (burstDuration < 10000 || burstDuration > 15000)
                return reject(QStringLiteral(
                    "activity.burst_duration_ms must be 10000..15000"));
            const int movementBurstDuration = spec.value(
                QStringLiteral("movement_burst_duration_ms"))
                .toInt(settings.activity.movementBurstDurationMs);
            if (movementBurstDuration < 1000 ||
                movementBurstDuration > 10000) {
                return reject(QStringLiteral(
                    "activity.movement_burst_duration_ms must be "
                    "1000..10000"));
            }
            if (activeCadence != 60) {
                return reject(QStringLiteral(
                    "activity.active_hr_cadence_seconds must be 60"));
            }
            if (recheck < 600 || recheck > 3600)
                return reject(QStringLiteral(
                    "activity.recheck_seconds must be 600..3600"));
            if (!std::isfinite(activeDeviation) ||
                !std::isfinite(quietDeviation) ||
                quietDeviation <= 0.0 ||
                activeDeviation <= quietDeviation ||
                activeDeviation > 2000.0) {
                return reject(QStringLiteral(
                    "activity deviation thresholds are invalid"));
            }
            const int activeSteps = spec.value(
                QStringLiteral("active_steps_per_minute"))
                .toInt(settings.activity.activeStepsPerMinute);
            const int activeMinutes = spec.value(
                QStringLiteral("active_minutes_required"))
                .toInt(settings.activity.activeMinutesRequired);
            const int fallbackSteps = spec.value(
                QStringLiteral("fallback_window_steps"))
                .toInt(settings.activity.fallbackWindowSteps);
            const int fallbackConsecutiveSteps = spec.value(
                QStringLiteral("fallback_consecutive_window_steps"))
                .toInt(settings.activity.fallbackConsecutiveWindowSteps);
            const int freshEvidence = spec.value(
                QStringLiteral("fresh_step_evidence_seconds"))
                .toInt(settings.activity.freshStepEvidenceSeconds);
            const int probeSteps = spec.value(
                QStringLiteral("probe_minimum_steps"))
                .toInt(settings.activity.probeMinimumSteps);
            const int renewalSteps = spec.value(
                QStringLiteral("renewal_steps_per_minute"))
                .toInt(settings.activity.renewalStepsPerMinute);
            const int renewalWindow = spec.value(
                QStringLiteral("renewal_window_minutes"))
                .toInt(settings.activity.renewalWindowMinutes);
            const int renewalMinutes = spec.value(
                QStringLiteral("renewal_minutes_required"))
                .toInt(settings.activity.renewalMinutesRequired);
            const int lowSteps = spec.value(
                QStringLiteral("low_steps_per_minute"))
                .toInt(settings.activity.lowStepsPerMinute);
            const int lowBins = spec.value(
                QStringLiteral("low_bins_to_exit"))
                .toInt(settings.activity.lowBinsToExit);
            const int activeHold = spec.value(
                QStringLiteral("active_hold_seconds"))
                .toInt(settings.activity.activeHoldSeconds);
            const int cooldown = spec.value(
                QStringLiteral("cooldown_seconds"))
                .toInt(settings.activity.cooldownSeconds);
            const int maxProbes = spec.value(
                QStringLiteral("max_probes_per_hour"))
                .toInt(settings.activity.maxProbesPerHour);
            const int lowBattery = spec.value(
                QStringLiteral("low_battery_percent"))
                .toInt(settings.activity.lowBatteryPercent);
            const double activeRatio = spec.value(
                QStringLiteral("active_ratio"))
                .toDouble(settings.activity.activeRatio);
            const double quietRatio = spec.value(
                QStringLiteral("quiet_ratio"))
                .toDouble(settings.activity.quietRatio);
            const int minimumActiveStreak = spec.value(
                QStringLiteral("minimum_active_streak"))
                .toInt(settings.activity.minimumActiveStreak);
            if (activeSteps < 20 || activeSteps > 180 ||
                activeMinutes < 3 || activeMinutes > 10 ||
                fallbackSteps < activeSteps || fallbackSteps > 2000 ||
                fallbackConsecutiveSteps < 300 ||
                fallbackConsecutiveSteps >= fallbackSteps ||
                freshEvidence < 60 || freshEvidence > 180 ||
                probeSteps < 10 || probeSteps >= fallbackSteps ||
                renewalSteps < 20 || renewalSteps >= activeSteps ||
                renewalWindow < 2 || renewalWindow > 10 ||
                renewalMinutes < 1 || renewalMinutes > renewalWindow ||
                lowSteps < 0 || lowSteps >= renewalSteps ||
                lowBins < 1 || lowBins > 3 ||
                activeHold < 60 || activeHold > 300 ||
                cooldown < 300 || cooldown > 600 ||
                maxProbes < 1 || maxProbes > 4 ||
                lowBattery < 5 || lowBattery > 50) {
                return reject(QStringLiteral(
                    "activity step escalation bounds are invalid"));
            }
            if (!std::isfinite(activeRatio) ||
                activeRatio <= 0.0 || activeRatio > 1.0 ||
                !std::isfinite(quietRatio) ||
                quietRatio <= 0.0 || quietRatio > 1.0 ||
                minimumActiveStreak < 2 || minimumActiveStreak > 12) {
                return reject(QStringLiteral(
                    "activity classifier ratios are invalid"));
            }
        }
    }
    for (auto it = obj.constBegin(); it != obj.constEnd(); ++it) {
        if (!fields.contains(it.key()))
            return reject(QStringLiteral("unknown logging source or setting"));
    }
    settings = fromJson(obj);
    settings.retentionDays = retentionDays;
    fault.clear();
    return true;
}

bool HealthSettings::usesMinuteHeartRateBurst() const
{
    return enabled && heartRate.enabled && !hrv.enabled &&
        heartRate.samplingMode == QLatin1String("profile") &&
        heartRate.minimumMode == SensorMode::High;
}

// Helper: return the higher of two sensor modes
static SensorMode maxSensorMode(SensorMode a, SensorMode b)
{
    return static_cast<SensorMode>(qMax(static_cast<int>(a), static_cast<int>(b)));
}

SensorConfig HealthSettings::effectiveSensorConfig(
    const SensorConfig &profileConfig, bool workoutActive) const
{
    SensorConfig eff = profileConfig;

    if (!enabled) return eff;

    // HealthMonitor acquires its own PPG lease only during a burst.
    if (heartRate.enabled &&
        (heartRate.samplingMode == QLatin1String("ten_minute_burst") ||
         usesMinuteHeartRateBurst()) &&
        !workoutActive) {
        eff.heart_rate = SensorMode::Off;
    } else if (heartRate.enabled && eff.heart_rate < heartRate.minimumMode) {
        eff.heart_rate = heartRate.minimumMode;
    }

    // HRV: needs heart_rate at Medium minimum (5-min intervals for ultra-short HRV)
    if (hrv.enabled) {
        SensorMode minHr = maxSensorMode(SensorMode::Medium, heartRate.minimumMode);
        if (eff.heart_rate < minHr) {
            eff.heart_rate = minHr;
        }
        if (eff.hrv == HrvMode::Off) {
            eff.hrv = HrvMode::Always;
        }
    }

    // SpO2: hardware not present on beluga — always unavailable
    // spo2 setting is ignored regardless of user config

    return eff;
}

// ─── HealthMonitor implementation ───────────────────────────────────────────

// Batch fallback flushes; Week health samples are flushed on their wake.
// Screen-off commits ride the existing health wake. This is not a second
// suspend wake. A crash can lose at most about one hour of unflushed samples.
static constexpr int FLUSH_INTERVAL_MS = 60 * 60 * 1000;
// Bounds memory when SQLite persistently fails; new input is refused beyond it.
static constexpr int MAX_PENDING_SAMPLES = 1024;
static constexpr int TEN_MINUTE_HR_INTERVAL_MS = 10 * 60 * 1000;
static constexpr int STEP_RECOVERY_INTERVAL_MS = TEN_MINUTE_HR_INTERVAL_MS;
static constexpr int STEP_WAKE_READ_DELAY_MS = 1000;
static constexpr int MINUTE_HR_INTERVAL_MS = 60 * 1000;
static constexpr int MINUTE_HR_CAPTURE_MS = 30 * 1000;
static constexpr int MINUTE_HR_WAKE_TIMEOUT_MS = MINUTE_HR_CAPTURE_MS + 2 * 1000;
static constexpr int MINUTE_HR_LEASE_TTL_MS = MINUTE_HR_CAPTURE_MS + 5 * 1000;
static constexpr int HR_BURST_POLL_INTERVAL_MS = 1000;
static constexpr int HR_BURST_ATTEMPT_MS = 30 * 1000;
static constexpr int HR_BURST_RETRY_DELAY_MS = 15 * 1000;
static constexpr int HR_NO_CONTACT_CONFIRM_MS = 5 * 1000;
static constexpr int HR_LEASE_TTL_MS = 60 * 1000;
// Renewed on health wakes, which can be an hour apart.
static constexpr int STEP_LEASE_TTL_MS = 3 * 60 * 60 * 1000;
static constexpr int ACTIVITY_LEASE_TTL_MARGIN_MS = 5 * 1000;
static constexpr int TEN_MINUTE_HR_WAKE_TIMEOUT_MS =
    HR_BURST_ATTEMPT_MS * 2 + HR_BURST_RETRY_DELAY_MS + 15 * 1000;
// A still wearer is measured about every 30 minutes instead of every ten.
// The skip window ends two minutes early so alarm jitter cannot stretch the
// gap to 40 minutes.
static constexpr qint64 STILL_HR_MAX_GAP_MS = 30 * 60 * 1000;
static constexpr qint64 STILL_HR_ALARM_SLACK_MS = 2 * 60 * 1000;
static constexpr qint64 STILL_HR_STEP_THRESHOLD = 30;
// Alarm jitter must not make a tick miss its step read.
static constexpr qint64 STEP_RECOVERY_SLACK_MS = 30 * 1000;
// A watch that keeps reporting no skin contact is probed less and less often:
// gaps of 20, 40 and then 60 minutes after the second consecutive miss. Display
// wake, a few steps or a successful burst ends the back-off.
static constexpr int OFF_WRIST_BACKOFF_AFTER_MISSES = 2;
static constexpr qint64 OFF_WRIST_MAX_GAP_MS = 60 * 60 * 1000;
static constexpr qint64 OFF_WRIST_STEP_THRESHOLD = 30;

// A step counter that has reported nothing since boot has counted zero steps,
// which is the no-motion evidence both back-offs need. Any other fault means
// the counter cannot be trusted and keeps the normal ten-minute cadence.
static bool stepFaultAllowsHeartRateBackoff(const QString &fault)
{
    return fault.isEmpty() ||
        fault == QLatin1String("step_counter_not_reported");
}

static bool isQuietHeartRateMiss(const QString &reason)
{
    return reason == QLatin1String("no_contact") ||
        reason == QLatin1String("off_wrist") ||
        reason == QLatin1String("contact_unconfirmed") ||
        reason == QLatin1String("stale_or_duplicate") ||
        reason == QLatin1String("timeout");
}

static bool isConfirmedContactMiss(const QString &reason)
{
    return reason == QLatin1String("no_contact") ||
        reason == QLatin1String("off_wrist");
}

static bool isObservedContactMiss(
    const SensorController::SensorReading &reading, qint64 attemptStartedMs)
{
    return isConfirmedContactMiss(reading.fault) &&
        reading.source == QLatin1String("sensorfw") &&
        reading.timestampOrigin == QLatin1String("sensorfw_signal_observation") &&
        reading.observedAtMs > 0 &&
        reading.observedAtMs >= attemptStartedMs;
}

static QJsonObject heartRateObservationDetails(
    const SensorController::SensorReading &reading)
{
    return {
        {QStringLiteral("source"), reading.source},
        {QStringLiteral("timestamp_origin"), reading.timestampOrigin},
        {QStringLiteral("observed_at_ms"), reading.observedAtMs},
        {QStringLiteral("source_ts_ms"), reading.sourceTimestampMs},
        {QStringLiteral("backend_generation"),
         static_cast<qint64>(reading.backendGeneration)},
        {QStringLiteral("session_marker"),
         static_cast<qint64>(reading.sessionMarker)},
        {QStringLiteral("sequence"), static_cast<qint64>(reading.sequence)},
        {QStringLiteral("value"), reading.value},
        {QStringLiteral("quality"), reading.quality},
        {QStringLiteral("valid"), reading.valid},
        {QStringLiteral("fresh"), reading.fresh},
        {QStringLiteral("fault"), reading.fault}
    };
}

static qint64 bootTimeMs()
{
    timespec now{};
    if (::clock_gettime(CLOCK_BOOTTIME, &now) != 0)
        return -1;
    return static_cast<qint64>(now.tv_sec) * 1000 + now.tv_nsec / 1000000;
}

static QString bootIdentifier()
{
    QFile file(QStringLiteral(
        "/proc/sys/kernel/random/boot_id"));
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
        return QString();
    return QString::fromLatin1(file.readAll()).trimmed();
}

static QString systemError(const char *operation, int error)
{
    return QString::fromLatin1(operation) + QStringLiteral(": ") +
        QString::fromLocal8Bit(std::strerror(error));
}

HealthMonitor::HealthMonitor(HealthStore *store, SensorController *sensors,
                             const QString &configDir, QObject *parent)
    : HealthMonitor(store, sensors, nullptr, configDir, parent)
{
}

HealthMonitor::HealthMonitor(HealthStore *store, SensorController *sensors,
                             SensorLeaseManager *sensorLeases,
                             const QString &configDir, QObject *parent)
    : QObject(parent)
    , m_store(store)
    , m_sensors(sensors)
    , m_sensorLeases(sensorLeases)
    , m_batteryMonitor(nullptr)
    , m_configDir(configDir)
    , m_sampleTimer(new QTimer(this))
    , m_stepTimer(new QTimer(this))
    , m_stepWakeTimer(new QTimer(this))
    , m_flushTimer(new QTimer(this))
    , m_heartRatePollTimer(new QTimer(this))
    , m_heartRateRetryTimer(new QTimer(this))
    , m_activityBurstTimer(new QTimer(this))
    , m_movementBurstTimer(new QTimer(this))
    , m_screenOn(true)
    , m_workoutActive(false)
    , m_running(false)
    , m_lastStepCount(-1)
    , m_lastHardwareStepCount(-1)
    , m_lastStepTs(0)
    , m_stepSource(QStringLiteral("stepcountersensor"))
    , m_stepBootId()
    , m_currentStepBootId(bootIdentifier())
    , m_stepStateDirty(false)
    , m_lastStepRecoveryMs(0)
    , m_activityBurstActive(false)
    , m_adaptiveHeartRateActive(false)
    , m_pendingAdaptiveActivation(false)
    , m_nextActivityCheckMs(0)
    , m_activityBurstStartedMs(0)
    , m_activityWakeMsTotal(0)
    , m_activityBurstCount(0)
    , m_lastActivityBurstDurationMs(0)
    , m_adaptiveHrBurstCount(0)
    , m_adaptiveHrWakeStartedMs(0)
    , m_adaptiveHrWakeMsTotal(0)
    , m_lastActivityStepEvidenceMs(0)
    , m_lastHeartRateSuccessBootMs(0)
    , m_lastHeartRateBurstSucceeded(false)
    , m_stepsSinceHeartRateSuccess(0)
    , m_stillHeartRateSkipCount(0)
    , m_consecutiveNoContactMisses(0)
    , m_lastNoContactBootMs(0)
    , m_stepsSinceNoContactMiss(0)
    , m_offWristHeartRateSkipCount(0)
    , m_lastEvaluatedStepBinMs(0)
    , m_lowActivityBins(0)
    , m_adaptiveActiveUntilMs(0)
    , m_adaptiveCooldownUntilMs(0)
    , m_batteryLevel(-1)
    , m_charging(true)
    , m_heartRateAttemptStartedMs(0)
    , m_heartRateAttempt(0)
    , m_heartRateBurstActive(false)
    , m_lastHeartRateSourceTs(0)
    , m_lastHeartRateBackendGeneration(0)
    , m_lastHeartRateSessionMarker(0)
    , m_lastHeartRateSequence(0)
    , m_lastHeartRateQuality(-1)
    , m_heartRateMissCount(0)
    , m_heartRateDuplicateCount(0)
{
    m_sampleTimer->setTimerType(Qt::CoarseTimer);
    m_stepTimer->setTimerType(Qt::CoarseTimer);
    m_stepWakeTimer->setSingleShot(true);
    m_stepWakeTimer->setInterval(STEP_WAKE_READ_DELAY_MS);
    m_flushTimer->setTimerType(Qt::CoarseTimer);
    m_heartRatePollTimer->setTimerType(Qt::CoarseTimer);
    m_heartRateRetryTimer->setSingleShot(true);
    m_heartRateRetryTimer->setTimerType(Qt::CoarseTimer);
    m_activityBurstTimer->setSingleShot(true);
    m_activityBurstTimer->setTimerType(Qt::CoarseTimer);
    m_movementBurstTimer->setSingleShot(true);
    m_movementBurstTimer->setTimerType(Qt::CoarseTimer);

    connect(m_sampleTimer, &QTimer::timeout, this, &HealthMonitor::onSampleTimer);
    connect(m_stepTimer, &QTimer::timeout, this, [this]() {
        onStepTimer();
        onFlushTimer();
    });
    connect(m_stepWakeTimer, &QTimer::timeout, this, [this]() {
        onStepTimer();
        onFlushTimer();
    });
    connect(m_flushTimer, &QTimer::timeout, this, &HealthMonitor::onFlushTimer);
    connect(m_heartRatePollTimer, &QTimer::timeout, this, &HealthMonitor::onHeartRatePoll);
    connect(m_heartRateRetryTimer, &QTimer::timeout, this, &HealthMonitor::onHeartRateRetry);
    connect(m_activityBurstTimer, &QTimer::timeout,
            this, &HealthMonitor::onActivityBurstTimeout);
    connect(m_movementBurstTimer, &QTimer::timeout,
            this, &HealthMonitor::onMovementBurstTimeout);
    m_settingsReloadTimer.setSingleShot(true);
    m_settingsReloadTimer.setInterval(80);
    connect(&m_settingsReloadTimer, &QTimer::timeout, this, &HealthMonitor::reloadSettings);
    connect(&m_settingsWatcher, &QFileSystemWatcher::fileChanged, this, [this]() {
        m_settingsReloadTimer.start();
    });
    connect(&m_settingsWatcher, &QFileSystemWatcher::directoryChanged, this, [this]() {
        const QFileInfo file(settingsPath());
        if (file.exists() || file.isSymLink())
            m_settingsReloadTimer.start();
    });
    if (m_sensors) {
        connect(m_sensors, &SensorController::heartRateReadingAvailable,
                this, &HealthMonitor::onMinuteHeartRateReading);
        connect(m_sensors, &SensorController::stepCountReadingAvailable,
                this, &HealthMonitor::onStepCountReadingAvailable);
        connect(m_sensors, &SensorController::accelerometerReadingAvailable,
                this, &HealthMonitor::onAccelerometerReadingAvailable);
        connect(m_sensors, &SensorController::sensorError, this,
                [this](const QString &sensor, const QString &error) {
            if (sensor == QLatin1String("accelerometer") &&
                m_activityBurstActive) {
                finishActivityBurst(
                    QStringLiteral("sensor_error:%1").arg(error));
            }
            if (sensor == QLatin1String("accelerometer") &&
                m_movementBurstActive) {
                finishMovementBurst(
                    QStringLiteral("sensor_error:%1").arg(error));
            }
        });
        connect(m_sensors, &SensorController::backendChanged, this,
                [this](const QString &) {
            if (!m_sensors->isReady()) {
                stopActivityBurst();
                stopMovementBurst();
                m_activityStepBins.clear();
                m_lastActivityStepEvidenceMs = 0;
                m_pendingAdaptiveActivation = false;
                m_adaptiveCooldownUntilMs =
                    QDateTime::currentMSecsSinceEpoch() +
                    m_settings.activity.cooldownSeconds * 1000LL;
                if (m_heartRateBurstActive)
                    finishHeartRateAttempt(
                        false, QStringLiteral("backend_restart"));
                useAdaptiveHeartRate(
                    false, QStringLiteral("backend_restart"));
                return;
            }
            if (!m_running || !m_settings.enabled ||
                !m_settings.steps.enabled) {
                return;
            }
            scheduleStepSampling();
        }, Qt::QueuedConnection);
    }
    if (m_sensorLeases) {
        connect(m_sensorLeases, &SensorLeaseManager::leaseExpired,
                this, &HealthMonitor::onActivityLeaseExpired);
    }

    loadSettings();
}

HealthMonitor::~HealthMonitor()
{
    stopHeartRateSampling();
}

void HealthMonitor::start()
{
    if (m_running) return;
    m_running = true;
    refreshSettingsWatch();
    resolvePendingJournals();

    if (!m_settings.enabled) {
        qInfo() << "HealthMonitor: Health tracking is disabled";
        return;
    }

    qInfo() << "HealthMonitor: Starting health monitoring";
    qInfo() << "  HR:" << m_settings.heartRate.enabled
            << "Steps:" << m_settings.steps.enabled
            << "HRV:" << m_settings.hrv.enabled
            << "SpO2:" << m_settings.spo2.enabled;

    // Open database
    if (!m_store->isOpen()) {
        m_store->open();
    }

    // Unreplayed journals hold older data; ingestion stays refused until they
    // are applied, so baselines and sample order remain correct.
    loadStepCounterState();
    m_store->pruneOlderThan(m_settings.retentionDays);
    m_store->close();
    flushBuffer();

    // Flush timer is NOT started here — it starts on-demand when the
    // sample buffer first becomes non-empty (see ensureFlushTimer()).
    // It is a coarse timer, so it does not wake the watch from suspend.
    // Screen-off commits happen on the existing health wake, at most hourly.

    // Start sampling based on effective config
    scheduleSampling();
}

HealthMonitor::StopResult HealthMonitor::stop()
{
    if (m_running) {
        m_running = false;
        m_settingsReloadTimer.stop();
        const QStringList paths =
            m_settingsWatcher.files() + m_settingsWatcher.directories();
        if (!paths.isEmpty())
            m_settingsWatcher.removePaths(paths);

        qInfo() << "HealthMonitor: Stopping";

        stopSampling();
        m_flushTimer->stop();
    }

    if (flushBuffer())
        return StopResult::Flushed;
    if (m_sampleBuffer.isEmpty() && !m_stepStateDirty) {
        // Only an earlier journal is outstanding and it is still on disk.
        return m_persistenceFault == QStringLiteral("journal_unreadable")
            ? StopResult::Failed : StopResult::Journaled;
    }
    if (writePendingJournal())
        return StopResult::Journaled;
    qCritical() << "HealthMonitor: pending health data could not be persisted:"
                << m_persistenceFault;
    return StopResult::Failed;
}

bool HealthMonitor::setSettings(const HealthSettings &settings)
{
    const QString path = settingsPath();
    const QFileInfo target(path);
    QSaveFile file(path);
    const QByteArray json = QJsonDocument(settings.toJson()).toJson(QJsonDocument::Compact);
    if (target.isSymLink() || (target.exists() && !target.isFile()) ||
        !openStateFile(file) ||
        file.write(json) != json.size() || !file.commit()) {
        qWarning() << "HealthMonitor: Could not atomically save health settings";
        return false;
    }
    m_settingsReloadFault.clear();
    applySettings(settings);
    return true;
}

HealthSettings HealthMonitor::withProfilePolicy(
    const HealthSettings &saved) const
{
    HealthSettings effective = saved;
    if (!m_profileHeartRateAllowed) {
        effective.heartRate.enabled = false;
        effective.hrv.enabled = false;
        effective.spo2.enabled = false;
    }
    if (!m_profileStepsAllowed)
        effective.steps.enabled = false;
    return effective;
}

void HealthMonitor::setProfilePolicy(bool heartRateAllowed, bool stepsAllowed)
{
    if (m_profileHeartRateAllowed == heartRateAllowed &&
        m_profileStepsAllowed == stepsAllowed)
        return;
    m_profileHeartRateAllowed = heartRateAllowed;
    m_profileStepsAllowed = stepsAllowed;
    applySettings(m_userSettings);
}

void HealthMonitor::applySettings(const HealthSettings &userSettings)
{
    m_userSettings = userSettings;
    const HealthSettings settings = withProfilePolicy(userSettings);
    if (m_settings.toJson() == settings.toJson())
        return;
    const bool wasEnabled = m_settings.enabled;
    const bool heartRateChanged = metricConfigToJson(m_settings.heartRate) !=
            metricConfigToJson(settings.heartRate) ||
        metricConfigToJson(m_settings.hrv) != metricConfigToJson(settings.hrv);
    const bool stepsChanged = m_settings.steps.enabled != settings.steps.enabled;
    const bool spo2Changed = metricConfigToJson(m_settings.spo2) !=
        metricConfigToJson(settings.spo2);
    const bool activityChanged =
        activityConfigToJson(m_settings.activity) !=
        activityConfigToJson(settings.activity);
    m_settings = settings;
    if (m_store)
        m_store->setRetentionDays(m_settings.retentionDays);
    configureActivityClassifier();
    emit settingsChanged(m_settings);

    qInfo() << "HealthMonitor: Settings updated"
            << "enabled:" << settings.enabled
            << "HR:" << settings.heartRate.enabled
            << "steps:" << settings.steps.enabled;

    if (m_running) {
        if (!wasEnabled && settings.enabled) {
            const bool wasOpen = m_store->isOpen();
            if (!m_store->isOpen()) m_store->open();
            loadStepCounterState();
            if (!wasOpen)
                m_store->close();
            scheduleSampling();
        } else if (wasEnabled && !settings.enabled) {
            stopSampling();
            m_flushTimer->stop();
            flushBuffer();
        } else if (settings.enabled) {
            if (heartRateChanged || activityChanged) {
                stopActivityBurst();
                stopHeartRateSampling();
                scheduleHeartRateSampling();
                if (settings.steps.enabled)
                    scheduleStepSampling();
            }
            if (stepsChanged) {
                if (settings.steps.enabled)
                    scheduleStepSampling();
                else
                    stopStepSampling();
            }
        }
    }

    if (!m_workoutActive && (wasEnabled != settings.enabled || heartRateChanged || spo2Changed)) {
        emit effectiveSensorConfigChanged(m_settings.effectiveSensorConfig(
            m_profileSensorConfig, m_workoutActive));
    }
}

void HealthMonitor::onDisplayStateChanged(const QString &state)
{
    bool wasOn = m_screenOn;
    m_screenOn = (state == QLatin1String("on"));

    if (!m_settings.enabled || !m_running) return;

    if (m_screenOn && !wasOn) {
        // The wearer touched the watch; resume the normal probe cadence.
        m_consecutiveNoContactMisses = 0;
        // Screen woke up — flush buffered data so UI has fresh readings
        flushBuffer();
        if (m_settings.steps.enabled)
            m_stepWakeTimer->start();
    } else if (!m_screenOn) {
        m_stepWakeTimer->stop();
    }
    // Sampling continues regardless of screen state — we want background HR.
    // The profile's sensor mode controls the interval (Low=30min, Medium=5min).
}

void HealthMonitor::onProfileChanged(const SensorConfig &profileSensorConfig)
{
    m_profileSensorConfig = profileSensorConfig;
    emit effectiveSensorConfigChanged(
        m_settings.effectiveSensorConfig(
            profileSensorConfig, m_workoutActive));
}

void HealthMonitor::setWorkoutActive(bool active)
{
    if (m_workoutActive == active) return;
    m_workoutActive = active;

    if (!m_settings.enabled) return;

    if (active) {
        if (!m_running)
            return;
        stopHeartRateSampling();
        qDebug() << "HealthMonitor: Workout active — background HR lease released";
    } else {
        qDebug() << "HealthMonitor: Workout ended — resuming health sampling";
        emit effectiveSensorConfigChanged(
            m_settings.effectiveSensorConfig(
                m_profileSensorConfig, m_workoutActive));
        if (m_running)
            scheduleSampling();
    }
}

void HealthMonitor::setBatteryState(int level, bool charging)
{
    const int previousLevel = m_batteryLevel;
    const bool previousCharging = m_charging;
    m_batteryLevel = level;
    m_charging = charging;
    if ((charging || level < m_settings.activity.lowBatteryPercent) &&
        (previousLevel != level || previousCharging != charging)) {
        if (m_activityBurstActive)
            finishActivityBurst(QStringLiteral("battery_state"));
        else
            useAdaptiveHeartRate(false, QStringLiteral("battery_state"));
    }

}

void HealthMonitor::setBatteryMonitor(BatteryMonitor *batteryMonitor)
{
    m_batteryMonitor = batteryMonitor;
    if (m_batteryMonitor)
        setBatteryState(
            m_batteryMonitor->level(),
            m_batteryMonitor->charging());
}

// ─── Sampling ───────────────────────────────────────────────────────────────

void HealthMonitor::scheduleSampling()
{
    scheduleHeartRateSampling();
    scheduleStepSampling();
}

void HealthMonitor::scheduleHeartRateSampling()
{
    if (!m_settings.enabled || m_workoutActive)
        return;

    SensorConfig eff = m_settings.effectiveSensorConfig(
        m_profileSensorConfig, m_workoutActive);

    int intervalMs = 0;
    if (m_settings.usesMinuteHeartRateBurst()) {
        startMinuteHeartRateAlarm();
    } else if (m_settings.heartRate.enabled || m_settings.hrv.enabled) {
        if (m_settings.heartRate.enabled &&
            m_settings.heartRate.samplingMode ==
                QLatin1String("ten_minute_burst")) {
            startTenMinuteHeartRateAlarm();
        } else {
            switch (eff.heart_rate) {
            case SensorMode::Low:     intervalMs = 30 * 60 * 1000; break;
            case SensorMode::Medium:  intervalMs = 5 * 60 * 1000;  break;
            case SensorMode::High:    intervalMs = 60 * 1000;       break;
            case SensorMode::Workout: intervalMs = 1000;            break;
            default:                  intervalMs = 0;                break;
            }
        }
    }

    if (intervalMs > 0) {
        m_sampleTimer->start(intervalMs);
        qInfo() << "HealthMonitor: HR sampling every"
                << (intervalMs / 1000) << "seconds";
    }
}

void HealthMonitor::scheduleStepSampling()
{
    if (!m_settings.enabled || !m_settings.steps.enabled)
        return;
    if (!ensureStepLease()) {
        m_stepLastFault = QStringLiteral("sensor_unavailable");
        HealthStore::Sample sample;
        sample.ts = QDateTime::currentMSecsSinceEpoch();
        sample.metric = QStringLiteral("steps_miss");
        sample.value = 0;
        sample.quality = 2;
        sample.source = m_sensors
            ? m_sensors->backendName() : QStringLiteral("none");
        sample.sourceTs = sample.ts;
        sample.metadata[QStringLiteral("reason")] = m_stepLastFault;
        sample.metadata[QStringLiteral("available")] = false;
        if (reserveSampleSlots(1))
            m_sampleBuffer.append(sample);
        flushBuffer();
        if (m_sensorLeases) {
            QJsonObject details;
            details[QStringLiteral("reason")] = m_stepLastFault;
            m_sensorLeases->recordAudit(
                QStringLiteral("step_counter_unavailable"),
                QStringLiteral("step_count"), details);
        }
        emit healthDataUpdated(QStringLiteral("steps_miss"));
        return;
    }

    if (stepRecoveryCoalescedWithHeartRate()) {
        m_stepTimer->stop();
        qInfo() << "HealthMonitor: Step recovery shares the ten-minute HR wake";
        return;
    }
    if (!m_stepTimer->isActive()) {
        m_stepTimer->start(STEP_RECOVERY_INTERVAL_MS);
        qInfo() << "HealthMonitor: Step recovery sampled every"
                << (STEP_RECOVERY_INTERVAL_MS / 1000) << "seconds";
    }
}

bool HealthMonitor::stepRecoveryCoalescedWithHeartRate() const
{
    return m_running && m_settings.enabled && m_settings.steps.enabled &&
        !m_workoutActive && m_settings.heartRate.enabled &&
        m_settings.heartRate.samplingMode ==
            QLatin1String("ten_minute_burst") &&
        m_minuteHeartRateFd >= 0 &&
        m_periodicBurstMode;
}

bool HealthMonitor::adaptiveHealthEnabled() const
{
    return m_settings.enabled && m_settings.activity.enabled &&
        m_settings.heartRate.enabled &&
        m_settings.heartRate.samplingMode ==
            QLatin1String("ten_minute_burst") &&
        !m_charging &&
        m_batteryLevel >= m_settings.activity.lowBatteryPercent;
}

bool HealthMonitor::isFastHeartRatePending() const
{
    return m_adaptiveHeartRateActive || m_pendingAdaptiveActivation;
}

bool HealthMonitor::stillHeartRateBackoffApplies(bool stepsRead) const
{
    // Needs a successful measurement this boot, a step counter read on this
    // tick and evidence the wearer has hardly moved since. Any miss, fault,
    // fast-cadence request or workout falls back to the normal 10 minutes.
    if (!stepsRead || !m_lastHeartRateBurstSucceeded ||
        m_lastHeartRateSuccessBootMs <= 0 || m_lastStepCount < 0 ||
        !stepFaultAllowsHeartRateBackoff(m_stepLastFault) || m_workoutActive ||
        m_activityBurstActive || isFastHeartRatePending() ||
        m_stepsSinceHeartRateSuccess >= STILL_HR_STEP_THRESHOLD) {
        return false;
    }
    const qint64 age = bootTimeMs() - m_lastHeartRateSuccessBootMs;
    return age >= 0 && age < STILL_HR_MAX_GAP_MS - STILL_HR_ALARM_SLACK_MS;
}

bool HealthMonitor::offWristHeartRateBackoffApplies(bool stepsRead) const
{
    // Needs a step read on this tick to show the watch has not been carried,
    // and at least two confirmed no-contact bursts in a row.
    if (!stepsRead || m_lastStepCount < 0 ||
        !stepFaultAllowsHeartRateBackoff(m_stepLastFault) ||
        m_consecutiveNoContactMisses < OFF_WRIST_BACKOFF_AFTER_MISSES ||
        m_lastNoContactBootMs <= 0 || m_workoutActive ||
        m_activityBurstActive || isFastHeartRatePending() ||
        m_stepsSinceNoContactMiss >= OFF_WRIST_STEP_THRESHOLD) {
        return false;
    }
    const int doublings = qMin(
        m_consecutiveNoContactMisses - OFF_WRIST_BACKOFF_AFTER_MISSES + 1, 8);
    const qint64 gap = qMin<qint64>(
        OFF_WRIST_MAX_GAP_MS,
        static_cast<qint64>(
            m_healthWakeIntervalMs > 0
                ? m_healthWakeIntervalMs : TEN_MINUTE_HR_INTERVAL_MS)
            << doublings);
    const qint64 age = bootTimeMs() - m_lastNoContactBootMs;
    return age >= 0 && age < gap - STILL_HR_ALARM_SLACK_MS;
}

int HealthMonitor::currentHeartRateCadenceMs() const
{
    if (isFastHeartRatePending() && adaptiveHealthEnabled()) {
        return m_settings.activity.activeHeartRateCadenceSeconds * 1000;
    }
    return m_healthWakeIntervalMs;
}

int HealthMonitor::currentHeartRateAttemptMs() const
{
    if (m_settings.usesMinuteHeartRateBurst() ||
        isFastHeartRatePending()) {
        return MINUTE_HR_CAPTURE_MS;
    }
    return HR_BURST_ATTEMPT_MS;
}

void HealthMonitor::recordActivitySteps(qint64 nowMs, qint64 delta)
{
    if (delta <= 0 || !adaptiveHealthEnabled())
        return;
    const qint64 bin = (nowMs / 60000LL) * 60000LL;
    m_activityStepBins[bin] += static_cast<int>(delta);
    m_lastActivityStepEvidenceMs =
        qMax(m_lastActivityStepEvidenceMs, nowMs);
    for (auto it = m_activityStepBins.begin();
         it != m_activityStepBins.end() &&
             it.key() < bin - 20 * 60000LL;) {
        it = m_activityStepBins.erase(it);
    }
}

bool HealthMonitor::stepActivityEvidenceFresh(qint64 nowMs) const
{
    if (m_lastActivityStepEvidenceMs <= 0 ||
        m_lastActivityStepEvidenceMs > nowMs) {
        return false;
    }
    const qint64 age =
        nowMs - m_lastActivityStepEvidenceMs;
    return age <= m_settings.activity.freshStepEvidenceSeconds * 1000LL;
}

bool HealthMonitor::stepActivityIsStrong(
    qint64 nowMs, int *activeBins, int *totalSteps) const
{
    const qint64 currentBin = (nowMs / 60000LL) * 60000LL;
    const qint64 completedBin = currentBin - 60000LL;
    int active = 0;
    int total = 0;
    int previousWindow = 0;
    for (int index = 0; index < 10; ++index) {
        const int count = m_activityStepBins.value(
            completedBin - index * 60000LL, 0);
        if (count >= m_settings.activity.activeStepsPerMinute)
            ++active;
    }
    for (int index = 0; index < 10; ++index) {
        total += m_activityStepBins.value(
            currentBin - index * 60000LL, 0);
    }
    for (int index = 10; index < 20; ++index) {
        previousWindow += m_activityStepBins.value(
            currentBin - index * 60000LL, 0);
    }
    if (activeBins)
        *activeBins = active;
    if (totalSteps)
        *totalSteps = total;
    if (!stepActivityEvidenceFresh(nowMs))
        return false;
    return active >= m_settings.activity.activeMinutesRequired ||
        total >= m_settings.activity.fallbackWindowSteps ||
        (total >= m_settings.activity.fallbackConsecutiveWindowSteps &&
         previousWindow >=
             m_settings.activity.fallbackConsecutiveWindowSteps);
}

bool HealthMonitor::stepActivityNeedsProbe(qint64 nowMs) const
{
    if (!stepActivityEvidenceFresh(nowMs))
        return false;
    int activeBins = 0;
    int totalSteps = 0;
    if (stepActivityIsStrong(nowMs, &activeBins, &totalSteps))
        return false;
    if (totalSteps < m_settings.activity.probeMinimumSteps)
        return false;
    return activityProbeAllowed(nowMs);
}

bool HealthMonitor::activityProbeAllowed(qint64 nowMs) const
{
    int recent = 0;
    for (qint64 atMs : m_activityProbeTimesMs) {
        if (atMs > nowMs - 3600000LL)
            ++recent;
    }
    return recent < m_settings.activity.maxProbesPerHour;
}

bool HealthMonitor::stepActivityRenewable(
    qint64 nowMs, int *renewalBins) const
{
    if (!stepActivityEvidenceFresh(nowMs))
        return false;
    const qint64 completedBin =
        ((nowMs / 60000LL) * 60000LL) - 60000LL;
    int active = 0;
    for (int index = 0;
         index < m_settings.activity.renewalWindowMinutes;
         ++index) {
        if (m_activityStepBins.value(
                completedBin - index * 60000LL, 0) >=
            m_settings.activity.renewalStepsPerMinute) {
            ++active;
        }
    }
    if (renewalBins)
        *renewalBins = active;
    return active >= m_settings.activity.renewalMinutesRequired;
}

bool HealthMonitor::continueAdaptiveActivity(qint64 nowMs)
{
    if (!m_adaptiveHeartRateActive)
        return false;
    const qint64 completedBin =
        ((nowMs / 60000LL) * 60000LL) - 60000LL;
    if (m_lastEvaluatedStepBinMs > 0 &&
        completedBin > m_lastEvaluatedStepBinMs) {
        for (qint64 bin = m_lastEvaluatedStepBinMs + 60000LL;
             bin <= completedBin; bin += 60000LL) {
            if (m_activityStepBins.value(bin, 0) <
                m_settings.activity.lowStepsPerMinute) {
                ++m_lowActivityBins;
            } else {
                m_lowActivityBins = 0;
            }
        }
    }
    m_lastEvaluatedStepBinMs = qMax(
        m_lastEvaluatedStepBinMs, completedBin);
    const bool renewed = stepActivityRenewable(nowMs);
    if (renewed) {
        m_adaptiveActiveUntilMs =
            nowMs + m_settings.activity.activeHoldSeconds * 1000LL;
    }
    if (m_lowActivityBins >= m_settings.activity.lowBinsToExit) {
        useAdaptiveHeartRate(false, QStringLiteral("activity_decay"));
        m_adaptiveCooldownUntilMs =
            nowMs + m_settings.activity.cooldownSeconds * 1000LL;
        m_lowActivityBins = 0;
    } else if (nowMs >= m_adaptiveActiveUntilMs && !renewed) {
        useAdaptiveHeartRate(false, QStringLiteral("hold_expired"));
        m_adaptiveCooldownUntilMs =
            nowMs + m_settings.activity.cooldownSeconds * 1000LL;
    }
    return m_adaptiveHeartRateActive;
}

bool HealthMonitor::startActivityBurst()
{
    if (m_activityBurstActive || !adaptiveHealthEnabled() ||
        !m_minuteHeartRateWakeHeld || !m_sensors) {
        return false;
    }

    const auto reject = [this](const QString &fault) {
        m_activityFault = fault;
        m_pendingAdaptiveActivation = false;
        m_lastActivityResult = ActivityClassifier::Result();
        useAdaptiveHeartRate(false, fault);
        m_nextActivityCheckMs =
            qMax<qint64>(bootTimeMs(), 0) +
            m_settings.activity.recheckSeconds * 1000;
        return false;
    };

    const SensorController::MotionGateCapabilities capabilities =
        m_sensors->motionGateCapabilities();
    if (!capabilities.qualifiedForSuspendGate()) {
        if (capabilities.source ==
            SensorController::MotionGateSource::ApRaw) {
            return reject(
                QStringLiteral("motion_gate_ap_raw_unqualified"));
        }
        if (!capabilities.available)
            return reject(QStringLiteral("motion_gate_unavailable"));
        return reject(
            capabilities.fault.isEmpty()
                ? QStringLiteral("motion_gate_capability_unqualified")
                : capabilities.fault);
    }

    const SensorController::MotionGateReading reading =
        m_sensors->lastMotionGateReading();
    if (!reading.valid) {
        return reject(
            reading.fault.isEmpty()
                ? QStringLiteral("motion_gate_reading_invalid")
                : reading.fault);
    }
    if (!reading.fault.isEmpty())
        return reject(reading.fault);
    if (reading.source != capabilities.source)
        return reject(QStringLiteral("motion_gate_source_mismatch"));
    if (!reading.fresh || reading.observedAtMs <= 0)
        return reject(QStringLiteral("motion_gate_reading_not_fresh"));
    const qint64 observedAtMs =
        QDateTime::currentMSecsSinceEpoch();
    const qint64 ageMs = observedAtMs - reading.observedAtMs;
    if (ageMs < 0)
        return reject(QStringLiteral("motion_gate_reading_from_future"));
    if (ageMs > capabilities.maximumReadingAgeMs)
        return reject(QStringLiteral("motion_gate_reading_stale"));
    if (!std::isfinite(reading.confidence) ||
        reading.confidence < 0.0 || reading.confidence > 1.0) {
        return reject(QStringLiteral("motion_gate_confidence_invalid"));
    }

    m_activityBurstActive = false;
    m_activityLeaseId.clear();
    m_activityBurstStartedMs = 0;
    m_lastActivityBurstDurationMs = 0;
    m_activityFault.clear();
    m_lastActivityResult.state = reading.active
        ? ActivityClassifier::State::Active
        : ActivityClassifier::State::Still;
    m_lastActivityResult.confidence = reading.confidence;
    m_lastActivityResult.samples = 1;
    m_lastActivityResult.activeSamples = reading.active ? 1 : 0;
    m_lastActivityResult.quietSamples = reading.active ? 0 : 1;
    m_lastActivityResult.peakDeviationMg = 0.0;
    ++m_activityBurstCount;
    m_activityProbeTimesMs.erase(
        std::remove_if(
            m_activityProbeTimesMs.begin(),
            m_activityProbeTimesMs.end(),
            [observedAtMs](qint64 atMs) {
                return atMs <= observedAtMs - 3600000LL;
            }),
        m_activityProbeTimesMs.end());
    m_activityProbeTimesMs.append(observedAtMs);
    m_pendingAdaptiveActivation =
        reading.active && m_adaptiveCooldownUntilMs <= observedAtMs;
    if (!m_pendingAdaptiveActivation) {
        useAdaptiveHeartRate(
            false, reading.active
                ? QStringLiteral("cooldown")
                : QStringLiteral("still"));
        m_adaptiveCooldownUntilMs =
            observedAtMs +
            m_settings.activity.cooldownSeconds * 1000LL;
    }
    m_nextActivityCheckMs =
        qMax<qint64>(bootTimeMs(), 0) +
        m_settings.activity.recheckSeconds * 1000;
    if (m_settings.activity.diagnostics && m_sensorLeases) {
        QJsonObject details;
        details[QStringLiteral("capabilities")] =
            capabilities.toJson();
        details[QStringLiteral("reading")] = reading.toJson();
        m_sensorLeases->recordAudit(
            QStringLiteral("adaptive_motion_gate"),
            QString(), details);
    }
    return reading.active;
}

void HealthMonitor::finishActivityBurst(const QString &fault)
{
    if (!m_activityBurstActive)
        return;
    m_activityBurstTimer->stop();
    m_activityBurstActive = false;
    if (m_activityBurstStartedMs > 0) {
        m_lastActivityBurstDurationMs = static_cast<int>(qMax<qint64>(
            0,
            QDateTime::currentMSecsSinceEpoch() -
                m_activityBurstStartedMs));
        m_activityWakeMsTotal += m_lastActivityBurstDurationMs;
        m_activityBurstStartedMs = 0;
    }
    if (!m_activityLeaseId.isEmpty()) {
        m_sensorLeases->releaseLease(
            m_activityLeaseId, QStringLiteral("bolide-powerd-health"));
        m_activityLeaseId.clear();
    }

    const qint64 now = bootTimeMs();
    m_nextActivityCheckMs =
        qMax<qint64>(now, 0) +
        m_settings.activity.recheckSeconds * 1000;
    ActivityClassifier::Result result;
    if (fault.isEmpty())
        result = m_activityClassifier.finish();
    m_lastActivityResult = result;
    m_activityFault = fault;
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    int activeBins = 0;
    int recentSteps = 0;
    const bool strongSteps =
        stepActivityIsStrong(nowMs, &activeBins, &recentSteps);
    const bool stepSupported =
        fault.isEmpty() &&
        (strongSteps ||
         (recentSteps >= m_settings.activity.probeMinimumSteps &&
          result.state == ActivityClassifier::State::Active));
    m_pendingAdaptiveActivation =
        stepSupported && m_adaptiveCooldownUntilMs <= nowMs;
    if (!stepSupported) {
        m_pendingAdaptiveActivation = false;
        m_adaptiveHeartRateActive = false;
        m_adaptiveCooldownUntilMs =
            nowMs + m_settings.activity.cooldownSeconds * 1000LL;
    }

    if (m_running && m_settings.enabled &&
        m_settings.heartRate.enabled &&
        !m_heartRateBurstActive) {
        startHeartRateBurst();
    }
    if (!m_heartRateBurstActive && now >= 0) {
        armMinuteHeartRateAlarm(m_nextMinuteHeartRateMs);
        releaseHeartRateWake();
    }
}

void HealthMonitor::stopActivityBurst()
{
    m_activityBurstTimer->stop();
    if (!m_activityLeaseId.isEmpty() && m_sensorLeases) {
        m_sensorLeases->releaseLease(
            m_activityLeaseId, QStringLiteral("bolide-powerd-health"));
    }
    m_activityLeaseId.clear();
    m_activityBurstActive = false;
}

bool HealthMonitor::startMovementBurst()
{
    // Sleep-movement logging only ever piggybacks on the periodic (ten-
    // minute class) HR wake window; it must never justify its own wakeup,
    // and must never run concurrently with the adaptive minute-burst path
    // or an active workout.
    if (m_movementBurstActive || !m_settings.activity.sleepMovementEnabled ||
        !m_sensors || !m_sensorLeases || m_workoutActive ||
        !m_minuteHeartRateWakeHeld || !m_periodicBurstMode) {
        return false;
    }

    const int accelIntervalMs =
        qBound(10, m_settings.activity.accelerometerIntervalMs, 200);
    const int burstMs =
        qBound(500, m_settings.activity.movementBurstDurationMs, 10000);

    m_movementLeaseId = m_sensorLeases->acquireLease(
        QStringLiteral("bolide-powerd-health"),
        QStringLiteral("sleep-movement-burst"),
        QStringLiteral("accelerometer"),
        accelIntervalMs,
        burstMs + 2000);
    if (m_movementLeaseId.isEmpty()) {
        m_movementFault = QStringLiteral("sensor_unavailable");
        return false;
    }

    m_movementClassifier.reset();
    m_movementBurstActive = true;
    m_movementFault.clear();
    m_movementBurstStartedMs = QDateTime::currentMSecsSinceEpoch();
    ++m_movementBurstCount;
    m_movementBurstTimer->start(burstMs);
    return true;
}

void HealthMonitor::recordMovementSample(
    const ActivityClassifier::Result &result, const QString &fault)
{
    if (!m_store)
        return;
    HealthStore::Sample sample;
    sample.ts = QDateTime::currentMSecsSinceEpoch();
    sample.metric = QStringLiteral("movement");
    // 0 = unknown/insufficient data, 1 = still, 2 = active — a reduced,
    // on-device classification only; raw accelerometer samples are never
    // written to disk.
    if (!fault.isEmpty() ||
        result.state == ActivityClassifier::State::Unknown) {
        sample.value = 0;
        sample.quality = 2; // weak signal
    } else {
        sample.value =
            result.state == ActivityClassifier::State::Active ? 2 : 1;
        sample.quality = 0;
    }
    sample.source = QStringLiteral("accelerometer");
    sample.metadata[QStringLiteral("confidence")] = result.confidence;
    sample.metadata[QStringLiteral("samples")] = result.samples;
    sample.metadata[QStringLiteral("active_samples")] =
        result.activeSamples;
    sample.metadata[QStringLiteral("quiet_samples")] = result.quietSamples;
    sample.metadata[QStringLiteral("peak_deviation_mg")] =
        result.peakDeviationMg;
    if (!fault.isEmpty())
        sample.metadata[QStringLiteral("fault")] = fault;
    m_sampleBuffer.append(sample);
}

void HealthMonitor::recordConsumptionSample(const QString &wakeSource)
{
    if (!m_store || !reserveSampleSlots(1))
        return;
    HealthStore::Sample sample;
    sample.ts = QDateTime::currentMSecsSinceEpoch();
    sample.metric = QStringLiteral("consumption");
    const qint64 counterUah = m_batteryMonitor
        ? m_batteryMonitor->chargeCounterUah() : 0;
    qint64 deltaUah = 0;
    if (m_lastConsumptionChargeCounterUah >= 0 && counterUah != 0) {
        deltaUah = counterUah - m_lastConsumptionChargeCounterUah;
    }
    if (counterUah != 0)
        m_lastConsumptionChargeCounterUah = counterUah;
    sample.value = static_cast<double>(deltaUah);
    sample.quality = counterUah != 0 ? 0 : 2;
    sample.source = QStringLiteral("coulomb_counter");
    sample.metadata[QStringLiteral("wake_source")] = wakeSource;
    sample.metadata[QStringLiteral("wake_count")] = m_wakeCount;
    sample.metadata[QStringLiteral("hr_burst_active")] =
        m_heartRateBurstActive;
    sample.metadata[QStringLiteral("movement_burst_active")] =
        m_movementBurstActive;
    sample.metadata[QStringLiteral("charge_counter_uah")] = counterUah;
    sample.metadata[QStringLiteral("charging")] = m_charging;
    if (!m_lastHeartRateWakeOutcome.isEmpty())
        sample.metadata[QStringLiteral("hr_outcome")] =
            m_lastHeartRateWakeOutcome;
    sample.metadata[QStringLiteral("hr_still_skips")] =
        m_stillHeartRateSkipCount;
    sample.metadata[QStringLiteral("hr_off_wrist_skips")] =
        m_offWristHeartRateSkipCount;
    m_sampleBuffer.append(sample);
}

void HealthMonitor::finishMovementBurst(const QString &fault)
{
    if (!m_movementBurstActive) {
        releaseHeartRateWake();
        return;
    }
    m_movementBurstTimer->stop();
    m_movementBurstActive = false;
    if (!m_movementLeaseId.isEmpty() && m_sensorLeases) {
        m_sensorLeases->releaseLease(
            m_movementLeaseId, QStringLiteral("bolide-powerd-health"));
        m_movementLeaseId.clear();
    }
    ActivityClassifier::Result result;
    if (fault.isEmpty())
        result = m_movementClassifier.finish();
    m_movementFault = fault;
    recordMovementSample(result, fault);
    releaseHeartRateWake();
}

void HealthMonitor::stopMovementBurst()
{
    m_movementBurstTimer->stop();
    if (!m_movementLeaseId.isEmpty() && m_sensorLeases) {
        m_sensorLeases->releaseLease(
            m_movementLeaseId, QStringLiteral("bolide-powerd-health"));
    }
    m_movementLeaseId.clear();
    m_movementBurstActive = false;
}

void HealthMonitor::useAdaptiveHeartRate(
    bool active, const QString &reason)
{
    m_adaptiveHeartRateActive =
        active && adaptiveHealthEnabled();
    if (!m_adaptiveHeartRateActive)
        m_pendingAdaptiveActivation = false;
    const qint64 now = bootTimeMs();
    if (now >= 0 && m_minuteHeartRateFd >= 0) {
        m_nextMinuteHeartRateMs =
            now + currentHeartRateCadenceMs();
    }
    if (!m_adaptiveHeartRateActive &&
        reason != QLatin1String("still")) {
        m_lastActivityResult = ActivityClassifier::Result();
    }
    if (m_settings.activity.diagnostics && m_sensorLeases) {
        QJsonObject details;
        details[QStringLiteral("active")] =
            m_adaptiveHeartRateActive;
        details[QStringLiteral("reason")] = reason;
        details[QStringLiteral("next_cadence_seconds")] =
            currentHeartRateCadenceMs() / 1000;
        m_sensorLeases->recordAudit(
            QStringLiteral("adaptive_hr_cadence"),
            QString(), details);
    }
}

void HealthMonitor::stopSampling()
{
    stopHeartRateSampling();
    stopStepSampling();
}

void HealthMonitor::stopHeartRateSampling()
{
    stopActivityBurst();
    stopMovementBurst();
    m_adaptiveHeartRateActive = false;
    m_nextActivityCheckMs = 0;
    stopMinuteHeartRateAlarm();
    m_sampleTimer->stop();
    m_heartRatePollTimer->stop();
    m_heartRateRetryTimer->stop();
    m_heartRateBurstActive = false;
    if (m_adaptiveHrWakeStartedMs > 0) {
        m_adaptiveHrWakeMsTotal += qMax<qint64>(
            0,
            QDateTime::currentMSecsSinceEpoch() -
                m_adaptiveHrWakeStartedMs);
        m_adaptiveHrWakeStartedMs = 0;
    }

    if (m_sensorLeases && !m_heartRateLeaseId.isEmpty())
        m_sensorLeases->releaseLease(m_heartRateLeaseId);
    m_heartRateLeaseId.clear();
    releaseHeartRateWake();
}

void HealthMonitor::stopStepSampling()
{
    m_stepTimer->stop();
    m_stepWakeTimer->stop();
    if (m_sensorLeases && !m_stepLeaseId.isEmpty())
        m_sensorLeases->releaseLease(m_stepLeaseId);
    m_stepLeaseId.clear();
}

void HealthMonitor::onSampleTimer()
{
    if (!m_settings.enabled || m_workoutActive)
        return;

    if (m_batteryMonitor) {
        m_batteryMonitor->refreshForHealthGate();
        setBatteryState(
            m_batteryMonitor->level(),
            m_batteryMonitor->charging());
    }
    const bool coalescedSteps =
        stepRecoveryCoalescedWithHeartRate();
    if (coalescedSteps &&
        (m_lastStepRecoveryMs == 0 ||
         QDateTime::currentMSecsSinceEpoch() - m_lastStepRecoveryMs >=
             STEP_RECOVERY_INTERVAL_MS - STEP_RECOVERY_SLACK_MS)) {
        collectStepSample();
        flushIfDue();
    }
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    if (m_adaptiveHeartRateActive) {
        continueAdaptiveActivity(nowMs);
    } else if (adaptiveHealthEnabled() &&
               nowMs >= m_adaptiveCooldownUntilMs) {
        int activeBins = 0;
        int recentSteps = 0;
        if (stepActivityIsStrong(
                nowMs, &activeBins, &recentSteps)) {
            m_pendingAdaptiveActivation = true;
            m_lastActivityResult.state =
                ActivityClassifier::State::Active;
            m_lastActivityResult.confidence = qMin(
                1.0,
                static_cast<double>(activeBins) /
                    m_settings.activity.activeMinutesRequired);
            m_lastActivityResult.samples = 10;
            m_lastActivityResult.activeSamples = activeBins;
            m_activityFault.clear();
        } else if (stepActivityNeedsProbe(nowMs)) {
            startActivityBurst();
        }
    }
    if (m_settings.heartRate.enabled &&
        m_settings.heartRate.samplingMode ==
            QLatin1String("ten_minute_burst")) {
        if (stillHeartRateBackoffApplies(coalescedSteps)) {
            ++m_stillHeartRateSkipCount;
            m_lastHeartRateWakeOutcome = QStringLiteral("still_backoff");
            if (m_sensorLeases) {
                m_sensorLeases->recordAudit(
                    QStringLiteral("hr_burst_skipped_still"),
                    QStringLiteral("heart_rate"),
                    {{QStringLiteral("steps_since_hr"),
                      m_stepsSinceHeartRateSuccess},
                     {QStringLiteral("age_ms"),
                      bootTimeMs() - m_lastHeartRateSuccessBootMs}});
            }
        } else if (offWristHeartRateBackoffApplies(coalescedSteps)) {
            ++m_offWristHeartRateSkipCount;
            m_lastHeartRateWakeOutcome = QStringLiteral("off_wrist_backoff");
            if (m_sensorLeases) {
                m_sensorLeases->recordAudit(
                    QStringLiteral("hr_burst_skipped_off_wrist"),
                    QStringLiteral("heart_rate"),
                    {{QStringLiteral("consecutive_no_contact"),
                      m_consecutiveNoContactMisses},
                     {QStringLiteral("steps_since_miss"),
                      m_stepsSinceNoContactMiss},
                     {QStringLiteral("age_ms"),
                      bootTimeMs() - m_lastNoContactBootMs}});
            }
        } else if (m_settings.heartRate.skipWhenCharging && m_charging) {
            m_lastHeartRateWakeOutcome = QStringLiteral("charging_skip");
            if (m_sensorLeases) {
                m_sensorLeases->recordAudit(
                    QStringLiteral("hr_burst_skipped_charging"),
                    QStringLiteral("heart_rate"), QJsonObject());
            }
        } else {
            m_lastHeartRateWakeOutcome = QStringLiteral("attempted");
            startHeartRateBurst();
        }
    } else if (m_settings.heartRate.enabled || m_settings.hrv.enabled) {
        m_lastHeartRateWakeOutcome = QStringLiteral("attempted");
        collectHeartRateSample();
    }
    if (coalescedSteps && !m_heartRateBurstActive)
        flushIfDue();
}

void HealthMonitor::onStepTimer()
{
    if (m_settings.enabled && m_settings.steps.enabled)
        collectStepSample();
}

void HealthMonitor::onActivityBurstTimeout()
{
    finishActivityBurst();
}

void HealthMonitor::onMovementBurstTimeout()
{
    finishMovementBurst();
}

void HealthMonitor::onActivityLeaseExpired(
    const QString &leaseId, const QString &sensorName)
{
    if (sensorName == QLatin1String("accelerometer") &&
        m_activityBurstActive && leaseId == m_activityLeaseId) {
        finishActivityBurst(QStringLiteral("lease_expired"));
    } else if (sensorName == QLatin1String("accelerometer") &&
               m_movementBurstActive && leaseId == m_movementLeaseId) {
        finishMovementBurst(QStringLiteral("lease_expired"));
    } else if (sensorName == QLatin1String("heart_rate") &&
               m_heartRateBurstActive &&
               leaseId == m_heartRateLeaseId) {
        m_heartRateLeaseId.clear();
        finishHeartRateAttempt(false, QStringLiteral("lease_expired"));
    }
}

void HealthMonitor::onAccelerometerReadingAvailable(
    const SensorController::SensorReading &reading)
{
    if (m_activityBurstActive && reading.valid) {
        m_activityClassifier.addSample(
            reading.hardwareTimestampUs, reading.x, reading.y, reading.z);
    }
    if (m_movementBurstActive && reading.valid) {
        m_movementClassifier.addSample(
            reading.hardwareTimestampUs, reading.x, reading.y, reading.z);
    }
}

void HealthMonitor::collectHeartRateSample()
{
    if (!m_sensors)
        return;
    acceptHeartRateReading(m_sensors->lastHeartRateReading());
}

void HealthMonitor::startHeartRateBurst()
{
    if (m_heartRateBurstActive)
        return;
    m_heartRateAttempt = 0;
    if (!m_sensorLeases) {
        recordHeartRateMiss(QStringLiteral("lease_manager_unavailable"));
        if (m_pendingAdaptiveActivation) {
            m_pendingAdaptiveActivation = false;
            useAdaptiveHeartRate(
                false, QStringLiteral("lease_manager_unavailable"));
        }
        return;
    }
    m_heartRateBurstActive = true;
    if (isFastHeartRatePending())
        ++m_adaptiveHrBurstCount;
    beginHeartRateAttempt();
}

void HealthMonitor::beginHeartRateAttempt()
{
    if (!m_heartRateBurstActive)
        return;

    m_heartRateAttemptStartedMs = QDateTime::currentMSecsSinceEpoch();
    m_heartRateLastFault.clear();
    m_heartRateLastAttemptReading = SensorController::SensorReading();
    const bool minute = m_settings.usesMinuteHeartRateBurst();
    const bool adaptive = m_adaptiveHeartRateActive;
    if (adaptive || m_pendingAdaptiveActivation)
        m_adaptiveHrWakeStartedMs =
            QDateTime::currentMSecsSinceEpoch();
    m_heartRateLeaseId = m_sensorLeases->acquireLease(
        QStringLiteral("bolide-powerd-health"),
        minute ? QStringLiteral("daily-1m-hr-burst")
               : adaptive ? QStringLiteral("activity-1m-hr-burst")
                          : QStringLiteral("daily-10m-hr-burst"),
        QStringLiteral("heart_rate"),
        HR_BURST_POLL_INTERVAL_MS,
        minute ? MINUTE_HR_LEASE_TTL_MS : HR_LEASE_TTL_MS);

    if (m_heartRateLeaseId.isEmpty()) {
        m_heartRateBurstActive = false;
        recordHeartRateMiss(QStringLiteral("sensor_unavailable"));
        if (m_pendingAdaptiveActivation) {
            m_pendingAdaptiveActivation = false;
            useAdaptiveHeartRate(
                false, QStringLiteral("sensor_unavailable"));
            m_adaptiveCooldownUntilMs =
                QDateTime::currentMSecsSinceEpoch() +
                m_settings.activity.cooldownSeconds * 1000LL;
        }
        return;
    }

    QJsonObject details;
    details[QStringLiteral("attempt")] = m_heartRateAttempt + 1;
    details[QStringLiteral("retries")] = m_heartRateAttempt;
    details[QStringLiteral("lease_id")] = m_heartRateLeaseId;
    m_sensorLeases->recordAudit(
        QStringLiteral("hr_burst_started"), QStringLiteral("heart_rate"), details);
    if (!minute)
        m_heartRatePollTimer->start(HR_BURST_POLL_INTERVAL_MS);
}

void HealthMonitor::startTenMinuteHeartRateAlarm()
{
    const int cadenceSeconds = m_settings.heartRate.cadenceSeconds > 0
        ? m_settings.heartRate.cadenceSeconds
        : TEN_MINUTE_HR_INTERVAL_MS / 1000;
    startHeartRateAlarm(cadenceSeconds * 1000, true);
}

void HealthMonitor::startMinuteHeartRateAlarm()
{
    startHeartRateAlarm(MINUTE_HR_INTERVAL_MS, false);
}

void HealthMonitor::startHeartRateAlarm(int intervalMs, bool periodicBurst)
{
    if (m_minuteHeartRateFd >= 0)
        return;
    m_healthWakeIntervalMs = intervalMs;
    m_periodicBurstMode = periodicBurst;
    m_lastHeartRateWakeOverdueMs = 0;
    m_minuteHeartRateFault.clear();
    timespec resolution{};
    if (::clock_getres(m_minuteHeartRateClock, &resolution) != 0) {
        failMinuteHeartRateAlarm(systemError("HR wake clock", errno));
        return;
    }
    if (!QFileInfo(m_wakeLockDirectory + QStringLiteral("/wake_lock")).isWritable() ||
        !QFileInfo(m_wakeLockDirectory + QStringLiteral("/wake_unlock")).isWritable()) {
        failMinuteHeartRateAlarm(QStringLiteral("timed wake lock unavailable"));
        return;
    }
    const qint64 now = bootTimeMs();
    if (now < 0) {
        failMinuteHeartRateAlarm(systemError("CLOCK_BOOTTIME", errno));
        return;
    }

    m_minuteHeartRateFd = ::timerfd_create(m_minuteHeartRateClock,
                                          TFD_CLOEXEC | TFD_NONBLOCK);
    if (m_minuteHeartRateFd < 0) {
        failMinuteHeartRateAlarm(systemError("timerfd_create", errno));
        return;
    }
    epoll_event event{};
    event.events = EPOLLIN;
    event.data.fd = m_minuteHeartRateFd;
    if (m_minuteHeartRateClock == CLOCK_BOOTTIME_ALARM) {
        __user_cap_header_struct header{};
        header.version = _LINUX_CAPABILITY_VERSION_3;
        __user_cap_data_struct capabilities[2]{};
        if (::syscall(SYS_capget, &header, capabilities) != 0) {
            failMinuteHeartRateAlarm(systemError("capget", errno));
            return;
        }
        if (!(capabilities[CAP_BLOCK_SUSPEND / 32].effective &
              (1U << (CAP_BLOCK_SUSPEND % 32)))) {
            failMinuteHeartRateAlarm(
                QStringLiteral("CAP_BLOCK_SUSPEND unavailable"));
            return;
        }
        event.events |= EPOLLWAKEUP;
    }
    m_minuteHeartRateEpollFd = ::epoll_create1(EPOLL_CLOEXEC);
    if (m_minuteHeartRateEpollFd < 0 ||
        ::epoll_ctl(m_minuteHeartRateEpollFd, EPOLL_CTL_ADD,
                    m_minuteHeartRateFd, &event) != 0) {
        failMinuteHeartRateAlarm(systemError("HR wake epoll", errno));
        return;
    }
    m_heartRateWakeDeliveryGuarded = event.events & EPOLLWAKEUP;
    m_minuteHeartRateNotifier = new QSocketNotifier(
        m_minuteHeartRateEpollFd, QSocketNotifier::Read, this);
    connect(m_minuteHeartRateNotifier, &QSocketNotifier::activated,
            this, &HealthMonitor::onMinuteHeartRateAlarm);
    m_nextMinuteHeartRateMs = now + m_healthWakeIntervalMs;
    armMinuteHeartRateAlarm(m_nextMinuteHeartRateMs);
}

void HealthMonitor::stopMinuteHeartRateAlarm()
{
    if (m_minuteHeartRateNotifier) {
        m_minuteHeartRateNotifier->setEnabled(false);
        m_minuteHeartRateNotifier->deleteLater();
        m_minuteHeartRateNotifier = nullptr;
    }
    if (m_minuteHeartRateEpollFd >= 0) {
        ::close(m_minuteHeartRateEpollFd);
        m_minuteHeartRateEpollFd = -1;
    }
    m_heartRateWakeDeliveryGuarded = false;
    if (m_minuteHeartRateFd >= 0) {
        ::close(m_minuteHeartRateFd);
        m_minuteHeartRateFd = -1;
    }
    m_nextMinuteHeartRateMs = 0;
    m_minuteHeartRateDeadlineMs = 0;
}

void HealthMonitor::armMinuteHeartRateAlarm(qint64 deadlineMs)
{
    itimerspec timer{};
    timer.it_value.tv_sec = deadlineMs / 1000;
    timer.it_value.tv_nsec = (deadlineMs % 1000) * 1000000;
    if (::timerfd_settime(m_minuteHeartRateFd, TFD_TIMER_ABSTIME,
                          &timer, nullptr) != 0) {
        failMinuteHeartRateAlarm(systemError("timerfd_settime", errno));
    }
}

void HealthMonitor::failMinuteHeartRateAlarm(const QString &fault)
{
    m_minuteHeartRateFault = fault;
    qWarning() << "HealthMonitor: suspend-aware HR wake unavailable:"
               << fault;
    stopMinuteHeartRateAlarm();
    if (m_heartRateBurstActive) {
        if (m_periodicBurstMode && !m_adaptiveHeartRateActive)
            m_heartRateAttempt = 1;
        finishHeartRateAttempt(false, QStringLiteral("wake_alarm_unavailable"));
    } else {
        releaseHeartRateWake();
    }
    // The hourly commit rides this alarm. If the alarm is gone, write now
    // so the samples are not stranded until the next screen wake.
    onFlushTimer();
}

static QByteArray heartRateWakeLockName(bool periodicBurst)
{
    return periodicBurst
        ? QByteArrayLiteral("bolide_hr_10m")
        : QByteArrayLiteral("bolide_hr_minute");
}

bool HealthMonitor::acquireHeartRateWake()
{
    // The sensor's data events need not wake the AP. Bound this hold in the
    // kernel as well, so daemon failure cannot leave suspend inhibited.
    const int timeoutMs =
        m_periodicBurstMode
        ? TEN_MINUTE_HR_WAKE_TIMEOUT_MS : MINUTE_HR_WAKE_TIMEOUT_MS;
    QString error;
    if (!KernelWakeLock::acquire(
            m_wakeLockDirectory, heartRateWakeLockName(m_periodicBurstMode),
            timeoutMs, &error)) {
        failMinuteHeartRateAlarm(QStringLiteral("wake_lock: ") + error);
        return false;
    }
    m_minuteHeartRateWakeHeld = true;
    return true;
}

void HealthMonitor::releaseHeartRateWake()
{
    if (!m_minuteHeartRateWakeHeld)
        return;
    m_minuteHeartRateWakeHeld = false;
    QString error;
    if (!KernelWakeLock::release(
            m_wakeLockDirectory, heartRateWakeLockName(m_periodicBurstMode),
            &error)) {
        m_minuteHeartRateFault = QStringLiteral("wake_unlock: ") + error;
        qWarning() << "HealthMonitor: HR wake lock will expire in the kernel:"
                   << m_minuteHeartRateFault;
    }
}

void HealthMonitor::onMinuteHeartRateAlarm()
{
    // EPOLLWAKEUP bridges RTC delivery to the bounded capture hold.
    // The next epoll_wait releases the delivery guard, even with no events.
    while (m_minuteHeartRateEpollFd >= 0) {
        epoll_event event{};
        int ready;
        do {
            ready = ::epoll_wait(m_minuteHeartRateEpollFd, &event, 1, 0);
        } while (ready < 0 && errno == EINTR);
        if (ready < 0) {
            failMinuteHeartRateAlarm(systemError("HR wake epoll_wait", errno));
            return;
        }
        if (!ready)
            return;
        processMinuteHeartRateAlarm();
    }
}

void HealthMonitor::processMinuteHeartRateAlarm()
{
    std::uint64_t expirations = 0;
    ssize_t bytes;
    do {
        bytes = ::read(m_minuteHeartRateFd, &expirations, sizeof(expirations));
    } while (bytes < 0 && errno == EINTR);
    if (bytes < 0 && errno == EAGAIN)
        return;
    if (bytes != sizeof(expirations)) {
        failMinuteHeartRateAlarm(bytes < 0 ? systemError("timerfd read", errno)
                                           : QStringLiteral("short timerfd read"));
        return;
    }
    const qint64 deliveredAtMs = bootTimeMs();
    if (deliveredAtMs < 0) {
        failMinuteHeartRateAlarm(systemError("CLOCK_BOOTTIME", errno));
        return;
    }
    const qint64 expectedAtMs =
        m_minuteHeartRateDeadlineMs > 0
        ? m_minuteHeartRateDeadlineMs : m_nextMinuteHeartRateMs;
    if (m_sensorLeases) {
        m_sensorLeases->recordAudit(
            QStringLiteral("hr_wake_alarm_delivered"),
            QStringLiteral("heart_rate"),
            {{QStringLiteral("expected_boottime_ms"), expectedAtMs},
             {QStringLiteral("delivered_boottime_ms"), deliveredAtMs},
             {QStringLiteral("overdue_ms"),
              qMax<qint64>(0, deliveredAtMs - expectedAtMs)},
             {QStringLiteral("delivery_guarded"), m_heartRateWakeDeliveryGuarded},
             {QStringLiteral("phase"),
              m_activityBurstActive ? QStringLiteral("activity")
              : m_heartRateBurstActive ? QStringLiteral("capture")
                                      : QStringLiteral("cadence")}});
    }
    if (m_activityBurstActive) {
        finishActivityBurst(QStringLiteral("wake_deadline"));
        return;
    }

    if (m_heartRateBurstActive) {
        if (m_periodicBurstMode && !m_adaptiveHeartRateActive)
            m_heartRateAttempt = 1;
        finishHeartRateAttempt(false, m_heartRateLastFault.isEmpty()
            ? QStringLiteral("timeout") : m_heartRateLastFault);
        return;
    }

    const qint64 now = bootTimeMs();
    if (now < 0) {
        failMinuteHeartRateAlarm(systemError("CLOCK_BOOTTIME", errno));
        return;
    }
    m_lastHeartRateWakeOverdueMs = qMax<qint64>(
        0, now - m_nextMinuteHeartRateMs);
    // Start from this wake, not from any earlier windows lost to suspend.
    m_nextMinuteHeartRateMs = now + currentHeartRateCadenceMs();
    if (m_periodicBurstMode) {
        m_minuteHeartRateDeadlineMs =
            now + TEN_MINUTE_HR_WAKE_TIMEOUT_MS;
        armMinuteHeartRateAlarm(m_minuteHeartRateDeadlineMs);
        if (m_minuteHeartRateFd < 0 || !acquireHeartRateWake())
            return;
        ++m_wakeCount;
        onSampleTimer();
        if (!m_heartRateBurstActive && !m_activityBurstActive) {
            m_minuteHeartRateDeadlineMs = 0;
            armMinuteHeartRateAlarm(m_nextMinuteHeartRateMs);
            recordConsumptionSample(QStringLiteral("hr_wake"));
            if (!startMovementBurst())
                releaseHeartRateWake();
        }
        return;
    }

    const QString sensor = QStringLiteral("heart_rate");
    if (!m_sensors || !m_sensors->isReady() || !m_sensors->isAvailable(sensor)) {
        m_heartRateAttempt = 0;
        recordHeartRateMiss(QStringLiteral("sensor_unavailable"));
    } else if (m_sensors->appliedIntervalMs(sensor) > 0 ||
               (m_sensorLeases && m_sensorLeases->leaseCount(sensor) > 0)) {
        m_heartRateAttempt = 0;
        recordHeartRateMiss(QStringLiteral("sensor_busy"));
    } else {
        // Arm shutoff before acquiring the sensor. This deadline can wake
        // the watch even if no valid SensorFW signal arrives before suspend.
        m_minuteHeartRateDeadlineMs = now + MINUTE_HR_CAPTURE_MS;
        armMinuteHeartRateAlarm(m_minuteHeartRateDeadlineMs);
        if (m_minuteHeartRateFd < 0 || !acquireHeartRateWake())
            return;
        startHeartRateBurst();
        if (m_heartRateBurstActive) {
            if (m_sensors->appliedIntervalMs(sensor) <= 0)
                finishHeartRateAttempt(false, QStringLiteral("sensor_start_unverified"));
            return;
        }
    }
    m_minuteHeartRateDeadlineMs = 0;
    armMinuteHeartRateAlarm(m_nextMinuteHeartRateMs);
    releaseHeartRateWake();
}

void HealthMonitor::onMinuteHeartRateReading(
    const SensorController::SensorReading &reading)
{
    if (!m_minuteHeartRateDeadlineMs || !m_heartRateBurstActive ||
        m_heartRateLeaseId.isEmpty())
        return;
    const qint64 now = bootTimeMs();
    if (now < 0) {
        failMinuteHeartRateAlarm(systemError("CLOCK_BOOTTIME", errno));
        return;
    }
    if (now >= m_minuteHeartRateDeadlineMs)
        return;
    m_heartRateLastAttemptReading = reading;
    if (reading.source == QLatin1String("sensorfw") &&
        reading.timestampOrigin == QLatin1String("sensorfw_signal_observation") &&
        reading.observedAtMs >= m_heartRateAttemptStartedMs &&
        reading.quality == 0 && reading.value > 0 &&
        m_sensorLeases->hasLease(m_heartRateLeaseId) &&
        acceptHeartRateReading(reading)) {
        finishHeartRateAttempt(true, QString());
    } else if (!reading.fault.isEmpty()) {
        const bool observedContactMiss =
            isObservedContactMiss(reading, m_heartRateAttemptStartedMs);
        m_heartRateLastFault =
            isConfirmedContactMiss(reading.fault) && !observedContactMiss
                ? QStringLiteral("contact_unconfirmed") : reading.fault;
        if (observedContactMiss &&
            QDateTime::currentMSecsSinceEpoch() -
                    m_heartRateAttemptStartedMs >=
                HR_NO_CONTACT_CONFIRM_MS) {
            finishHeartRateAttempt(false, reading.fault);
        }
    }
}

void HealthMonitor::collectStepSample()
{
    m_lastStepRecoveryMs = QDateTime::currentMSecsSinceEpoch();
    if (!ensureStepLease() || !m_sensors)
        return;

    const SensorController::SensorReading reading =
        m_sensors->lastStepCountReading();
    acceptStepReading(reading, false);
}

void HealthMonitor::onStepCountReadingAvailable(
    const SensorController::SensorReading &reading)
{
    if (!m_running || !m_settings.enabled || !m_settings.steps.enabled)
        return;
    acceptStepReading(reading, true);
}

void HealthMonitor::acceptStepReading(
    const SensorController::SensorReading &reading,
    bool commitImmediately)
{
    if (!reading.valid) {
        const QString fault = reading.fault.isEmpty()
            ? QStringLiteral("no_data") : reading.fault;
        if (fault != m_stepLastFault) {
            if (!reserveSampleSlots(1))
                return;
            HealthStore::Sample miss;
            miss.ts = QDateTime::currentMSecsSinceEpoch();
            miss.metric = QStringLiteral("steps_miss");
            miss.value = 0;
            miss.quality = 2;
            miss.source = reading.source;
            miss.sourceTs = miss.ts;
            miss.metadata[QStringLiteral("reason")] = fault;
            m_sampleBuffer.append(miss);
            ensureFlushTimer();
            emit healthDataUpdated(QStringLiteral("steps_miss"));
        }
        m_stepLastFault = fault;
        if (m_sensorLeases) {
            QJsonObject details;
            details[QStringLiteral("fault")] = m_stepLastFault;
            m_sensorLeases->recordAudit(
                QStringLiteral("step_sample_fault"),
                QStringLiteral("step_count"), details);
        }
        return;
    }

    const qint64 steps = static_cast<qint64>(reading.value);
    const qint64 now = reading.sourceTimestampMs > 0
        ? reading.sourceTimestampMs : QDateTime::currentMSecsSinceEpoch();
    const QString today = QDate::currentDate().toString(Qt::ISODate);

    // Reset marker plus step delta; refuse the reading untouched when full so
    // the hardware counter delta is recovered once persistence returns.
    if (!reserveSampleSlots(2))
        return;
    m_stepLastFault.clear();
    if (!reading.fresh && m_lastHardwareStepCount >= 0 &&
        steps == m_lastHardwareStepCount && today == m_lastStepDay) {
        return;
    }

    const qint64 previousCumulative = m_lastStepCount;
    const qint64 previousHardware = m_lastHardwareStepCount;
    const bool initialized = previousCumulative >= 0;
    const bool newBootEpoch =
        initialized && !m_stepBootId.isEmpty() &&
        !m_currentStepBootId.isEmpty() &&
        m_stepBootId != m_currentStepBootId;
    const bool counterReset = initialized &&
        (newBootEpoch ||
         (previousHardware >= 0 && steps < previousHardware) ||
         (previousHardware < 0 && steps < previousCumulative));
    if (counterReset) {
        m_activityStepBins.clear();
        m_lastActivityStepEvidenceMs = 0;
        m_lowActivityBins = 0;
        useAdaptiveHeartRate(
            false, QStringLiteral("step_counter_reset"));
        m_adaptiveCooldownUntilMs =
            QDateTime::currentMSecsSinceEpoch() +
            m_settings.activity.cooldownSeconds * 1000LL;
    }
    qint64 delta = 0;
    qint64 cumulative = steps;
    if (initialized) {
        if (previousHardware >= 0) {
            delta = counterReset ? steps : steps - previousHardware;
        } else {
            delta = counterReset ? steps : steps - previousCumulative;
        }
        cumulative = counterReset
            ? previousCumulative + delta
            : previousCumulative + qMax<qint64>(0, delta);
    }

    if (counterReset) {
        HealthStore::Sample reset;
        reset.ts = now;
        reset.metric = QStringLiteral("steps_reset");
        reset.value = 0;
        reset.quality = 2;
        reset.source = reading.source;
        reset.sourceTs = now;
        reset.metadata[QStringLiteral("previous_counter")] =
            static_cast<double>(previousCumulative);
        reset.metadata[QStringLiteral("new_counter")] = static_cast<double>(steps);
        reset.metadata[QStringLiteral("cumulative_counter")] =
            static_cast<double>(cumulative);
        if (previousHardware >= 0)
            reset.metadata[QStringLiteral("previous_hardware_counter")] =
                static_cast<double>(previousHardware);
        reset.metadata[QStringLiteral("hardware_counter")] =
            static_cast<double>(steps);
        reset.metadata[QStringLiteral("delta")] =
            static_cast<double>(delta);
        reset.metadata[QStringLiteral("boot_epoch_reset")] =
            newBootEpoch;
        reset.metadata[QStringLiteral("timestamp_origin")] =
            reading.timestampOrigin;
        reset.metadata[QStringLiteral("local_day")] = today;
        m_sampleBuffer.append(reset);
    }
    if (initialized && delta > 0) {
        HealthStore::Sample sample;
        sample.ts = now;
        sample.metric = QStringLiteral("steps");
        sample.value = static_cast<double>(delta);
        sample.quality = reading.quality;
        sample.source = reading.source;
        sample.sourceTs = now;
        sample.metadata[QStringLiteral("absolute_counter")] =
            static_cast<double>(steps);
        sample.metadata[QStringLiteral("hardware_counter")] =
            static_cast<double>(steps);
        sample.metadata[QStringLiteral("previous_counter")] =
            static_cast<double>(previousCumulative);
        if (previousHardware >= 0)
            sample.metadata[QStringLiteral("previous_hardware_counter")] =
                static_cast<double>(previousHardware);
        sample.metadata[QStringLiteral("cumulative_counter")] =
            static_cast<double>(cumulative);
        sample.metadata[QStringLiteral("counter_reset")] = counterReset;
        sample.metadata[QStringLiteral("boot_epoch_reset")] =
            newBootEpoch;
        sample.metadata[QStringLiteral("timestamp_origin")] =
            reading.timestampOrigin;
        sample.metadata[QStringLiteral("local_day")] = today;
        m_sampleBuffer.append(sample);
        m_stepsSinceHeartRateSuccess += delta;
        m_stepsSinceNoContactMiss += delta;
        recordActivitySteps(now, delta);
        emit healthDataUpdated(QStringLiteral("steps"));
    }

    m_lastStepCount = cumulative;
    m_lastHardwareStepCount = steps;
    m_stepBootId = m_currentStepBootId;
    m_lastStepRecoveryMs = QDateTime::currentMSecsSinceEpoch();
    m_lastStepTs = now;
    m_lastStepDay = today;
    m_stepSource = reading.source.isEmpty()
        ? QStringLiteral("step_counter") : reading.source;
    m_stepStateDirty = true;
    if (m_sensorLeases) {
        QJsonObject details;
        details[QStringLiteral("source")] = reading.source;
        details[QStringLiteral("quality")] = reading.quality;
        details[QStringLiteral("source_ts_ms")] = now;
        details[QStringLiteral("counter")] =
            static_cast<double>(cumulative);
        details[QStringLiteral("hardware_counter")] =
            static_cast<double>(steps);
        details[QStringLiteral("delta")] = static_cast<double>(delta);
        details[QStringLiteral("counter_reset")] = counterReset;
        m_sensorLeases->recordAudit(
            QStringLiteral("step_sample_accepted"),
            QStringLiteral("step_count"), details);
    }
    ensureFlushTimer();
    if (commitImmediately && m_stepStateDirty)
        flushBuffer();
}

void HealthMonitor::onHeartRatePoll()
{
    if (!m_heartRateBurstActive || !m_sensors)
        return;

    const SensorController::SensorReading reading =
        m_sensors->lastHeartRateReading();
    m_heartRateLastAttemptReading = reading;
    if (acceptHeartRateReading(reading)) {
        finishHeartRateAttempt(true, QString());
        return;
    }

    const bool observedContactMiss =
        isObservedContactMiss(reading, m_heartRateAttemptStartedMs);
    if (!reading.fault.isEmpty())
        m_heartRateLastFault =
            isConfirmedContactMiss(reading.fault) && !observedContactMiss
                ? QStringLiteral("contact_unconfirmed") : reading.fault;
    else if (reading.valid)
        m_heartRateLastFault = QStringLiteral("stale_or_duplicate");

    const qint64 elapsedMs =
        QDateTime::currentMSecsSinceEpoch() - m_heartRateAttemptStartedMs;
    if ((observedContactMiss &&
         elapsedMs >= HR_NO_CONTACT_CONFIRM_MS) ||
        elapsedMs >= currentHeartRateAttemptMs()) {
        finishHeartRateAttempt(false, m_heartRateLastFault.isEmpty()
            ? QStringLiteral("timeout") : m_heartRateLastFault);
    }
}

void HealthMonitor::onHeartRateRetry()
{
    if (m_heartRateBurstActive)
        beginHeartRateAttempt();
}

void HealthMonitor::finishHeartRateAttempt(bool success, const QString &reason)
{
    m_heartRatePollTimer->stop();
    if (m_adaptiveHrWakeStartedMs > 0) {
        m_adaptiveHrWakeMsTotal += qMax<qint64>(
            0,
            QDateTime::currentMSecsSinceEpoch() -
                m_adaptiveHrWakeStartedMs);
        m_adaptiveHrWakeStartedMs = 0;
    }
    const bool minute = m_settings.usesMinuteHeartRateBurst();
    const bool preserveScheduledCadence =
        !minute && !isFastHeartRatePending() && m_periodicBurstMode;
    const qint64 scheduledHeartRateDeadlineMs =
        m_nextMinuteHeartRateMs;
    bool sensorReleased = true;
    if (m_sensorLeases && !m_heartRateLeaseId.isEmpty())
        sensorReleased =
            m_sensorLeases->releaseLease(m_heartRateLeaseId);
    m_heartRateLeaseId.clear();

    QJsonObject details;
    details[QStringLiteral("attempt")] = m_heartRateAttempt + 1;
    details[QStringLiteral("retries")] = m_heartRateAttempt;
    details[QStringLiteral("success")] = success;
    details[QStringLiteral("sensor_released")] = sensorReleased;
    const qint64 attemptElapsedMs = qMax<qint64>(
        0, QDateTime::currentMSecsSinceEpoch() - m_heartRateAttemptStartedMs);
    details[QStringLiteral("attempt_elapsed_ms")] = attemptElapsedMs;
    details[QStringLiteral("observation")] =
        heartRateObservationDetails(m_heartRateLastAttemptReading);
    if (!reason.isEmpty())
        details[QStringLiteral("reason")] = reason;

    const bool quietMiss = isQuietHeartRateMiss(reason);
    // An attempt that used its whole capture window is a genuine miss. A
    // retry would add up to 15 s of wake with the sensor off plus another
    // window, so only attempts that failed early (restart, lease loss) retry.
    const bool ranFullWindow =
        attemptElapsedMs >= currentHeartRateAttemptMs();
    if (!success && !quietMiss && !ranFullWindow && !minute &&
        !m_adaptiveHeartRateActive && m_heartRateAttempt == 0) {
        m_heartRateAttempt = 1;
        if (m_sensorLeases)
            m_sensorLeases->recordAudit(
                QStringLiteral("hr_burst_retry"),
                QStringLiteral("heart_rate"), details);
        m_heartRateRetryTimer->start(HR_BURST_RETRY_DELAY_MS);
        return;
    }

    m_minuteHeartRateDeadlineMs = 0;
    m_heartRateBurstActive = false;
    m_lastHeartRateBurstSucceeded = success;
    if (success) {
        m_lastHeartRateSuccessBootMs = bootTimeMs();
        m_stepsSinceHeartRateSuccess = 0;
        m_consecutiveNoContactMisses = 0;
    } else if (isConfirmedContactMiss(reason)) {
        ++m_consecutiveNoContactMisses;
        m_lastNoContactBootMs = bootTimeMs();
        m_stepsSinceNoContactMiss = 0;
    } else {
        m_consecutiveNoContactMisses = 0;
    }
    const QString event = !success ? QStringLiteral("hr_burst_missed")
        : sensorReleased ? QStringLiteral("hr_burst_complete")
                         : QStringLiteral("hr_burst_stop_pending");
    if (m_sensorLeases)
        m_sensorLeases->recordAudit(event, QStringLiteral("heart_rate"), details);
    if (!success) {
        recordHeartRateMiss(reason);
        m_pendingAdaptiveActivation = false;
        if (m_adaptiveHeartRateActive || !reason.isEmpty())
            useAdaptiveHeartRate(false, QStringLiteral("hr_miss"));
        m_adaptiveCooldownUntilMs =
            QDateTime::currentMSecsSinceEpoch() +
            m_settings.activity.cooldownSeconds * 1000LL;
        if (preserveScheduledCadence &&
            scheduledHeartRateDeadlineMs > 0) {
            m_nextMinuteHeartRateMs =
                scheduledHeartRateDeadlineMs;
        }
    } else if (m_pendingAdaptiveActivation) {
        const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
        m_pendingAdaptiveActivation = false;
        m_lastEvaluatedStepBinMs =
            ((nowMs / 60000LL) * 60000LL) - 60000LL;
        m_lowActivityBins = 0;
        m_adaptiveActiveUntilMs =
            nowMs + m_settings.activity.activeHoldSeconds * 1000LL;
        m_adaptiveCooldownUntilMs = 0;
        useAdaptiveHeartRate(true, QStringLiteral("contact_confirmed"));
    }
    if (!minute)
        flushIfDue();
    if (m_minuteHeartRateFd >= 0) {
        const qint64 now = bootTimeMs();
        if (now < 0) {
            failMinuteHeartRateAlarm(systemError("CLOCK_BOOTTIME", errno));
            return;
        }
        if (minute) {
            // Keep the normal minute boundary unless delivery was late enough
            // to eat the off time between attempts.
            m_nextMinuteHeartRateMs = qMax(
                m_nextMinuteHeartRateMs,
                now + MINUTE_HR_INTERVAL_MS - MINUTE_HR_CAPTURE_MS);
        }
        armMinuteHeartRateAlarm(m_nextMinuteHeartRateMs);
    }
    if (m_periodicBurstMode)
        recordConsumptionSample(QStringLiteral("hr_wake"));
    if (!m_periodicBurstMode || !startMovementBurst())
        releaseHeartRateWake();
}

bool HealthMonitor::acceptHeartRateReading(
    const SensorController::SensorReading &reading)
{
    if (!reading.valid || reading.quality > 0) {
        return false;
    }

    const qint64 sourceTs = reading.sourceTimestampMs > 0
        ? reading.sourceTimestampMs : reading.observedAtMs;
    const bool sameSession =
        reading.backendGeneration == m_lastHeartRateBackendGeneration &&
        reading.sessionMarker == m_lastHeartRateSessionMarker;
    const bool duplicateSequence = sameSession && reading.sequence > 0 &&
        reading.sequence <= m_lastHeartRateSequence;
    const bool staleTimestamp = sameSession && reading.sequence == 0 &&
        sourceTs > 0 && sourceTs <= m_lastHeartRateSourceTs;
    if (!reading.fresh || duplicateSequence || staleTimestamp) {
        ++m_heartRateDuplicateCount;
        if (m_sensorLeases) {
            QJsonObject details;
            details[QStringLiteral("source_ts_ms")] = sourceTs;
            details[QStringLiteral("sequence")] =
                static_cast<qint64>(reading.sequence);
            details[QStringLiteral("session_marker")] =
                static_cast<qint64>(reading.sessionMarker);
            m_sensorLeases->recordAudit(
                QStringLiteral("hr_sample_deduplicated"),
                QStringLiteral("heart_rate"), details);
        }
        return false;
    }

    if (!reserveSampleSlots(1))
        return false;

    m_lastHeartRateSourceTs = sourceTs;
    m_lastHeartRateBackendGeneration = reading.backendGeneration;
    m_lastHeartRateSessionMarker = reading.sessionMarker;
    m_lastHeartRateSequence = reading.sequence;
    m_lastHeartRateQuality = reading.quality;

    HealthStore::Sample sample;
    sample.ts = sourceTs > 0
        ? sourceTs : QDateTime::currentMSecsSinceEpoch();
    sample.metric = QStringLiteral("hr");
    sample.value = reading.value;
    sample.quality = reading.quality;
    sample.source = reading.source;
    sample.sourceTs = sourceTs;
    sample.metadata[QStringLiteral("timestamp_origin")] =
        reading.timestampOrigin;
    sample.metadata[QStringLiteral("observed_at_ms")] =
        reading.observedAtMs;
    sample.metadata[QStringLiteral("sequence")] =
        static_cast<qint64>(reading.sequence);
    sample.metadata[QStringLiteral("session_marker")] =
        static_cast<qint64>(reading.sessionMarker);
    sample.metadata[QStringLiteral("backend_generation")] =
        static_cast<qint64>(reading.backendGeneration);
    sample.metadata[QStringLiteral("burst")] =
        m_heartRateBurstActive;
    if (m_heartRateBurstActive) {
        sample.metadata[QStringLiteral("attempts")] =
            m_heartRateAttempt + 1;
        sample.metadata[QStringLiteral("retries")] =
            m_heartRateAttempt;
    }
    if (m_settings.usesMinuteHeartRateBurst())
        sample.metadata[QStringLiteral("cadence_ms")] = MINUTE_HR_INTERVAL_MS;
    m_sampleBuffer.append(sample);
    if (m_sensorLeases) {
        QJsonObject details;
        details[QStringLiteral("source")] = reading.source;
        details[QStringLiteral("quality")] = reading.quality;
        details[QStringLiteral("source_ts_ms")] = sourceTs;
        details[QStringLiteral("sequence")] =
            static_cast<qint64>(reading.sequence);
        details[QStringLiteral("session_marker")] =
            static_cast<qint64>(reading.sessionMarker);
        if (m_heartRateBurstActive) {
            details[QStringLiteral("attempt")] =
                m_heartRateAttempt + 1;
            details[QStringLiteral("retries")] =
                m_heartRateAttempt;
        }
        m_sensorLeases->recordAudit(
            QStringLiteral("hr_sample_accepted"),
            QStringLiteral("heart_rate"), details);
    }
    ensureFlushTimer();
    emit healthDataUpdated(QStringLiteral("hr"));
    return true;
}

void HealthMonitor::recordHeartRateMiss(const QString &reason)
{
    ++m_heartRateMissCount;
    m_lastHeartRateQuality = 2;
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    HealthStore::Sample sample;
    sample.ts = nowMs;
    sample.metric = QStringLiteral("hr_miss");
    sample.value = 0;
    sample.quality = 2;
    sample.source = m_sensors
        ? m_sensors->backendName() : QStringLiteral("none");
    sample.sourceTs = nowMs;
    sample.metadata[QStringLiteral("reason")] =
        reason.isEmpty() ? QStringLiteral("unknown") : reason;
    sample.metadata[QStringLiteral("attempts")] = m_heartRateAttempt + 1;
    sample.metadata[QStringLiteral("retries")] = m_heartRateAttempt;
    sample.metadata[QStringLiteral("cadence_ms")] =
        m_settings.usesMinuteHeartRateBurst()
            ? MINUTE_HR_INTERVAL_MS
            : (m_healthWakeIntervalMs > 0
                   ? m_healthWakeIntervalMs : TEN_MINUTE_HR_INTERVAL_MS);
    sample.metadata[QStringLiteral("quiet_miss")] =
        isQuietHeartRateMiss(reason);
    sample.metadata[QStringLiteral("boot_id")] = m_currentStepBootId;
    sample.metadata[QStringLiteral("attempt_started_at_ms")] =
        m_heartRateAttemptStartedMs;
    sample.metadata[QStringLiteral("observation")] =
        heartRateObservationDetails(m_heartRateLastAttemptReading);
    if (reserveSampleSlots(1))
        m_sampleBuffer.append(sample);
    ensureFlushTimer();
    emit healthDataUpdated(QStringLiteral("hr_miss"));
}

bool HealthMonitor::ensureStepLease()
{
    if (!m_sensorLeases)
        return false;

    if (!m_stepLeaseId.isEmpty() &&
        m_sensorLeases->renewLease(
            m_stepLeaseId, STEP_LEASE_TTL_MS,
            QStringLiteral("bolide-powerd-health"))) {
        return true;
    }

    m_stepLeaseId = m_sensorLeases->acquireLease(
        QStringLiteral("bolide-powerd-health"),
        QStringLiteral("daily-hardware-step-counter"),
        QStringLiteral("step_count"),
        STEP_RECOVERY_INTERVAL_MS,
        STEP_LEASE_TTL_MS);
    return !m_stepLeaseId.isEmpty();
}

void HealthMonitor::loadStepCounterState()
{
    if (!m_store)
        return;

    const HealthStore::StepCounterState state =
        m_store->stepCounterState(QStringLiteral("stepcountersensor"));
    if (!state.valid)
        return;

    m_lastStepCount = state.counter;
    m_lastHardwareStepCount = state.hardwareCounter;
    m_stepBootId = state.bootId;
    m_lastStepTs = state.sourceTs;
    m_lastStepDay = state.localDay;
}

// ─── Flush ──────────────────────────────────────────────────────────────────

void HealthMonitor::flushIfDue()
{
    // With the screen on the UI reads the store, so commit at once. Only a
    // screen-off burst keeps its reading in RAM.
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (!m_screenOn && m_lastSuccessfulFlushMs > 0 &&
        now >= m_lastSuccessfulFlushMs &&
        now - m_lastSuccessfulFlushMs < FLUSH_INTERVAL_MS)
        return;
    onFlushTimer();
}

void HealthMonitor::onFlushTimer()
{
    flushBuffer();

    // Periodic maintenance: prune old data once a day
    // (approximated by checking every flush whether we've crossed midnight)
    static qint64 lastPruneDay = 0;
    qint64 today = QDateTime::currentMSecsSinceEpoch() / (24LL * 3600 * 1000);
    if (today != lastPruneDay) {
        lastPruneDay = today;
        const bool wasOpen = m_store->isOpen();
        if (!wasOpen)
            m_store->open();
        m_store->pruneOlderThan(m_settings.retentionDays);
        if (!wasOpen)
            m_store->close();
    }
}

bool HealthMonitor::flushBuffer()
{
    if (m_journalBlocked && !resolvePendingJournals())
        return false;

    if (m_sampleBuffer.isEmpty() && !m_stepStateDirty) {
        // Nothing to write — stop the flush timer so it doesn't wake CPU
        m_flushTimer->stop();
        return true;
    }

    if (!m_store->isOpen() && !m_store->open()) {
        ++m_flushFailureCount;
        m_persistenceFault = QStringLiteral("sqlite_open_failed");
        qWarning() << "HealthMonitor: health database unavailable; retaining"
                   << m_sampleBuffer.size() << "samples";
        return false;
    }

    bool committed = false;
    if (m_stepStateDirty) {
        HealthStore::StepCounterState state;
        state.valid = m_lastStepCount >= 0;
        state.source = QStringLiteral("stepcountersensor");
        state.counter = m_lastStepCount;
        state.hardwareCounter = m_lastHardwareStepCount;
        state.bootId = m_stepBootId;
        state.sourceTs = m_lastStepTs;
        state.localDay = m_lastStepDay;
        state.updatedAt = QDateTime::currentMSecsSinceEpoch();
        committed = state.valid &&
            m_store->writeSamplesAndStepState(m_sampleBuffer, state);
        if (!committed) {
            ++m_flushFailureCount;
            m_persistenceFault = QStringLiteral("sqlite_write_failed");
            qWarning() << "HealthMonitor: atomic step flush failed; retaining buffer";
            return false;
        }
        m_stepStateDirty = false;
    } else {
        committed = !m_sampleBuffer.isEmpty()
            && m_store->writeSamples(m_sampleBuffer);
        if (!committed) {
            ++m_flushFailureCount;
            m_persistenceFault = QStringLiteral("sqlite_write_failed");
            qWarning() << "HealthMonitor: sample flush failed; retaining buffer";
            return false;
        }
    }

    m_sampleBuffer.clear();
    m_persistenceFault.clear();
    m_lastSuccessfulFlushMs = QDateTime::currentMSecsSinceEpoch();

    // Buffer is now empty — stop flush timer until new samples arrive
    m_flushTimer->stop();
    emit samplesStored();

    // An idle connection does not inhibit suspend. Keep it to avoid schema
    // setup and a WAL checkpoint on every hardware step report.
    return true;
}

// Refuses new input rather than dropping accepted samples when persistence is
// failing. Callers must not advance any baseline when this returns false.
bool HealthMonitor::reserveSampleSlots(int count)
{
    if (m_journalBlocked && !resolvePendingJournals()) {
        ++m_rejectedSampleCount;
        return false;
    }
    if (m_sampleBuffer.size() + count <= MAX_PENDING_SAMPLES)
        return true;
    flushBuffer();
    if (m_sampleBuffer.size() + count <= MAX_PENDING_SAMPLES)
        return true;
    ++m_rejectedSampleCount;
    if (m_persistenceFault.isEmpty())
        m_persistenceFault = QStringLiteral("sqlite_write_failed");
    qWarning() << "HealthMonitor: pending health buffer full; refusing input ("
               << m_persistenceFault << ")";
    return false;
}

static const QString JOURNAL_PATTERN = QStringLiteral("health-pending*.json");
static constexpr int JOURNAL_VERSION = 1;

QString HealthMonitor::newJournalPath() const
{
    const QDir dir(m_configDir);
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    for (int n = 0;; ++n) {
        const QString name = QStringLiteral("health-pending-%1-%2.json")
            .arg(now, 13, 10, QLatin1Char('0')).arg(n);
        if (!dir.exists(name))
            return dir.filePath(name);
    }
}

static QJsonObject sampleToJson(const HealthStore::Sample &s)
{
    QJsonObject o;
    o[QStringLiteral("ts")] = s.ts;
    o[QStringLiteral("metric")] = s.metric;
    o[QStringLiteral("value")] = s.value;
    o[QStringLiteral("quality")] = s.quality;
    o[QStringLiteral("source")] = s.source;
    o[QStringLiteral("source_ts")] = s.sourceTs;
    o[QStringLiteral("metadata")] = s.metadata;
    o[QStringLiteral("workout_session_id")] = s.workoutSessionId;
    return o;
}

static bool sampleFromJson(const QJsonValue &v, HealthStore::Sample &s)
{
    if (!v.isObject())
        return false;
    const QJsonObject o = v.toObject();
    if (!o.value(QStringLiteral("ts")).isDouble() ||
        !o.value(QStringLiteral("metric")).isString() ||
        !o.value(QStringLiteral("value")).isDouble())
        return false;
    s.ts = static_cast<qint64>(o.value(QStringLiteral("ts")).toDouble());
    s.metric = o.value(QStringLiteral("metric")).toString();
    s.value = o.value(QStringLiteral("value")).toDouble();
    s.quality = o.value(QStringLiteral("quality")).toInt();
    s.source = o.value(QStringLiteral("source")).toString();
    s.sourceTs = static_cast<qint64>(
        o.value(QStringLiteral("source_ts")).toDouble());
    s.metadata = o.value(QStringLiteral("metadata")).toObject();
    s.workoutSessionId =
        o.value(QStringLiteral("workout_session_id")).toString();
    return true;
}

// Replays every pending journal through the store's receipt-protected
// transaction, then deletes it. An unreadable journal is left untouched and
// keeps ingestion blocked until an operator moves or repairs it.
bool HealthMonitor::resolvePendingJournals()
{
    const QDir dir(m_configDir);
    QStringList files =
        dir.entryList({JOURNAL_PATTERN}, QDir::Files, QDir::Name);
    const QString legacy = QStringLiteral("health-pending.json");
    if (files.removeAll(legacy) > 0)
        files.prepend(legacy);
    if (files.isEmpty()) {
        m_journalBlocked = false;
        return true;
    }
    m_journalBlocked = true;

    if (!m_store->isOpen() && !m_store->open()) {
        ++m_flushFailureCount;
        m_persistenceFault = QStringLiteral("sqlite_open_failed");
        return false;
    }

    for (const QString &name : files) {
        const QString path = dir.filePath(name);
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) {
            m_persistenceFault = QStringLiteral("journal_unreadable");
            qCritical() << "HealthMonitor: cannot read pending journal" << path;
            return false;
        }
        if (file.size() > 8 * 1024 * 1024) {
            m_persistenceFault = QStringLiteral("journal_unreadable");
            qCritical() << "HealthMonitor: oversized journal preserved:" << path;
            return false;
        }
        const QByteArray raw = file.readAll();
        file.close();
        const QString id = QString::fromLatin1(
            QCryptographicHash::hash(raw, QCryptographicHash::Sha256).toHex());

        const QJsonDocument doc = QJsonDocument::fromJson(raw);
        QVector<HealthStore::Sample> samples;
        bool valid = doc.isObject() &&
            doc.object().value(QStringLiteral("version")).toInt() ==
                JOURNAL_VERSION &&
            doc.object().value(QStringLiteral("samples")).isArray();
        if (valid) {
            const QJsonArray array =
                doc.object().value(QStringLiteral("samples")).toArray();
            if (array.size() > MAX_PENDING_SAMPLES)
                valid = false;
            for (const QJsonValue &value : array) {
                HealthStore::Sample sample;
                if (!valid || !sampleFromJson(value, sample)) {
                    valid = false;
                    break;
                }
                samples.append(sample);
            }
        }
        if (!valid) {
            m_persistenceFault = QStringLiteral("journal_unreadable");
            qCritical() << "HealthMonitor: pending journal unreadable or"
                           " unsupported; preserved untouched:" << path;
            return false;
        }

        HealthStore::StepCounterState state;
        const QJsonValue stateValue =
            doc.object().value(QStringLiteral("step_state"));
        if (stateValue.isObject()) {
            const QJsonObject s = stateValue.toObject();
            state.source = QStringLiteral("stepcountersensor");
            state.counter = static_cast<qint64>(
                s.value(QStringLiteral("counter")).toDouble(-1));
            state.hardwareCounter = static_cast<qint64>(
                s.value(QStringLiteral("hardware_counter")).toDouble(-1));
            state.bootId = s.value(QStringLiteral("boot_id")).toString();
            state.sourceTs = static_cast<qint64>(
                s.value(QStringLiteral("source_ts")).toDouble());
            state.localDay = s.value(QStringLiteral("local_day")).toString();
            state.updatedAt = QDateTime::currentMSecsSinceEpoch();
            state.valid = state.counter >= 0;
            if (!state.valid) {
                m_persistenceFault = QStringLiteral("journal_unreadable");
                return false;
            }
        }

        if (m_store->replayJournal(
                id, samples, stateValue.isObject() ? &state : nullptr) ==
            HealthStore::ReplayResult::Failed) {
            ++m_flushFailureCount;
            m_persistenceFault = QStringLiteral("sqlite_write_failed");
            return false;
        }
        if (!QFile::remove(path)) {
            m_persistenceFault = QStringLiteral("journal_remove_failed");
            return false;
        }
    }

    m_journalBlocked = false;
    m_persistenceFault.clear();
    // The store now holds the authoritative baseline; nothing was ingested
    // while blocked.
    loadStepCounterState();
    return true;
}

bool HealthMonitor::writePendingJournal()
{
    QJsonArray samples;
    for (const HealthStore::Sample &sample : m_sampleBuffer)
        samples.append(sampleToJson(sample));
    QJsonObject root;
    root[QStringLiteral("version")] = 1;
    root[QStringLiteral("samples")] = samples;
    if (m_stepStateDirty && m_lastStepCount >= 0) {
        QJsonObject state;
        state[QStringLiteral("counter")] = static_cast<double>(m_lastStepCount);
        state[QStringLiteral("hardware_counter")] =
            static_cast<double>(m_lastHardwareStepCount);
        state[QStringLiteral("boot_id")] = m_stepBootId;
        state[QStringLiteral("source_ts")] = static_cast<double>(m_lastStepTs);
        state[QStringLiteral("local_day")] = m_lastStepDay;
        root[QStringLiteral("step_state")] = state;
    }

    const QByteArray json = QJsonDocument(root).toJson(QJsonDocument::Compact);
    QSaveFile file(newJournalPath());
    if (!openStateFile(file) ||
        file.write(json) != json.size() || !file.commit()) {
        m_persistenceFault = QStringLiteral("journal_write_failed");
        return false;
    }
    // The journal now owns the data; the next start() replays it.
    m_sampleBuffer.clear();
    m_stepStateDirty = false;
    m_journalBlocked = true;
    return true;
}

void HealthMonitor::ensureFlushTimer()
{
    if (!m_flushTimer->isActive() && m_running && m_settings.enabled) {
        m_flushTimer->start(FLUSH_INTERVAL_MS);
    }
}

QJsonObject HealthMonitor::diagnostics() const
{
    QJsonObject result;
    result[QStringLiteral("enabled")] = m_settings.enabled;
    result[QStringLiteral("profile_heart_rate_allowed")] =
        m_profileHeartRateAllowed;
    result[QStringLiteral("profile_steps_allowed")] = m_profileStepsAllowed;
    result[QStringLiteral("running")] = m_running;
    result[QStringLiteral("workout_active")] = m_workoutActive;
    result[QStringLiteral("hr_sampling_mode")] =
        m_settings.heartRate.samplingMode;
    result[QStringLiteral("step_recovery_cadence_seconds")] =
        STEP_RECOVERY_INTERVAL_MS / 1000;
    result[QStringLiteral("step_recovery_coalesced")] =
        stepRecoveryCoalescedWithHeartRate();
    result[QStringLiteral("hr_still_skips")] = m_stillHeartRateSkipCount;
    result[QStringLiteral("hr_off_wrist_skips")] = m_offWristHeartRateSkipCount;
    result[QStringLiteral("consecutive_no_contact")] =
        m_consecutiveNoContactMisses;
    result[QStringLiteral("steps_since_hr_success")] =
        m_stepsSinceHeartRateSuccess;
    const bool suspendAwareWake =
        m_settings.usesMinuteHeartRateBurst() ||
        (m_settings.heartRate.enabled &&
         m_settings.heartRate.samplingMode ==
             QLatin1String("ten_minute_burst"));
    if (suspendAwareWake) {
        result[QStringLiteral("hr_cadence_seconds")] =
            m_settings.usesMinuteHeartRateBurst()
            ? MINUTE_HR_INTERVAL_MS / 1000
            : (m_healthWakeIntervalMs > 0
                   ? m_healthWakeIntervalMs / 1000
                   : TEN_MINUTE_HR_INTERVAL_MS / 1000);
        result[QStringLiteral("hr_wake_alarm_armed")] = m_minuteHeartRateFd >= 0;
        result[QStringLiteral("hr_wake_delivery_guarded")] =
            m_heartRateWakeDeliveryGuarded;
        result[QStringLiteral("hr_next_deadline_boottime_ms")] =
            m_nextMinuteHeartRateMs;
        result[QStringLiteral("hr_capture_deadline_boottime_ms")] =
            m_minuteHeartRateDeadlineMs;
        result[QStringLiteral("hr_wake_alarm_fault")] = m_minuteHeartRateFault;
        result[QStringLiteral("hr_wake_overdue_ms")] =
            m_lastHeartRateWakeOverdueMs;
    }
    if (m_settings.usesMinuteHeartRateBurst()) {
        result[QStringLiteral("hr_minute_fault")] = m_minuteHeartRateFault;
    }
    result[QStringLiteral("hr_burst_active")] = m_heartRateBurstActive;
    result[QStringLiteral("hr_attempt")] = m_heartRateAttempt + 1;
    result[QStringLiteral("hr_last_attempt_fault")] = m_heartRateLastFault;
    result[QStringLiteral("hr_last_attempt_observation")] =
        heartRateObservationDetails(m_heartRateLastAttemptReading);
    result[QStringLiteral("hr_misses")] = m_heartRateMissCount;
    result[QStringLiteral("hr_duplicates_rejected")] =
        m_heartRateDuplicateCount;
    result[QStringLiteral("last_hr_source_ts_ms")] =
        m_lastHeartRateSourceTs;
    result[QStringLiteral("last_hr_backend_generation")] =
        static_cast<qint64>(m_lastHeartRateBackendGeneration);
    result[QStringLiteral("last_hr_session_marker")] =
        static_cast<qint64>(m_lastHeartRateSessionMarker);
    result[QStringLiteral("last_hr_sequence")] =
        static_cast<qint64>(m_lastHeartRateSequence);
    result[QStringLiteral("last_hr_quality")] = m_lastHeartRateQuality;
    result[QStringLiteral("adaptive_activity_enabled")] =
        adaptiveHealthEnabled();
    result[QStringLiteral("adaptive_hr_active")] =
        m_adaptiveHeartRateActive;
    result[QStringLiteral("adaptive_hr_pending_contact")] =
        m_pendingAdaptiveActivation;
    result[QStringLiteral("adaptive_hr_cadence_seconds")] =
        currentHeartRateCadenceMs() / 1000;
    result[QStringLiteral("activity_state")] =
        ActivityClassifier::stateName(m_lastActivityResult.state);
    result[QStringLiteral("activity_confidence")] =
        m_lastActivityResult.confidence;
    result[QStringLiteral("activity_burst_active")] =
        m_activityBurstActive;
    result[QStringLiteral("activity_fault")] = m_activityFault;
    result[QStringLiteral("activity_lease_id")] =
        m_activityLeaseId;
    QJsonObject motionGate;
    SensorController::MotionGateCapabilities motionGateCapabilities;
    SensorController::MotionGateReading motionGateReading;
    if (m_sensors) {
        motionGateCapabilities = m_sensors->motionGateCapabilities();
        motionGateReading = m_sensors->lastMotionGateReading();
    }
    motionGate[QStringLiteral("capabilities")] =
        motionGateCapabilities.toJson();
    motionGate[QStringLiteral("reading")] =
        motionGateReading.toJson();
    motionGate[QStringLiteral("evaluations")] =
        m_activityBurstCount;
    result[QStringLiteral("activity_motion_gate")] = motionGate;
    result[QStringLiteral("sleep_movement_enabled")] =
        m_settings.activity.sleepMovementEnabled;
    result[QStringLiteral("movement_burst_active")] = m_movementBurstActive;
    result[QStringLiteral("movement_burst_count")] = m_movementBurstCount;
    result[QStringLiteral("movement_fault")] = m_movementFault;
    result[QStringLiteral("wake_count")] = m_wakeCount;
    result[QStringLiteral("skip_when_charging")] =
        m_settings.heartRate.skipWhenCharging;
    if (m_settings.activity.diagnostics) {
        QJsonObject activity =
            ActivityClassifier::toJson(m_lastActivityResult);
        activity[QStringLiteral("accelerometer_probe_ignored")] = true;
        activity[QStringLiteral("motion_gate")] = motionGate;
        activity[QStringLiteral("accelerometer_interval_ms")] =
            m_settings.activity.accelerometerIntervalMs;
        activity[QStringLiteral("burst_duration_ms")] =
            m_settings.activity.burstDurationMs;
        activity[QStringLiteral("burst_count")] =
            m_activityBurstCount;
        activity[QStringLiteral("last_burst_duration_ms")] =
            m_lastActivityBurstDurationMs;
        activity[QStringLiteral("accumulated_ap_wake_ms")] =
            static_cast<double>(m_activityWakeMsTotal);
        activity[QStringLiteral("adaptive_hr_bursts")] =
            m_adaptiveHrBurstCount;
        activity[QStringLiteral("adaptive_hr_ap_wake_ms")] =
            static_cast<double>(m_adaptiveHrWakeMsTotal);
        activity[QStringLiteral("lease_verified")] =
            !m_activityLeaseId.isEmpty() && m_sensorLeases
                ? m_sensorLeases->leaseStateVerified(m_activityLeaseId)
                : false;
        int activeBins = 0;
        int recentSteps = 0;
        stepActivityIsStrong(
            QDateTime::currentMSecsSinceEpoch(),
            &activeBins, &recentSteps);
        activity[QStringLiteral("active_minute_bins")] = activeBins;
        activity[QStringLiteral("recent_ten_minute_steps")] =
            recentSteps;
        int renewalBins = 0;
        activity[QStringLiteral("renewal_minutes_met")] =
            stepActivityRenewable(
                QDateTime::currentMSecsSinceEpoch(), &renewalBins);
        activity[QStringLiteral("renewal_active_bins")] =
            renewalBins;
        activity[QStringLiteral("fresh_step_evidence_seconds")] =
            stepActivityEvidenceFresh(
                QDateTime::currentMSecsSinceEpoch())
                ? m_settings.activity.freshStepEvidenceSeconds
                : 0;
        activity[QStringLiteral("last_step_evidence_age_ms")] =
            m_lastActivityStepEvidenceMs > 0
                ? qMax<qint64>(
                      0, QDateTime::currentMSecsSinceEpoch() -
                          m_lastActivityStepEvidenceMs)
                : -1;
        const qint64 oldestProbeMs =
            QDateTime::currentMSecsSinceEpoch() - 3600000LL;
        int probeCount = 0;
        for (qint64 probeMs : m_activityProbeTimesMs) {
            if (probeMs > oldestProbeMs)
                ++probeCount;
        }
        activity[QStringLiteral("probes_last_hour")] = probeCount;
        activity[QStringLiteral("battery_power_gated")] =
            m_charging ||
            m_batteryLevel < m_settings.activity.lowBatteryPercent;
        activity[QStringLiteral("last_hr_contact")] =
            m_lastHeartRateQuality == 0
                ? QStringLiteral("contact")
                : m_lastHeartRateQuality < 0
                    ? QStringLiteral("unknown")
                    : QStringLiteral("not_contact");
        activity[QStringLiteral("active_hold_ms")] =
            qMax<qint64>(
                0, m_adaptiveActiveUntilMs -
                    QDateTime::currentMSecsSinceEpoch());
        result[QStringLiteral("activity_diagnostics")] = activity;
    }
    result[QStringLiteral("step_lease_id")] = m_stepLeaseId;
    result[QStringLiteral("last_step_counter")] = m_lastStepCount;
    result[QStringLiteral("last_hardware_step_counter")] =
    m_lastHardwareStepCount;
    result[QStringLiteral("step_boot_id")] = m_stepBootId;
    result[QStringLiteral("current_step_boot_id")] =
        m_currentStepBootId;
    if (m_lastHardwareStepCount >= 0)
    result[QStringLiteral("step_counter_offset")] =
        static_cast<double>(m_lastStepCount - m_lastHardwareStepCount);
    result[QStringLiteral("last_step_source_ts_ms")] = m_lastStepTs;
    result[QStringLiteral("last_step_day")] = m_lastStepDay;
    result[QStringLiteral("step_source")] = m_stepSource;
    result[QStringLiteral("step_fault")] = m_stepLastFault;
    result[QStringLiteral("pending_samples")] = m_sampleBuffer.size();
    result[QStringLiteral("step_state_dirty")] = m_stepStateDirty;
    result[QStringLiteral("persistence_fault")] = m_persistenceFault;
    result[QStringLiteral("flush_failures")] = m_flushFailureCount;
    result[QStringLiteral("rejected_samples")] =
        static_cast<double>(m_rejectedSampleCount);
    result[QStringLiteral("settings_watch_active")] =
        !m_settingsWatcher.files().isEmpty() || !m_settingsWatcher.directories().isEmpty();
    result[QStringLiteral("settings_reload_fault")] = m_settingsReloadFault;
    return result;
}

// ─── Settings persistence ───────────────────────────────────────────────────

QString HealthMonitor::settingsPath() const
{
    return QDir(m_configDir).filePath(QStringLiteral("health_settings.json"));
}

static bool readHealthSettings(const QString &path, HealthSettings &settings, QString &fault)
{
    const int fd = ::open(QFile::encodeName(path).constData(),
                          O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        fault = systemError("health settings open", errno);
        return false;
    }
    // Validate the opened object so a replaced file cannot block on a FIFO.
    struct stat status{};
    if (::fstat(fd, &status) != 0 || !S_ISREG(status.st_mode)) {
        ::close(fd);
        fault = QStringLiteral("health settings must be a regular file");
        return false;
    }
    QFile file(path);
    if (!file.open(fd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle)) {
        ::close(fd);
        fault = file.errorString();
        return false;
    }
    const QByteArray json = file.read(MAX_HEALTH_SETTINGS_BYTES + 1);
    if (file.error() != QFileDevice::NoError) {
        fault = file.errorString();
        return false;
    }
    return HealthSettings::parseJson(json, settings, fault);
}

void HealthMonitor::loadSettings()
{
    const QFileInfo file(settingsPath());
    if (!file.exists() && !file.isSymLink())
        return;
    if (!readHealthSettings(settingsPath(), m_userSettings, m_settingsReloadFault)) {
        m_userSettings.enabled = false;
        qWarning() << "HealthMonitor: Ignoring invalid health settings:" << m_settingsReloadFault;
    }
    m_settings = withProfilePolicy(m_userSettings);
    if (m_store)
        m_store->setRetentionDays(m_settings.retentionDays);
    configureActivityClassifier();
}

void HealthMonitor::configureActivityClassifier()
{
    ActivityClassifier::Policy policy;
    const int expectedSamples = qMax(
        2,
        m_settings.activity.burstDurationMs /
            m_settings.activity.accelerometerIntervalMs);
    policy.minimumSamples = qMax(4, expectedSamples / 2);
    policy.minimumActiveStreak =
        m_settings.activity.minimumActiveStreak;
    policy.activeRatio = m_settings.activity.activeRatio;
    policy.quietRatio = m_settings.activity.quietRatio;
    policy.activeDeviationMg =
        m_settings.activity.activeDeviationMg;
    policy.quietDeviationMg =
        m_settings.activity.quietDeviationMg;
    m_activityClassifier.setPolicy(policy);

    // The sleep-movement burst is much shorter, so it needs its own
    // (smaller) minimum-sample expectation; the deviation/ratio thresholds
    // are shared since both read the same hardware.
    ActivityClassifier::Policy movementPolicy = policy;
    const int expectedMovementSamples = qMax(
        2,
        m_settings.activity.movementBurstDurationMs /
            m_settings.activity.accelerometerIntervalMs);
    movementPolicy.minimumSamples = qMax(2, expectedMovementSamples / 2);
    movementPolicy.minimumActiveStreak =
        qMax(1, m_settings.activity.minimumActiveStreak / 2);
    m_movementClassifier.setPolicy(movementPolicy);
}

void HealthMonitor::refreshSettingsWatch()
{
    const QString path = settingsPath();
    const QFileInfo file(path);
    if (file.isFile() && !file.isSymLink()) {
        // Atomic replacement removes the old inode's watch.
        if (m_settingsWatcher.files().contains(path) || m_settingsWatcher.addPath(path)) {
            if (m_settingsWatcher.directories().contains(m_configDir))
                m_settingsWatcher.removePath(m_configDir);
            return;
        }
    }
    if (!m_settingsWatcher.directories().contains(m_configDir) &&
        !m_settingsWatcher.addPath(m_configDir)) {
        m_settingsReloadFault = QStringLiteral("could not watch health settings");
        qWarning() << "HealthMonitor:" << m_settingsReloadFault;
    }
}

void HealthMonitor::reloadSettings()
{
    if (!m_running)
        return;
    refreshSettingsWatch();
    HealthSettings next = m_userSettings;
    QString fault;
    if (readHealthSettings(settingsPath(), next, fault)) {
        m_settingsReloadFault.clear();
        applySettings(next);
    } else {
        m_settingsReloadFault = fault;
        qWarning() << "HealthMonitor: Keeping active health settings:" << fault;
    }
}
