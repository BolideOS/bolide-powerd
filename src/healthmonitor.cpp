#include "healthmonitor.h"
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
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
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
    return obj;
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
    if (c.samplingMode == QLatin1String("ten_minute_burst"))
        c.cadenceSeconds = 600;
    return c;
}

QJsonObject HealthSettings::toJson() const
{
    QJsonObject obj;
    obj[QLatin1String("enabled")] = enabled;
    for (const auto &metric : metricSettings)
        obj[QLatin1String(metric.name)] = metricConfigToJson(this->*metric.field);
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
    QStringList fields{QStringLiteral("enabled"), QStringLiteral("retention_days")};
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
                it.key() != QLatin1String("cadence_seconds")) {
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
            !(burst && cadence.toInt(-1) == 600)) {
            return reject(name + QStringLiteral(".cadence_seconds does not match the mode"));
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

// Flush buffer to DB every 5 minutes (or on screen wake)
static constexpr int FLUSH_INTERVAL_MS = 5 * 60 * 1000;
static constexpr int STEP_SAMPLE_INTERVAL_MS = 5 * 60 * 1000;
static constexpr int STEP_WAKE_READ_DELAY_MS = 1000;
static constexpr int TEN_MINUTE_HR_INTERVAL_MS = 10 * 60 * 1000;
static constexpr int MINUTE_HR_INTERVAL_MS = 60 * 1000;
static constexpr int MINUTE_HR_CAPTURE_MS = 30 * 1000;
static constexpr int MINUTE_HR_WAKE_TIMEOUT_MS = MINUTE_HR_CAPTURE_MS + 2 * 1000;
static constexpr int MINUTE_HR_LEASE_TTL_MS = MINUTE_HR_CAPTURE_MS + 5 * 1000;
static constexpr char MINUTE_HR_WAKE_LOCK[] = "bolide_hr_minute";
static constexpr int HR_BURST_POLL_INTERVAL_MS = 1000;
static constexpr int HR_BURST_ATTEMPT_MS = 45 * 1000;
static constexpr int HR_BURST_RETRY_DELAY_MS = 15 * 1000;
static constexpr int HR_LEASE_TTL_MS = 60 * 1000;
static constexpr int STEP_LEASE_TTL_MS = 10 * 60 * 1000;

static qint64 bootTimeMs()
{
    timespec now{};
    if (::clock_gettime(CLOCK_BOOTTIME, &now) != 0)
        return -1;
    return static_cast<qint64>(now.tv_sec) * 1000 + now.tv_nsec / 1000000;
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
    , m_configDir(configDir)
    , m_sampleTimer(new QTimer(this))
    , m_stepTimer(new QTimer(this))
    , m_stepWakeTimer(new QTimer(this))
    , m_flushTimer(new QTimer(this))
    , m_heartRatePollTimer(new QTimer(this))
    , m_heartRateRetryTimer(new QTimer(this))
    , m_screenOn(true)
    , m_workoutActive(false)
    , m_running(false)
    , m_lastStepCount(-1)
    , m_lastStepTs(0)
    , m_stepSource(QStringLiteral("stepcountersensor"))
    , m_stepStateDirty(false)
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

    connect(m_sampleTimer, &QTimer::timeout, this, &HealthMonitor::onSampleTimer);
    connect(m_stepTimer, &QTimer::timeout, this, &HealthMonitor::onStepTimer);
    connect(m_stepWakeTimer, &QTimer::timeout, this, [this]() {
        onStepTimer();
        if (m_stepStateDirty)
            flushBuffer();
    });
    connect(m_flushTimer, &QTimer::timeout, this, &HealthMonitor::onFlushTimer);
    connect(m_heartRatePollTimer, &QTimer::timeout, this, &HealthMonitor::onHeartRatePoll);
    connect(m_heartRateRetryTimer, &QTimer::timeout, this, &HealthMonitor::onHeartRateRetry);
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
        connect(m_sensors, &SensorController::backendChanged, this,
                [this](const QString &) {
            if (!m_running || !m_settings.enabled ||
                !m_settings.steps.enabled || !m_sensors->isReady() ||
                m_stepTimer->isActive()) {
                return;
            }
            if (ensureStepLease())
                m_stepTimer->start(STEP_SAMPLE_INTERVAL_MS);
        }, Qt::QueuedConnection);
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

    loadStepCounterState();
    m_store->pruneOlderThan(m_settings.retentionDays);
    m_store->close();

    // Flush timer is NOT started here — it starts on-demand when the
    // sample buffer first becomes non-empty (see ensureFlushTimer()).
    // This avoids a 5-minute wakeup cycle when there is nothing to flush.

    // Start sampling based on effective config
    scheduleSampling();
}

void HealthMonitor::stop()
{
    if (!m_running) return;
    m_running = false;
    m_settingsReloadTimer.stop();
    const QStringList paths = m_settingsWatcher.files() + m_settingsWatcher.directories();
    if (!paths.isEmpty())
        m_settingsWatcher.removePaths(paths);

    qInfo() << "HealthMonitor: Stopping";

    stopSampling();
    m_flushTimer->stop();

    // Flush any remaining buffered samples
    flushBuffer();
}

bool HealthMonitor::setSettings(const HealthSettings &settings)
{
    const QString path = settingsPath();
    const QFileInfo target(path);
    QSaveFile file(path);
    const QByteArray json = QJsonDocument(settings.toJson()).toJson(QJsonDocument::Compact);
    if (target.isSymLink() || (target.exists() && !target.isFile()) ||
        !file.open(QIODevice::WriteOnly) ||
        file.write(json) != json.size() || !file.commit()) {
        qWarning() << "HealthMonitor: Could not atomically save health settings";
        return false;
    }
    m_settingsReloadFault.clear();
    applySettings(settings);
    return true;
}

void HealthMonitor::applySettings(const HealthSettings &settings)
{
    if (m_settings.toJson() == settings.toJson())
        return;
    const bool wasEnabled = m_settings.enabled;
    const bool heartRateChanged = metricConfigToJson(m_settings.heartRate) !=
            metricConfigToJson(settings.heartRate) ||
        metricConfigToJson(m_settings.hrv) != metricConfigToJson(settings.hrv);
    const bool stepsChanged = m_settings.steps.enabled != settings.steps.enabled;
    const bool spo2Changed = metricConfigToJson(m_settings.spo2) !=
        metricConfigToJson(settings.spo2);
    m_settings = settings;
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
            if (heartRateChanged) {
                stopHeartRateSampling();
                scheduleHeartRateSampling();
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
            intervalMs = TEN_MINUTE_HR_INTERVAL_MS;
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
    if (m_settings.enabled && m_settings.steps.enabled && !m_stepTimer->isActive()) {
        if (ensureStepLease()) {
            m_stepTimer->start(STEP_SAMPLE_INTERVAL_MS);
            qInfo() << "HealthMonitor: Hardware step counter sampled every"
                    << (STEP_SAMPLE_INTERVAL_MS / 1000) << "seconds";
        } else {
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
        }
    }
}

void HealthMonitor::stopSampling()
{
    stopHeartRateSampling();
    stopStepSampling();
}

void HealthMonitor::stopHeartRateSampling()
{
    stopMinuteHeartRateAlarm();
    m_sampleTimer->stop();
    m_heartRatePollTimer->stop();
    m_heartRateRetryTimer->stop();
    m_heartRateBurstActive = false;

    if (m_sensorLeases && !m_heartRateLeaseId.isEmpty())
        m_sensorLeases->releaseLease(m_heartRateLeaseId);
    m_heartRateLeaseId.clear();
    releaseMinuteHeartRateWake();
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

    if (m_settings.heartRate.enabled &&
        m_settings.heartRate.samplingMode ==
            QLatin1String("ten_minute_burst")) {
        startHeartRateBurst();
    } else if (m_settings.heartRate.enabled || m_settings.hrv.enabled) {
        collectHeartRateSample();
    }
}

void HealthMonitor::onStepTimer()
{
    if (m_settings.enabled && m_settings.steps.enabled)
        collectStepSample();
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
        return;
    }
    m_heartRateBurstActive = true;
    beginHeartRateAttempt();
}

void HealthMonitor::beginHeartRateAttempt()
{
    if (!m_heartRateBurstActive)
        return;

    m_heartRateAttemptStartedMs = QDateTime::currentMSecsSinceEpoch();
    m_heartRateLastFault.clear();
    const bool minute = m_settings.usesMinuteHeartRateBurst();
    m_heartRateLeaseId = m_sensorLeases->acquireLease(
        QStringLiteral("bolide-powerd-health"),
        minute ? QStringLiteral("daily-1m-hr-burst")
               : QStringLiteral("daily-10m-hr-burst"),
        QStringLiteral("heart_rate"),
        HR_BURST_POLL_INTERVAL_MS,
        minute ? MINUTE_HR_LEASE_TTL_MS : HR_LEASE_TTL_MS);

    if (m_heartRateLeaseId.isEmpty()) {
        m_heartRateBurstActive = false;
        recordHeartRateMiss(QStringLiteral("sensor_unavailable"));
        return;
    }

    QJsonObject details;
    details[QStringLiteral("attempt")] = m_heartRateAttempt + 1;
    details[QStringLiteral("lease_id")] = m_heartRateLeaseId;
    m_sensorLeases->recordAudit(
        QStringLiteral("hr_burst_started"), QStringLiteral("heart_rate"), details);
    if (!minute)
        m_heartRatePollTimer->start(HR_BURST_POLL_INTERVAL_MS);
}

void HealthMonitor::startMinuteHeartRateAlarm()
{
    if (m_minuteHeartRateFd >= 0)
        return;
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
    m_minuteHeartRateNotifier = new QSocketNotifier(
        m_minuteHeartRateFd, QSocketNotifier::Read, this);
    connect(m_minuteHeartRateNotifier, &QSocketNotifier::activated,
            this, &HealthMonitor::onMinuteHeartRateAlarm);
    m_nextMinuteHeartRateMs = now + MINUTE_HR_INTERVAL_MS;
    armMinuteHeartRateAlarm(m_nextMinuteHeartRateMs);
}

void HealthMonitor::stopMinuteHeartRateAlarm()
{
    if (m_minuteHeartRateNotifier) {
        m_minuteHeartRateNotifier->setEnabled(false);
        m_minuteHeartRateNotifier->deleteLater();
        m_minuteHeartRateNotifier = nullptr;
    }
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
    qWarning() << "HealthMonitor: One-minute HR unavailable:" << fault;
    stopMinuteHeartRateAlarm();
    if (m_heartRateBurstActive)
        finishHeartRateAttempt(false, QStringLiteral("wake_alarm_unavailable"));
    else
        releaseMinuteHeartRateWake();
}

bool HealthMonitor::acquireMinuteHeartRateWake()
{
    // The sensor's data events need not wake the AP. Bound this hold in the
    // kernel as well, so daemon failure cannot leave suspend inhibited.
    QFile file(m_wakeLockDirectory + QStringLiteral("/wake_lock"));
    const QByteArray command = QByteArray(MINUTE_HR_WAKE_LOCK) + ' ' +
        QByteArray::number(MINUTE_HR_WAKE_TIMEOUT_MS * 1000000LL);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Unbuffered |
                   QIODevice::ExistingOnly) ||
        file.write(command) != command.size()) {
        failMinuteHeartRateAlarm(QStringLiteral("wake_lock: ") + file.errorString());
        return false;
    }
    m_minuteHeartRateWakeHeld = true;
    return true;
}

