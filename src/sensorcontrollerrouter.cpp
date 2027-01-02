#include "sensorcontrollerrouter.h"

#include "sensorfwbackend.h"

#include <QDebug>
#include <utility>

namespace {

const int kBackendRetryMs = 30000;
const int kTiltRetryMs = 10000;

} // namespace

SensorControllerRouter::SensorControllerRouter(
    SubsystemController *subsystems, QObject *parent)
    : SensorControllerRouter(
          subsystems,
          [](QObject *backendParent) -> SensorController * {
              auto *backend = new SensorFwBackend(backendParent);
              backend->setWakeLockDirectory(QStringLiteral("/sys/power"));
              return backend;
          },
          2000, parent)
{
}

SensorControllerRouter::SensorControllerRouter(
    SubsystemController *subsystems, BackendFactory backendFactory,
    int discoveryTimeoutMs, QObject *parent)
    : SensorController(parent)
    , m_subsystems(subsystems)
    , m_backendFactory(std::move(backendFactory))
    , m_pendingBackend(nullptr)
    , m_activeBackend(nullptr)
    , m_discoveryTimeoutMs(qMax(0, discoveryTimeoutMs))
{
    m_retryTimer.setSingleShot(true);
    m_retryTimer.setInterval(kBackendRetryMs);
    connect(&m_retryTimer, &QTimer::timeout, this, [this] {
        if (!m_subsystems ||
            m_subsystems->isActive(QStringLiteral("sensors"))) {
            activateSensorFw();
        }
    });
    m_tiltRetryTimer.setObjectName(QStringLiteral("tiltRetry"));
    m_tiltRetryTimer.setSingleShot(true);
    m_tiltRetryTimer.setInterval(kTiltRetryMs);
    connect(&m_tiltRetryTimer, &QTimer::timeout,
            this, [this] { setWristTilt(m_wristTilt); });
    if (m_subsystems) {
        connect(m_subsystems, &SubsystemController::subsystemStateChanged,
                this, &SensorControllerRouter::onSubsystemStateChanged);
        if (m_subsystems->isActive(QStringLiteral("sensors")))
            activateSensorFw();
    }
}

SensorControllerRouter::~SensorControllerRouter() = default;

bool SensorControllerRouter::activateSensorFw()
{
    if (m_activeBackend)
        return true;
    if (m_pendingBackend)
        return finishPendingSensorBackend();
    if (!m_backendFactory)
        return false;

    SensorController *candidate = m_backendFactory(this);
    if (!candidate) {
        qWarning() << "SensorControllerRouter: backend factory returned null";
        return false;
    }
    m_pendingBackend = candidate;
    connect(candidate, &SensorController::discoveryFinished,
            this, &SensorControllerRouter::onSensorDiscoveryFinished);
    connect(candidate, &SensorController::heartRateReadingAvailable, this,
            [this, candidate](const SensorReading &reading) {
        if (candidate == m_activeBackend)
            emit heartRateReadingAvailable(reading);
    });
    connect(candidate, &SensorController::stepCountReadingAvailable, this,
            [this, candidate](const SensorReading &reading) {
        if (candidate == m_activeBackend)
            emit stepCountReadingAvailable(reading);
    });
    connect(candidate, &SensorController::accelerometerReadingAvailable, this,
            [this, candidate](const SensorReading &reading) {
        if (candidate == m_activeBackend)
            emit accelerometerReadingAvailable(reading);
    });
    connect(candidate, &SensorController::gpsReadingAvailable, this,
            [this, candidate](const SensorReading &reading) {
        if (candidate == m_activeBackend)
            emit gpsReadingAvailable(reading);
    });
    connect(candidate, &SensorController::wristTilted, this,
            [this, candidate] {
        if (candidate == m_activeBackend)
            emit wristTilted();
    });
    connect(candidate, &SensorController::backendChanged, this,
            [this, candidate](const QString &) {
        if (candidate != m_activeBackend &&
            candidate != m_pendingBackend) {
            return;
        }
        if (!candidate->isReady()) {
            if (m_activeBackend == candidate) {
                m_activeBackend = nullptr;
                m_pendingBackend = candidate;
                qWarning()
                    << "SensorControllerRouter: SensorFW backend generation ended";
                emit backendChanged(backendName());
            }
            return;
        }
        if (m_pendingBackend == candidate)
            finishPendingSensorBackend();
    });

    if (m_pendingBackend != candidate)
        return m_activeBackend == candidate;
    return finishPendingSensorBackend();
}