void HealthMonitor::releaseMinuteHeartRateWake()
{
    if (!m_minuteHeartRateWakeHeld)
        return;
    m_minuteHeartRateWakeHeld = false;
    QFile file(m_wakeLockDirectory + QStringLiteral("/wake_unlock"));
    const QByteArray name(MINUTE_HR_WAKE_LOCK);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Unbuffered |
                   QIODevice::ExistingOnly) ||
        file.write(name) != name.size()) {
        m_minuteHeartRateFault = QStringLiteral("wake_unlock: ") + file.errorString();
        qWarning() << "HealthMonitor: HR wake lock will expire in the kernel:"
                   << m_minuteHeartRateFault;
    }
}

void HealthMonitor::onMinuteHeartRateAlarm()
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

    if (m_heartRateBurstActive) {
        finishHeartRateAttempt(false, m_heartRateLastFault.isEmpty()
            ? QStringLiteral("timeout") : m_heartRateLastFault);
        return;
    }

    const qint64 now = bootTimeMs();
    if (now < 0) {
        failMinuteHeartRateAlarm(systemError("CLOCK_BOOTTIME", errno));
        return;
    }
    // Start from this wake, not from any earlier windows lost to suspend.
    m_nextMinuteHeartRateMs = now + MINUTE_HR_INTERVAL_MS;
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
        if (m_minuteHeartRateFd < 0 || !acquireMinuteHeartRateWake())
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
    releaseMinuteHeartRateWake();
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
    if (reading.source == QLatin1String("sensorfw") &&
        reading.timestampOrigin == QLatin1String("sensorfw_signal_observation") &&
        reading.observedAtMs >= m_heartRateAttemptStartedMs &&
        reading.quality == 0 && reading.value > 0 &&
        m_sensorLeases->hasLease(m_heartRateLeaseId) &&
        acceptHeartRateReading(reading)) {
        finishHeartRateAttempt(true, QString());
    } else if (!reading.fault.isEmpty()) {
        m_heartRateLastFault = reading.fault;
    }
}

void HealthMonitor::collectStepSample()
{
    if (!ensureStepLease() || !m_sensors)
        return;

    const SensorController::SensorReading reading =
        m_sensors->lastStepCountReading();
    if (!reading.valid) {
        const QString fault = reading.fault.isEmpty()
            ? QStringLiteral("no_data") : reading.fault;
        if (fault != m_stepLastFault) {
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

    m_stepLastFault.clear();
    if (!reading.fresh && steps == m_lastStepCount && today == m_lastStepDay)
        return;

    if (m_lastStepCount >= 0 && steps < m_lastStepCount) {
        HealthStore::Sample reset;
        reset.ts = now;
        reset.metric = QStringLiteral("steps_reset");
        reset.value = 0;
        reset.quality = 2;
        reset.source = reading.source;
        reset.sourceTs = now;
        reset.metadata[QStringLiteral("previous_counter")] =
            static_cast<double>(m_lastStepCount);
        reset.metadata[QStringLiteral("new_counter")] = static_cast<double>(steps);
        reset.metadata[QStringLiteral("local_day")] = today;
        m_sampleBuffer.append(reset);
    } else if (m_lastStepCount >= 0 && steps > m_lastStepCount) {
        HealthStore::Sample sample;
        sample.ts = now;
        sample.metric = QStringLiteral("steps");
        sample.value = static_cast<double>(steps - m_lastStepCount);
        sample.quality = reading.quality;
        sample.source = reading.source;
        sample.sourceTs = now;
        sample.metadata[QStringLiteral("absolute_counter")] =
            static_cast<double>(steps);
        sample.metadata[QStringLiteral("previous_counter")] =
            static_cast<double>(m_lastStepCount);
        sample.metadata[QStringLiteral("timestamp_origin")] =
            reading.timestampOrigin;
        sample.metadata[QStringLiteral("local_day")] = today;
        m_sampleBuffer.append(sample);
        emit healthDataUpdated(QStringLiteral("steps"));
    }

    m_lastStepCount = steps;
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
        details[QStringLiteral("counter")] = static_cast<double>(steps);
        m_sensorLeases->recordAudit(
            QStringLiteral("step_sample_accepted"),
            QStringLiteral("step_count"), details);
    }
    ensureFlushTimer();
}

void HealthMonitor::onHeartRatePoll()
{
    if (!m_heartRateBurstActive || !m_sensors)
        return;

    const SensorController::SensorReading reading =
        m_sensors->lastHeartRateReading();
    if (acceptHeartRateReading(reading)) {
        finishHeartRateAttempt(true, QString());
        return;
    }

    if (!reading.fault.isEmpty())
        m_heartRateLastFault = reading.fault;
    else if (reading.valid)
        m_heartRateLastFault = QStringLiteral("stale_or_duplicate");

    if (QDateTime::currentMSecsSinceEpoch() - m_heartRateAttemptStartedMs >=
        HR_BURST_ATTEMPT_MS) {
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
    const bool minute = m_settings.usesMinuteHeartRateBurst();
    m_minuteHeartRateDeadlineMs = 0;
    bool sensorReleased = true;
    if (m_sensorLeases && !m_heartRateLeaseId.isEmpty())
        sensorReleased =
            m_sensorLeases->releaseLease(m_heartRateLeaseId);
    m_heartRateLeaseId.clear();

    QJsonObject details;
    details[QStringLiteral("attempt")] = m_heartRateAttempt + 1;
    details[QStringLiteral("success")] = success;
    details[QStringLiteral("sensor_released")] = sensorReleased;
    if (!reason.isEmpty())
        details[QStringLiteral("reason")] = reason;

    if (!success && !minute && m_heartRateAttempt == 0) {
        m_heartRateAttempt = 1;
        if (m_sensorLeases)
            m_sensorLeases->recordAudit(
                QStringLiteral("hr_burst_retry"),
                QStringLiteral("heart_rate"), details);
        m_heartRateRetryTimer->start(HR_BURST_RETRY_DELAY_MS);
        return;
    }

    m_heartRateBurstActive = false;
    const QString event = !success ? QStringLiteral("hr_burst_missed")
        : sensorReleased ? QStringLiteral("hr_burst_complete")
                         : QStringLiteral("hr_burst_stop_pending");
    if (m_sensorLeases)
        m_sensorLeases->recordAudit(event, QStringLiteral("heart_rate"), details);
    if (!success)
        recordHeartRateMiss(reason);
    if (minute && m_minuteHeartRateFd >= 0) {
        const qint64 now = bootTimeMs();
        if (now < 0) {
            failMinuteHeartRateAlarm(systemError("CLOCK_BOOTTIME", errno));
            return;
        }
        // Keep the normal minute boundary unless delivery was late enough
        // to eat the off time between attempts.
        m_nextMinuteHeartRateMs = qMax(
            m_nextMinuteHeartRateMs,
            now + MINUTE_HR_INTERVAL_MS - MINUTE_HR_CAPTURE_MS);
        armMinuteHeartRateAlarm(m_nextMinuteHeartRateMs);
    }
    if (minute)
        releaseMinuteHeartRateWake();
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
    sample.metadata[QStringLiteral("cadence_ms")] =
        m_settings.usesMinuteHeartRateBurst() ? MINUTE_HR_INTERVAL_MS
                                              : TEN_MINUTE_HR_INTERVAL_MS;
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
        STEP_SAMPLE_INTERVAL_MS,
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
    m_lastStepTs = state.sourceTs;
    m_lastStepDay = state.localDay;
}

// ─── Flush ──────────────────────────────────────────────────────────────────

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

void HealthMonitor::flushBuffer()
{
    if (m_sampleBuffer.isEmpty() && !m_stepStateDirty) {
        // Nothing to write — stop the flush timer so it doesn't wake CPU
        m_flushTimer->stop();
        return;
    }

    if (!m_store->isOpen()) {
        m_store->open();
    }

    bool committed = false;
    if (m_stepStateDirty) {
        HealthStore::StepCounterState state;
        state.valid = m_lastStepCount >= 0;
        state.source = QStringLiteral("stepcountersensor");
        state.counter = m_lastStepCount;
        state.sourceTs = m_lastStepTs;
        state.localDay = m_lastStepDay;
        state.updatedAt = QDateTime::currentMSecsSinceEpoch();
        committed = state.valid &&
            m_store->writeSamplesAndStepState(m_sampleBuffer, state);
        if (!committed) {
            qWarning() << "HealthMonitor: atomic step flush failed; retaining buffer";
            return;
        }
        m_stepStateDirty = false;
    } else {
        committed = !m_sampleBuffer.isEmpty()
            && m_store->writeSamples(m_sampleBuffer);
        if (!committed) {
            qWarning() << "HealthMonitor: sample flush failed; retaining buffer";
            return;
        }
    }

    m_sampleBuffer.clear();

    // Buffer is now empty — stop flush timer until new samples arrive
    m_flushTimer->stop();

    // Close DB to release file handles and allow full CPU suspend
    // DB will be re-opened on next flush or query
    m_store->close();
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
    result[QStringLiteral("running")] = m_running;
    result[QStringLiteral("workout_active")] = m_workoutActive;
    result[QStringLiteral("hr_sampling_mode")] =
        m_settings.heartRate.samplingMode;
    if (m_settings.usesMinuteHeartRateBurst()) {
        result[QStringLiteral("hr_cadence_seconds")] = MINUTE_HR_INTERVAL_MS / 1000;
        result[QStringLiteral("hr_wake_alarm_armed")] = m_minuteHeartRateFd >= 0;
        result[QStringLiteral("hr_minute_fault")] = m_minuteHeartRateFault;
    }
    result[QStringLiteral("hr_burst_active")] = m_heartRateBurstActive;
    result[QStringLiteral("hr_attempt")] = m_heartRateAttempt + 1;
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
    result[QStringLiteral("step_lease_id")] = m_stepLeaseId;
    result[QStringLiteral("last_step_counter")] = m_lastStepCount;
    result[QStringLiteral("last_step_source_ts_ms")] = m_lastStepTs;
    result[QStringLiteral("last_step_day")] = m_lastStepDay;
    result[QStringLiteral("step_source")] = m_stepSource;
    result[QStringLiteral("step_fault")] = m_stepLastFault;
    result[QStringLiteral("pending_samples")] = m_sampleBuffer.size();
    result[QStringLiteral("step_state_dirty")] = m_stepStateDirty;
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
    if (!readHealthSettings(settingsPath(), m_settings, m_settingsReloadFault)) {
        m_settings.enabled = false;
        qWarning() << "HealthMonitor: Ignoring invalid health settings:" << m_settingsReloadFault;
    }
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
    HealthSettings next = m_settings;
    QString fault;
    if (readHealthSettings(settingsPath(), next, fault)) {
        m_settingsReloadFault.clear();
        applySettings(next);
    } else {
        m_settingsReloadFault = fault;
        qWarning() << "HealthMonitor: Keeping active health settings:" << fault;
    }
}