bool SensorControllerRouter::finishPendingSensorBackend()
{
    if (!m_pendingBackend || !m_pendingBackend->discoveryComplete())
        return false;

    SensorController *candidate = m_pendingBackend;
    m_pendingBackend = nullptr;
    if (!candidate->isReady()) {
        candidate->deleteLater();
        qWarning() << "SensorControllerRouter: sensors subsystem active but"
                   << "SensorFW discovery failed";
        m_retryTimer.start();
        return false;
    }

    // A backend generation must not inherit active state from before this
    // controller was constructed. Only replay validated config afterwards.
    const SensorConfig quiescentConfig;
    if (!candidate->applyConfig(quiescentConfig)) {
        candidate->deleteLater();
        qWarning() << "SensorControllerRouter: failed to clear pre-existing"
                   << "sensor backend state";
        m_retryTimer.start();
        return false;
    }
    // One setting this device can't honour, such as HRV, must not cost the
    // steps and heart rate that every other client depends on.
    if (!candidate->applyConfig(m_currentConfig)) {
        qWarning() << "SensorControllerRouter: some sensor settings could not"
                   << "be replayed";
    }
    m_retryTimer.stop();
    if (m_activeBackend)
        m_activeBackend->deleteLater();
    m_activeBackend = candidate;
    if (m_wristTilt)
        setWristTilt(true);
    qInfo() << "SensorControllerRouter: using SensorFW backend";
    emit backendChanged(backendName());
    return true;
}

void SensorControllerRouter::deactivateSensorBackend()
{
    m_retryTimer.stop();
    if (m_pendingBackend) {
        m_pendingBackend->deleteLater();
        m_pendingBackend = nullptr;
    }
    if (!m_activeBackend)
        return;
    m_activeBackend->deleteLater();
    m_activeBackend = nullptr;
    qInfo() << "SensorControllerRouter: sensor backend unavailable";
    emit backendChanged(backendName());
}

void SensorControllerRouter::onSubsystemStateChanged(
    const QString &subsystem, const QString &state, const QString &)
{
    if (subsystem != QLatin1String("sensors"))
        return;
    if (state == QLatin1String("active")) {
        activateSensorFw();
    } else if (state == QLatin1String("inactive") ||
               state == QLatin1String("faulted") ||
               state == QLatin1String("degraded")) {
        deactivateSensorBackend();
    }
}

void SensorControllerRouter::onSensorDiscoveryFinished(bool)
{
    if (!m_subsystems ||
        m_subsystems->isActive(QStringLiteral("sensors"))) {
        finishPendingSensorBackend();
    } else {
        deactivateSensorBackend();
    }
}

bool SensorControllerRouter::applyConfig(const SensorConfig &config,
                                         const QSet<QString> &leasedSensors)
{
    m_currentConfig = config;
    if (m_activeBackend)
        return m_activeBackend->applyConfig(config, leasedSensors);
    return config.accelerometer == SensorMode::Off &&
        config.gyroscope == SensorMode::Off &&
        config.heart_rate == SensorMode::Off &&
        config.hrv == HrvMode::Off &&
        config.spo2 == Spo2Mode::Off &&
        config.barometer == BaroMode::Off &&
        config.compass == CompassMode::Off &&
        config.ambient_light == AmbientLightMode::Off &&
        config.gps == GpsMode::Off;
}

bool SensorControllerRouter::setSensorMode(
    const QString &sensorName, const QString &mode)
{
    return m_activeBackend
        ? m_activeBackend->setSensorMode(sensorName, mode) : false;
}

SensorConfig SensorControllerRouter::currentConfig() const
{
    return m_currentConfig;
}

bool SensorControllerRouter::isAvailable(const QString &sensorName) const
{
    return m_activeBackend
        && m_activeBackend->isAvailable(sensorName);
}

QStringList SensorControllerRouter::availableSensors() const
{
    return m_activeBackend ? m_activeBackend->availableSensors()
                           : QStringList();
}

SensorController::MotionGateCapabilities
SensorControllerRouter::motionGateCapabilities() const
{
    if (m_activeBackend)
        return m_activeBackend->motionGateCapabilities();
    MotionGateCapabilities capabilities;
    capabilities.fault = QStringLiteral("backend_not_ready");
    return capabilities;
}

SensorController::MotionGateReading
SensorControllerRouter::lastMotionGateReading() const
{
    if (m_activeBackend)
        return m_activeBackend->lastMotionGateReading();
    MotionGateReading reading;
    reading.fault = QStringLiteral("backend_not_ready");
    return reading;
}

bool SensorControllerRouter::isReady() const
{
    return m_activeBackend && m_activeBackend->isReady();
}

QString SensorControllerRouter::backendName() const
{
    return m_activeBackend
        ? m_activeBackend->backendName()
        : QStringLiteral("backend_not_ready");
}

bool SensorControllerRouter::setSensorInterval(
    const QString &sensorName, int intervalMs)
{
    return m_activeBackend
        ? m_activeBackend->setSensorInterval(sensorName, intervalMs) : false;
}

int SensorControllerRouter::appliedIntervalMs(const QString &sensorName) const
{
    return m_activeBackend
        ? m_activeBackend->appliedIntervalMs(sensorName) : 0;
}

bool SensorControllerRouter::setWristTilt(bool enabled)
{
    m_wristTilt = enabled;
    m_tiltRetryTimer.stop();
    if (!m_activeBackend)
        return !enabled;
    if (m_activeBackend->setWristTilt(enabled))
        return true;
    // A SensorFW that just restarted can take half a minute to answer.
    if (enabled)
        m_tiltRetryTimer.start();
    return false;
}

int SensorControllerRouter::lastHeartRate() const
{
    return m_activeBackend ? m_activeBackend->lastHeartRate() : -1;
}

qint64 SensorControllerRouter::lastStepCount() const
{
    return m_activeBackend ? m_activeBackend->lastStepCount() : -1;
}

SensorController::SensorReading
SensorControllerRouter::lastHeartRateReading() const
{
    if (m_activeBackend)
        return m_activeBackend->lastHeartRateReading();
    SensorReading reading;
    reading.source = backendName();
    reading.fault = QStringLiteral("backend_not_ready");
    return reading;
}

SensorController::SensorReading
SensorControllerRouter::lastStepCountReading() const
{
    if (m_activeBackend)
        return m_activeBackend->lastStepCountReading();
    SensorReading reading;
    reading.source = backendName();
    reading.fault = QStringLiteral("backend_not_ready");
    return reading;
}

SensorController::SensorReading
SensorControllerRouter::lastAccelerometerReading() const
{
    if (m_activeBackend)
        return m_activeBackend->lastAccelerometerReading();
    SensorReading reading;
    reading.source = backendName();
    reading.fault = QStringLiteral("backend_not_ready");
    return reading;
}

SensorController::SensorReading
SensorControllerRouter::lastGpsReading() const
{
    if (m_activeBackend)
        return m_activeBackend->lastGpsReading();
    SensorReading reading;
    reading.source = backendName();
    reading.fault = QStringLiteral("backend_not_ready");
    return reading;
}

SensorController::SensorReading
SensorControllerRouter::lastBarometerReading() const
{
    if (m_activeBackend)
        return m_activeBackend->lastBarometerReading();
    SensorReading reading;
    reading.source = backendName();
    reading.fault = QStringLiteral("backend_not_ready");
    return reading;
}
