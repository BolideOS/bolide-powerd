#include "sensorfwbackend.h"
#include <QDBusReply>
#include <QDBusPendingCall>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusArgument>
#include <QDBusError>
#include <QDBusVariant>
#include <QDBusMetaType>
#include <QCoreApplication>
#include <QDateTime>
#include <QElapsedTimer>
#include <QLocalSocket>
#include <QTime>
#include <QDebug>
#include <cmath>
#include <cstring>
#include <limits>
#include <QtMath>
#include <sys/socket.h>

static_assert(sizeof(SensorFwTimedXyz) == 24,
              "SensorFW TimedXyzData ABI must remain timestamp+3 floats");

Q_DECLARE_METATYPE(SensorFwStatus)
Q_DECLARE_METATYPE(SensorFwHeartRate)
Q_DECLARE_METATYPE(SensorFwTimedUnsigned)

QDBusArgument &operator<<(QDBusArgument &argument,
                          const SensorFwStatus &value)
{
    argument.beginStructure();
    argument << value.value;
    argument.endStructure();
    return argument;
}

const QDBusArgument &operator>>(const QDBusArgument &argument,
                                SensorFwStatus &value)
{
    argument.beginStructure();
    argument >> value.value;
    argument.endStructure();
    return argument;
}

QDBusArgument &operator<<(QDBusArgument &argument,
                          const SensorFwHeartRate &value)
{
    argument.beginStructure();
    argument << value.status << value.bpm;
    argument.endStructure();
    return argument;
}

const QDBusArgument &operator>>(const QDBusArgument &argument,
                                SensorFwHeartRate &value)
{
    argument.beginStructure();
    argument >> value.status >> value.bpm;
    argument.endStructure();
    return argument;
}

QDBusArgument &operator<<(QDBusArgument &argument,
                          const SensorFwTimedUnsigned &value)
{
    argument.beginStructure();
    argument << value.timestamp << value.value;
    argument.endStructure();
    return argument;
}

const QDBusArgument &operator>>(const QDBusArgument &argument,
                                SensorFwTimedUnsigned &value)
{
    argument.beginStructure();
    argument >> value.timestamp >> value.value;
    argument.endStructure();
    return argument;
}

// QDBusInterface introspects remotely before returning. SensorFW discovery and
// session calls use this bounded message endpoint instead.
class SensorFwDbusEndpoint
{
public:
    SensorFwDbusEndpoint(
        const QString &service, const QString &path,
        const QString &interface, const QDBusConnection &connection,
        int timeoutMs)
        : m_service(service)
        , m_path(path)
        , m_interface(interface)
        , m_connection(connection)
        , m_timeoutMs(timeoutMs)
    {
    }

    bool isValid() const
    {
        return m_connection.isConnected();
    }

    QString service() const { return m_service; }
    QString path() const { return m_path; }
    QString interface() const { return m_interface; }
    QDBusConnection connection() const { return m_connection; }

    QDBusMessage call(
        const QString &method,
        const QVariantList &arguments = QVariantList()) const
    {
        return m_connection.call(
            message(method, arguments), QDBus::Block, m_timeoutMs);
    }

    QDBusPendingCall asyncCall(
        const QString &method,
        const QVariantList &arguments = QVariantList()) const
    {
        return m_connection.asyncCall(
            message(method, arguments), m_timeoutMs);
    }

private:
    QDBusMessage message(
        const QString &method, const QVariantList &arguments) const
    {
        QDBusMessage request = QDBusMessage::createMethodCall(
            m_service, m_path, m_interface, method);
        request.setArguments(arguments);
        request.setAutoStartService(false);
        return request;
    }

    QString m_service;
    QString m_path;
    QString m_interface;
    QDBusConnection m_connection;
    int m_timeoutMs;
};

namespace {

const auto SENSOR_SERVICE = QStringLiteral("com.nokia.SensorService");
const auto SENSOR_MANAGER_PATH = QStringLiteral("/SensorManager");
const auto SENSOR_MANAGER_INTERFACE = QStringLiteral("local.SensorManager");

struct ParsedHeartRate {
    int status = 0;
    int bpm = 0;
};

constexpr qint64 MAX_GPS_READING_AGE_MS = 10 * 60 * 1000;
constexpr qint64 MAX_GPS_FUTURE_SKEW_MS = 5000;
constexpr int SENSOR_DISCOVERY_TIMEOUT_MS = 2000;
constexpr int SENSOR_OPERATION_TIMEOUT_MS = 1000;
constexpr int SENSOR_OWNER_QUERY_TIMEOUT_MS = 250;
constexpr int SENSOR_DISCOVERY_RETRY_MS = 5000;
constexpr int SENSOR_DISCOVERY_MAX_ATTEMPTS = 12;
constexpr int SENSOR_DATA_HANDSHAKE_TIMEOUT_MS = 1000;
constexpr int SENSOR_DATA_DRAIN_CHUNKS = 8;
constexpr int SENSOR_DATA_DRAIN_BYTES = 4096;

QString sensorFwDataSocketPath()
{
    QByteArray path = qgetenv("SENSORFW_SOCKET_PATH");
    path += QByteArrayLiteral("/run/sensord.sock");
    return QString::fromLocal8Bit(path);
}

QDBusMessage callSensor(const QSharedPointer<SensorFwDbusEndpoint> &sensor,
                        const QString &method,
                        const QVariantList &arguments = QVariantList())
{
    return sensor->call(method, arguments);
}

bool readHeartRateProperty(
    const QSharedPointer<SensorFwDbusEndpoint> &sensor,
    ParsedHeartRate *result)
{
    if (!result)
        return false;
    QDBusPendingReply<SensorFwHeartRate> reply =
        sensor->asyncCall(QStringLiteral("heartRate"));
    reply.waitForFinished();
    if (!reply.isValid())
        return false;
    const SensorFwHeartRate value = reply.value();
    result->status = static_cast<int>(value.status.value);
    result->bpm = value.bpm;
    return true;
}

bool readStepCountProperty(
    const QSharedPointer<SensorFwDbusEndpoint> &sensor,
    SensorFwTimedUnsigned *result)
{
    if (!result)
        return false;
    const QDBusReply<SensorFwTimedUnsigned> reply =
        callSensor(sensor, QStringLiteral("steps"));
    if (!reply.isValid())
        return false;
    *result = reply.value();
    return true;
}

bool readPressureProperty(
    const QSharedPointer<SensorFwDbusEndpoint> &sensor,
    SensorFwTimedUnsigned *result)
{
    if (!result)
        return false;
    QDBusPendingReply<SensorFwTimedUnsigned> reply =
        sensor->asyncCall(QStringLiteral("pressure"));
    reply.waitForFinished();
    if (!reply.isValid())
        return false;
    *result = reply.value();
    return true;
}

bool readDoubleProperty(
    const QSharedPointer<QDBusInterface> &location,
    const QString &name, double *result)
{
    if (!location || !location->isValid() || !result)
        return false;
    QVariant value = location->property(name.toLatin1().constData());
    if (value.userType() == qMetaTypeId<QDBusVariant>())
        value = qdbus_cast<QDBusVariant>(value).variant();
    bool ok = false;
    const double number = value.toDouble(&ok);
    if (!ok)
        return false;
    *result = number;
    return true;
}

bool readLocationTimestamp(
    const QSharedPointer<QDBusInterface> &location,
    qint64 *result)
{
    if (!location || !location->isValid() || !result)
        return false;
    QVariant value = location->property("Timestamp");
    if (value.userType() == qMetaTypeId<QDBusVariant>())
        value = qdbus_cast<QDBusVariant>(value).variant();
    if (value.userType() != qMetaTypeId<QDBusArgument>())
        return false;
    const QDBusArgument argument = value.value<QDBusArgument>();
    quint64 seconds = 0;
    quint64 microseconds = 0;
    argument.beginStructure();
    argument >> seconds >> microseconds;
    argument.endStructure();
    if (microseconds >= 1000000ULL ||
        seconds > static_cast<quint64>(
            std::numeric_limits<qint64>::max() / 1000)) {
        return false;
    }
    const quint64 timestampMs =
        seconds * 1000ULL + microseconds / 1000ULL;
    if (timestampMs == 0 ||
        timestampMs > static_cast<quint64>(
            std::numeric_limits<qint64>::max())) {
        return false;
    }
    *result = static_cast<qint64>(timestampMs);
    return true;
}

} // namespace

SensorFwBackend::SensorFwBackend(QObject *parent)
    : SensorFwBackend(QDBusConnection::systemBus(), parent)
{
}

SensorFwBackend::SensorFwBackend(
    const QDBusConnection &connection, QObject *parent)
    : SensorController(parent)
    , m_sensorConnection(connection)
    , m_sensorServiceWatcher(new QDBusServiceWatcher(
          SENSOR_SERVICE,
          m_sensorConnection, QDBusServiceWatcher::WatchForOwnerChange,
          this))
    , m_discoveryRetryTimer(new QTimer(this))
    , m_discoveryAttempts(0)
    , m_discoveryGeneration(0)
    , m_backendGeneration(0)
    , m_gpsPeriodicTimer(new QTimer(this))
    , m_gpsOffTimer(new QTimer(this))
    , m_gpsStopRetryTimer(new QTimer(this))
    , m_gpsActiveInCycle(false)
    , m_gpsRequestedIntervalMs(0)
    , m_gpsStopPending(false)
    , m_forceGpsStopFailure(false)
    , m_sensorfwAvailable(false)
    , m_discoveryComplete(false)
    , m_hasHeartRateFingerprint(false)
    , m_lastHeartRateStatus(-1)
    , m_lastHeartRateValue(0)
    , m_heartRateSequence(0)
    , m_heartRateSequenceAtStart(0)
    , m_heartRateSessionMarker(0)
    , m_heartRateObservedInSession(false)
    , m_heartRateSignalPending(false)
    , m_hasStepCountFingerprint(false)
    , m_lastStepCountValue(-1)
    , m_stepCountSequence(0)
    , m_hasAccelerometerFingerprint(false)
    , m_lastAccelerometerTimestampUs(0)
    , m_accelerometerSequence(0)
    , m_accelerometerSessionMarker(0)
    , m_hasGpsFingerprint(false)
    , m_lastGpsLatitude(0.0)
    , m_lastGpsLongitude(0.0)
    , m_lastGpsAltitude(0.0)
    , m_lastGpsAccuracy(0.0)
    , m_lastGpsSourceTimestampMs(0)
    , m_gpsSequence(0)
    , m_gpsSequenceAtStart(0)
    , m_gpsSessionMarker(0)
    , m_hasBarometerFingerprint(false)
    , m_lastBarometerTimestampUs(0)
    , m_lastBarometerPressure(0)
    , m_barometerSequence(0)
    , m_barometerSequenceAtStart(0)
    , m_barometerSessionMarker(0)
{
    qDBusRegisterMetaType<SensorFwStatus>();
    qDBusRegisterMetaType<SensorFwHeartRate>();
    qDBusRegisterMetaType<SensorFwTimedUnsigned>();

    // Initialize sensor name to SensorFW ID mapping
    m_sensorIdMap[QStringLiteral("accelerometer")] = QStringLiteral("accelerometersensor");
    m_sensorIdMap[QStringLiteral("gyroscope")] = QStringLiteral("gyroscopesensor");
    m_sensorIdMap[QStringLiteral("heart_rate")] = QStringLiteral("hrmsensor");
    m_sensorIdMap[QStringLiteral("step_count")] = QStringLiteral("stepcountersensor");
    m_sensorIdMap[QStringLiteral("barometer")] = QStringLiteral("pressuresensor");
    m_sensorIdMap[QStringLiteral("compass")] = QStringLiteral("compasssensor");
    m_sensorIdMap[QStringLiteral("ambient_light")] = QStringLiteral("alssensor");

    m_sensorInterfaceMap[QStringLiteral("accelerometersensor")] = QStringLiteral("local.AccelerometerSensor");
    m_sensorInterfaceMap[QStringLiteral("gyroscopesensor")] = QStringLiteral("local.GyroscopeSensor");
    m_sensorInterfaceMap[QStringLiteral("hrmsensor")] = QStringLiteral("local.HrmSensor");
    m_sensorInterfaceMap[QStringLiteral("stepcountersensor")] = QStringLiteral("local.StepCounterSensor");
    m_sensorInterfaceMap[QStringLiteral("pressuresensor")] = QStringLiteral("local.PressureSensor");
    m_sensorInterfaceMap[QStringLiteral("compasssensor")] = QStringLiteral("local.CompassSensor");
    m_sensorInterfaceMap[QStringLiteral("alssensor")] = QStringLiteral("local.ALSSensor");

    // GPS periodic timer setup
    m_gpsPeriodicTimer->setInterval(60000); // 60 seconds cycle
    m_gpsPeriodicTimer->setTimerType(Qt::CoarseTimer);
    connect(m_gpsPeriodicTimer, &QTimer::timeout, this, &SensorFwBackend::onGpsTimerTick);
    m_gpsOffTimer->setSingleShot(true);
    m_gpsOffTimer->setInterval(10000);
    m_gpsOffTimer->setTimerType(Qt::CoarseTimer);
    connect(m_gpsOffTimer, &QTimer::timeout,
            this, &SensorFwBackend::onGpsOffTimer);
    m_gpsStopRetryTimer->setSingleShot(true);
    m_gpsStopRetryTimer->setInterval(1000);
    m_gpsStopRetryTimer->setTimerType(Qt::CoarseTimer);
    connect(m_gpsStopRetryTimer, &QTimer::timeout,
            this, &SensorFwBackend::retryGpsStop);
    m_discoveryRetryTimer->setSingleShot(true);
    m_discoveryRetryTimer->setTimerType(Qt::CoarseTimer);
    connect(m_discoveryRetryTimer, &QTimer::timeout,
            this, &SensorFwBackend::retrySensorDiscovery);
    connect(m_sensorServiceWatcher,
            &QDBusServiceWatcher::serviceOwnerChanged,
            this, &SensorFwBackend::onSensorServiceOwnerChanged);

    // Initialize SensorFW connection
    if (!initializeSensorFw()) {
        qWarning() << "SensorFW not available, sensor control will be limited";
    }
}

SensorFwBackend::~SensorFwBackend()
{
    // Stop all active sensors
    const QStringList activeSensors = m_activeSensors.keys();
    for (const QString &sensor : activeSensors) {
        stopSensor(sensor);
        auto it = m_activeSensors.find(sensor);
        if (it != m_activeSensors.end()) {
            disconnectSensorSignals(it.value());
            disconnectSensorDataSocket(&it.value());
        }
    }
    
    // Stop GPS
    stopGps();
}

QString SensorFwBackend::currentSensorServiceOwner() const
{
    if (!m_sensorConnection.isConnected())
        return QString();
    QDBusMessage request = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.DBus"),
        QStringLiteral("/org/freedesktop/DBus"),
        QStringLiteral("org.freedesktop.DBus"),
        QStringLiteral("GetNameOwner"));
    request << SENSOR_SERVICE;
    request.setAutoStartService(false);
    const QDBusReply<QString> reply = m_sensorConnection.call(
        request, QDBus::Block, SENSOR_OWNER_QUERY_TIMEOUT_MS);
    if (!reply.isValid()) {
        if (reply.error().name() !=
            QLatin1String("org.freedesktop.DBus.Error.NameHasNoOwner")) {
            qWarning() << "Failed to query SensorFW owner:"
                       << reply.error().message();
        }
        return QString();
    }
    const QString owner = reply.value();
    if (!owner.startsWith(QLatin1Char(':'))) {
        qWarning() << "SensorFW owner lookup did not return a unique bus name";
        return QString();
    }
    return owner;
}

bool SensorFwBackend::initializeSensorFw()
{
    m_discoveryComplete = false;
    const quint64 discoveryGeneration = ++m_discoveryGeneration;
    m_sensorServiceOwner = currentSensorServiceOwner();
    const QString expectedOwner = m_sensorServiceOwner;
    if (expectedOwner.isEmpty()) {
        emit backendChanged(QStringLiteral("backend_not_ready"));
        scheduleSensorDiscoveryRetry();
        return false;
    }

    const SensorFwDbusEndpoint discovery(
        expectedOwner, SENSOR_MANAGER_PATH, SENSOR_MANAGER_INTERFACE,
        m_sensorConnection, SENSOR_DISCOVERY_TIMEOUT_MS);
    m_discoveryWatcher = new QDBusPendingCallWatcher(
        discovery.asyncCall(QStringLiteral("availableSensorPlugins")), this);
    connect(m_discoveryWatcher, &QDBusPendingCallWatcher::finished, this,
            [this, discoveryGeneration, expectedOwner](
                QDBusPendingCallWatcher *w) {
        if (w != m_discoveryWatcher ||
            discoveryGeneration != m_discoveryGeneration) {
            w->deleteLater();
            return;
        }
        const QDBusPendingReply<QStringList> reply = *w;
        m_discoveryWatcher = nullptr;
        w->deleteLater();
        const QString currentOwner = currentSensorServiceOwner();
        if (currentOwner != expectedOwner) {
            qWarning() << "SensorFW discovery reply belongs to a stale"
                       << "service owner; rediscovering";
            m_sensorServiceOwner = currentOwner;
            invalidateSensorFwBackend();
            if (currentOwner.isEmpty()) {
                scheduleSensorDiscoveryRetry();
            } else {
                m_discoveryAttempts = 0;
                retrySensorDiscovery();
            }
            return;
        }
        m_availableSensors.clear();
        if (reply.isValid()) {
            QStringList sensorIds = reply.value();
            for (auto it = m_sensorIdMap.begin(); it != m_sensorIdMap.end(); ++it) {
                if (sensorIds.contains(it.value()) && !m_availableSensors.contains(it.key())) {
                    m_availableSensors.append(it.key());
                }
            }
            m_sensorManager = QSharedPointer<SensorFwDbusEndpoint>::create(
                expectedOwner, SENSOR_MANAGER_PATH, SENSOR_MANAGER_INTERFACE,
                m_sensorConnection, SENSOR_OPERATION_TIMEOUT_MS);
            m_sensorfwAvailable = true;
            qDebug() << "SensorFW available sensors:" << m_availableSensors;
        } else {
            m_sensorfwAvailable = false;
            qWarning() << "Failed to query available sensors:" << reply.error().message();
        }
        m_discoveryComplete = m_sensorfwAvailable;
        if (m_sensorfwAvailable) {
            ++m_backendGeneration;
            m_discoveryAttempts = 0;
            m_discoveryRetryTimer->stop();
            emit discoveryFinished(true);
            emit backendChanged(QStringLiteral("sensorfw"));
        } else {
            scheduleSensorDiscoveryRetry();
        }
    });

    return true;
}

void SensorFwBackend::scheduleSensorDiscoveryRetry()
{
    if (++m_discoveryAttempts < SENSOR_DISCOVERY_MAX_ATTEMPTS) {
        m_discoveryRetryTimer->start(SENSOR_DISCOVERY_RETRY_MS);
    } else {
        qWarning() << "SensorFW discovery retry budget exhausted; waiting"
                   << "for service ownership change";
    }
}

void SensorFwBackend::retrySensorDiscovery()
{
    if (!m_sensorfwAvailable && !m_discoveryWatcher &&
        m_discoveryAttempts < SENSOR_DISCOVERY_MAX_ATTEMPTS) {
        initializeSensorFw();
    }
}

void SensorFwBackend::onSensorServiceOwnerChanged(
    const QString &, const QString &oldOwner, const QString &newOwner)
{
    if (!newOwner.isEmpty()) {
        if (newOwner == m_sensorServiceOwner)
            return;
        m_sensorServiceOwner = newOwner;
        m_discoveryAttempts = 0;
        invalidateSensorFwBackend();
        retrySensorDiscovery();
        return;
    }
    if (!oldOwner.isEmpty()) {
        m_sensorServiceOwner.clear();
        invalidateSensorFwBackend();
    }
}

void SensorFwBackend::invalidateSensorFwBackend()
{
    ++m_discoveryGeneration;
    ++m_backendGeneration;
    m_discoveryRetryTimer->stop();
    if (m_discoveryWatcher) {
        disconnect(m_discoveryWatcher, nullptr, this, nullptr);
        m_discoveryWatcher->deleteLater();
        m_discoveryWatcher = nullptr;
    }
    m_sensorfwAvailable = false;
    m_discoveryComplete = false;
    m_availableSensors.clear();
    for (auto it = m_activeSensors.begin();
         it != m_activeSensors.end(); ++it) {
        disconnectSensorSignals(it.value());
        disconnectSensorDataSocket(&it.value());
    }
    m_activeSensors.clear();
    m_socketRecoveryQueued.clear();
    m_socketRecoveryAttempted.clear();
    m_socketAttachBlocked.clear();
    m_sensorManager.clear();
    m_hasHeartRateFingerprint = false;
    m_heartRateObservedInSession = false;
    m_heartRateSequenceAtStart = m_heartRateSequence;
    ++m_heartRateSessionMarker;
    m_heartRateSignalPending = false;
    m_hasStepCountFingerprint = false;
    m_lastStepCountTimestampUs = 0;
    m_hasAccelerometerFingerprint = false;
    m_lastAccelerometerTimestampUs = 0;
    ++m_accelerometerSessionMarker;
    m_lastAccelerometerReading = SensorReading();
    m_hasGpsFingerprint = false;
    m_gpsSequenceAtStart = m_gpsSequence;
    ++m_gpsSessionMarker;
    m_lastGpsReading = SensorReading();
    m_barometerSequenceAtStart = m_barometerSequence;
    ++m_barometerSessionMarker;
    m_lastBarometerReading = SensorReading();
    emit backendChanged(QStringLiteral("backend_not_ready"));
}

bool SensorFwBackend::applyConfig(const SensorConfig &config,
                                  const QSet<QString> &leasedSensors)
{
    qDebug() << "Applying sensor configuration";

    bool success = true;

    if (!leasedSensors.contains(QStringLiteral("accelerometer")))
        success &= setAccelerometerMode(config.accelerometer);
    if (!leasedSensors.contains(QStringLiteral("gyroscope")))
        success &= setGyroscopeMode(config.gyroscope);
    if (!leasedSensors.contains(QStringLiteral("heart_rate")))
        success &= setHeartRateMode(config.heart_rate);
    success &= setHrvMode(config.hrv);
    success &= setSpo2Mode(config.spo2);
    if (!leasedSensors.contains(QStringLiteral("barometer")))
        success &= setBarometerMode(config.barometer);
    if (!leasedSensors.contains(QStringLiteral("compass")))
        success &= setCompassMode(config.compass);
    if (!leasedSensors.contains(QStringLiteral("ambient_light")))
        success &= setAmbientLightMode(config.ambient_light);
    if (!leasedSensors.contains(QStringLiteral("gps")))
        success &= setGpsMode(config.gps);

    // Update current config
    m_currentConfig = config;

    return success;
}

bool SensorFwBackend::setSensorMode(const QString &sensorName, const QString &mode)
{
    qDebug() << "Setting sensor" << sensorName << "to mode" << mode;

    if (sensorName == QLatin1String("accelerometer")) {
        return setAccelerometerMode(sensorModeFromString(mode));
    } else if (sensorName == QLatin1String("gyroscope")) {
        return setGyroscopeMode(sensorModeFromString(mode));
    } else if (sensorName == QLatin1String("heart_rate")) {
        return setHeartRateMode(sensorModeFromString(mode));
    } else if (sensorName == QLatin1String("step_count")) {
        if (mode.compare(QLatin1String("off"), Qt::CaseInsensitive) == 0)
            return stopSensor(m_sensorIdMap.value(sensorName));
        bool ok = false;
        const int intervalMs = mode.toInt(&ok);
        return ok ? startSensor(m_sensorIdMap.value(sensorName), intervalMs) : false;
    } else if (sensorName == QLatin1String("hrv")) {
        return setHrvMode(hrvModeFromString(mode));
    } else if (sensorName == QLatin1String("spo2")) {
        return setSpo2Mode(spo2ModeFromString(mode));
    } else if (sensorName == QLatin1String("barometer")) {
        return setBarometerMode(baroModeFromString(mode));
    } else if (sensorName == QLatin1String("compass")) {
        return setCompassMode(compassModeFromString(mode));
    } else if (sensorName == QLatin1String("ambient_light")) {
        return setAmbientLightMode(ambientLightModeFromString(mode));
    } else if (sensorName == QLatin1String("gps")) {
        return setGpsMode(gpsModeFromString(mode));
    }

    qWarning() << "Unknown sensor name:" << sensorName;
    return false;
}

SensorConfig SensorFwBackend::currentConfig() const
{
    return m_currentConfig;
}

bool SensorFwBackend::isAvailable(const QString &sensorName) const
{
    if (sensorName == QLatin1String("gps")) {
        // GPS availability checked via geoclue
        return true; // Assume available, will fail gracefully if not
    }
    
    if (sensorName == QLatin1String("hrv") || sensorName == QLatin1String("spo2")) {
        // HRV and SpO2 may not be available on all devices
        // For now, return false (will be logged as warning when attempted)
        return false;
    }

    if (m_availableSensors.contains(sensorName))
        return true;
    return isReady() &&
        (sensorName == QLatin1String("heart_rate") ||
         sensorName == QLatin1String("step_count"));
}

QStringList SensorFwBackend::availableSensors() const
{
    if (!isReady())
        return {};
    QStringList result = m_availableSensors;
    for (const QString &sensor : {
             QStringLiteral("heart_rate"),
             QStringLiteral("step_count")}) {
        if (!result.contains(sensor))
            result.append(sensor);
    }
    return result;
}

SensorController::MotionGateCapabilities
SensorFwBackend::motionGateCapabilities() const
{
    MotionGateCapabilities capabilities;
    capabilities.available =
        isAvailable(QStringLiteral("accelerometer"));
    capabilities.source = MotionGateSource::ApRaw;
    capabilities.fault =
        QStringLiteral("ap_raw_motion_gate_unqualified");
    return capabilities;
}

SensorController::MotionGateReading
SensorFwBackend::lastMotionGateReading() const
{
    MotionGateReading reading;
    reading.source = MotionGateSource::ApRaw;
    reading.fault =
        QStringLiteral("ap_raw_motion_gate_unqualified");
    return reading;
}

bool SensorFwBackend::isReady() const
{
    return m_discoveryComplete && m_sensorfwAvailable;
}

QString SensorFwBackend::sensorIdFor(const QString &sensorName)
{
    if (sensorName == QLatin1String("accelerometer"))
        return QStringLiteral("accelerometersensor");
    if (sensorName == QLatin1String("gyroscope"))
        return QStringLiteral("gyroscopesensor");
    if (sensorName == QLatin1String("heart_rate"))
        return QStringLiteral("hrmsensor");
    if (sensorName == QLatin1String("step_count"))
        return QStringLiteral("stepcountersensor");
    if (sensorName == QLatin1String("barometer"))
        return QStringLiteral("pressuresensor");
    if (sensorName == QLatin1String("compass"))
        return QStringLiteral("compasssensor");
    if (sensorName == QLatin1String("ambient_light"))
        return QStringLiteral("alssensor");
    return QString();
}

int SensorFwBackend::profileInterval(const QString &sensorName) const
{
    if (sensorName == QLatin1String("accelerometer"))
        return m_currentConfig.accelerometer == SensorMode::Off
            ? 0 : getAccelGyroInterval(m_currentConfig.accelerometer);
    if (sensorName == QLatin1String("gyroscope"))
        return m_currentConfig.gyroscope == SensorMode::Off
            ? 0 : getAccelGyroInterval(m_currentConfig.gyroscope);
    if (sensorName == QLatin1String("heart_rate"))
        return m_currentConfig.heart_rate == SensorMode::Off
            ? 0 : getHeartRateInterval(m_currentConfig.heart_rate);
    if (sensorName == QLatin1String("barometer"))
        return m_currentConfig.barometer == BaroMode::Off
            ? 0 : getBarometerInterval(m_currentConfig.barometer);
    if (sensorName == QLatin1String("ambient_light"))
        return m_currentConfig.ambient_light == AmbientLightMode::Off
            ? 0 : getAmbientLightInterval(m_currentConfig.ambient_light);
    if (sensorName == QLatin1String("compass"))
        return m_currentConfig.compass == CompassMode::Off ? 0
            : (m_currentConfig.compass == CompassMode::OnDemand ? 5000 : 1000);
    return 0;
}

QString SensorFwBackend::sensorInterfaceFor(const QString &sensorId) const
{
    return m_sensorInterfaceMap.value(
        sensorId, QStringLiteral("local.") + sensorId);
}

bool SensorFwBackend::setSensorInterval(const QString &sensorName, int intervalMs)
{
    if (sensorName == QLatin1String("gps")) {
        if (intervalMs == 0) {
            if (m_currentConfig.gps == GpsMode::Periodic)
                return startGpsPeriodic();
            if (m_currentConfig.gps == GpsMode::Continuous)
                return startGpsContinuous();
            return stopGps();
        }
        if (intervalMs <= 0 || !isAvailable(QStringLiteral("gps")))
            return false;
        if (!m_gpsStopPending && qMax(intervalMs, 1000) == m_gpsRequestedIntervalMs)
            return true;
        if (intervalMs <= 1000)
            return startGpsContinuous();
        if (intervalMs < 15000)
            return false;
        return startGpsPeriodic(intervalMs);
    }

    const QString sensorId = m_sensorIdMap.value(sensorName);
    if (sensorId.isEmpty())
        return false;

    if (intervalMs == 0) {
        if (sensorName == QLatin1String("step_count"))
            return stopSensor(sensorId);
        const int baseInterval = profileInterval(sensorName);
        if (baseInterval <= 0)
            return stopSensor(sensorId);
        return startSensor(sensorId, baseInterval);
    }

    if (intervalMs < 0 || !isAvailable(sensorName))
        return false;

    int effectiveInterval = intervalMs;
    const int baseInterval = profileInterval(sensorName);
    if (baseInterval > 0)
        effectiveInterval = qMin(effectiveInterval, baseInterval);
    const bool standbyOverride = sensorName == QLatin1String("step_count") ||
                                 sensorName == QLatin1String("heart_rate") ||
                                 sensorName == QLatin1String("accelerometer");
    return startSensor(sensorId, effectiveInterval, standbyOverride);
}

int SensorFwBackend::appliedIntervalMs(const QString &sensorName) const
{
    if (sensorName == QLatin1String("gps"))
        return m_gpsRequestedIntervalMs;
    const QString sensorId = m_sensorIdMap.value(sensorName);
    const auto it = m_activeSensors.constFind(sensorId);
    if (it == m_activeSensors.constEnd() || !it->dataSocket ||
        it->dataSocket->state() != QLocalSocket::ConnectedState) {
        return 0;
    }
    return it->currentInterval;
}

int SensorFwBackend::lastHeartRate() const
{
    const SensorReading reading = lastHeartRateReading();
    return reading.valid ? static_cast<int>(reading.value) : -1;
}

qint64 SensorFwBackend::lastStepCount() const
{
    const SensorReading reading = lastStepCountReading();
    return reading.valid ? static_cast<qint64>(reading.value) : -1;
}

SensorController::SensorReading SensorFwBackend::lastHeartRateReading() const
{
    if (m_heartRateSignalPending) {
        m_heartRateSignalPending = false;
        SensorReading reading = m_lastHeartRateReading;
        reading.backendGeneration = m_backendGeneration;
        return reading;
    }

    SensorReading result;
    result.source = backendName();
    result.backendGeneration = m_backendGeneration;

    const QString sensorId = sensorIdFor(QStringLiteral("heart_rate"));
    const auto it = m_activeSensors.constFind(sensorId);
    if (!isReady() || it == m_activeSensors.constEnd() || !it->running ||
        !it->interface || !it->interface->isValid() || !it->dataSocket ||
        it->dataSocket->state() != QLocalSocket::ConnectedState) {
        result.fault = QStringLiteral("not_active");
        return result;
    }

    ParsedHeartRate parsed;
    if (!readHeartRateProperty(it->interface, &parsed)) {
        result.fault = QStringLiteral("sensorfw_hr_read_unsupported");
        return result;
    }

    return heartRateReadingFromValues(
        parsed.status, parsed.bpm,
        QDateTime::currentMSecsSinceEpoch(), false);
}

SensorController::SensorReading SensorFwBackend::heartRateReadingFromValues(
    int status, int bpm, qint64 observedAtMs,
    bool signalObservation) const
{
    SensorReading result;
    result.source = backendName();

    bool newObservation = false;
    if (signalObservation &&
        (!m_heartRateObservedInSession ||
         !m_hasHeartRateFingerprint ||
         status != m_lastHeartRateStatus ||
         bpm != m_lastHeartRateValue)) {
        m_heartRateObservedInSession = true;
        m_hasHeartRateFingerprint = true;
        m_lastHeartRateStatus = status;
        m_lastHeartRateValue = bpm;
        ++m_heartRateSequence;
        newObservation = true;
    }

    // SensorFW 0.14.10 exposes no internal monotonic timestamp for HR.
    result.sourceTimestampMs = observedAtMs;
    result.timestampOrigin = signalObservation
        ? QStringLiteral("sensorfw_signal_observation")
        : QStringLiteral("sensorfw_property_observation");
    result.observedAtMs = observedAtMs;
    result.sequence = m_heartRateSequence;
    result.sessionMarker = m_heartRateSessionMarker;
    result.backendGeneration = m_backendGeneration;
    result.fresh = signalObservation && newObservation &&
        m_heartRateSequence > m_heartRateSequenceAtStart;
    result.quality = status >= 3 ? 0 : (status == 2 ? 1 : 2);
    result.value = bpm;
    result.valid = bpm > 0 && bpm <= 300 && status >= 3;
    if (!result.valid) {
        result.fault = status == 0
            ? QStringLiteral("no_contact")
            : QStringLiteral("quality_not_accepted");
    } else if (!signalObservation) {
        result.fault = QStringLiteral("sensorfw_hr_property_cached");
    }
    return result;
}

void SensorFwBackend::markHeartRateSessionStarted()
{
    ++m_heartRateSessionMarker;
    m_heartRateObservedInSession = false;
    m_heartRateSequenceAtStart = m_heartRateSequence;
    m_heartRateSignalPending = false;
    m_lastHeartRateReading = SensorReading();
}

void SensorFwBackend::markAccelerometerSessionStarted()
{
    ++m_accelerometerSessionMarker;
    m_hasAccelerometerFingerprint = false;
    m_lastAccelerometerTimestampUs = 0;
    m_lastAccelerometerReading = SensorReading();
}

void SensorFwBackend::onHeartRateChanged(
    const SensorFwHeartRate &value)
{
    const QString sensorId = sensorIdFor(QStringLiteral("heart_rate"));
    const auto it = m_activeSensors.constFind(sensorId);
    if (it == m_activeSensors.constEnd() || !it->running ||
        !it->signalsConnected) {
        return;
    }
    const SensorReading reading = heartRateReadingFromValues(
        static_cast<int>(value.status.value),
        value.bpm, QDateTime::currentMSecsSinceEpoch(), true);
    if (reading.fresh || !m_heartRateSignalPending) {
        m_lastHeartRateReading = reading;
        m_heartRateSignalPending = true;
    }
    emit heartRateReadingAvailable(reading);
}

SensorController::SensorReading SensorFwBackend::lastStepCountReading() const
{
    SensorReading result;
    result.source = backendName();
    result.backendGeneration = m_backendGeneration;

    const QString sensorId = sensorIdFor(QStringLiteral("step_count"));
    const auto it = m_activeSensors.constFind(sensorId);
    if (!isReady() || it == m_activeSensors.constEnd() || !it->running ||
        !it->interface || !it->interface->isValid()) {
        result.fault = QStringLiteral("not_active");
        return result;
    }

    SensorFwTimedUnsigned count;
    if (!readStepCountProperty(it->interface, &count)) {
        result.fault = QStringLiteral("sensorfw_step_read_unsupported");
        return result;
    }

    return stepReadingFromValues(count.timestamp, count.value,
                                 QDateTime::currentMSecsSinceEpoch());
}

SensorController::SensorReading
SensorFwBackend::lastAccelerometerReading() const
{
    SensorReading reading = m_lastAccelerometerReading;
    reading.source = QStringLiteral("sensorfw");
    reading.backendGeneration = m_backendGeneration;
    if (!reading.valid)
        reading.fault = QStringLiteral("accelerometer_not_reported");
    return reading;
}

void SensorFwBackend::processAccelerometerSample(
    quint64 sourceTimestampUs, float x, float y, float z)
{
    const qint64 observedAtMs = QDateTime::currentMSecsSinceEpoch();
    const bool finite =
        std::isfinite(x) && std::isfinite(y) && std::isfinite(z);
    if (!m_sensorfwAvailable || sourceTimestampUs == 0 || !finite) {
        return;
    }
    if (m_hasAccelerometerFingerprint &&
        sourceTimestampUs < m_lastAccelerometerTimestampUs) {
        return;
    }

    const bool same =
        m_hasAccelerometerFingerprint &&
        sourceTimestampUs == m_lastAccelerometerTimestampUs &&
        qFuzzyCompare(
            static_cast<double>(x), m_lastAccelerometerX) &&
        qFuzzyCompare(
            static_cast<double>(y), m_lastAccelerometerY) &&
        qFuzzyCompare(
            static_cast<double>(z), m_lastAccelerometerZ);
    SensorReading reading;
    reading.valid = true;
    reading.fresh = !same;
    reading.x = x;
    reading.y = y;
    reading.z = z;
    reading.value = qSqrt(x * x + y * y + z * z);
    reading.quality = 0;
    reading.source = QStringLiteral("sensorfw");
    reading.hardwareTimestampUs = sourceTimestampUs;
    reading.sourceTimestampMs = observedAtMs;
    reading.observedAtMs = observedAtMs;
    reading.timestampOrigin =
        QStringLiteral("sensorfw_socket_observation");
    reading.backendGeneration = m_backendGeneration;
    reading.sessionMarker = m_accelerometerSessionMarker;
    if (reading.fresh) {
        m_hasAccelerometerFingerprint = true;
        m_lastAccelerometerTimestampUs = sourceTimestampUs;
        m_lastAccelerometerX = x;
        m_lastAccelerometerY = y;
        m_lastAccelerometerZ = z;
        ++m_accelerometerSequence;
    }
    reading.sequence = m_accelerometerSequence;
    m_lastAccelerometerReading = reading;
    if (reading.fresh)
        emit accelerometerReadingAvailable(reading);
}

SensorController::SensorReading SensorFwBackend::stepReadingFromValues(
    quint64 sourceTimestampUs, quint32 count, qint64 observedAtMs,
    bool signalObservation) const
{
    SensorReading result;
    result.source = backendName();
    result.backendGeneration = m_backendGeneration;
    result.observedAtMs = observedAtMs;
    if (sourceTimestampUs == 0 && count == 0) {
        result.fault = QStringLiteral("step_counter_not_reported");
        return result;
    }
    if (sourceTimestampUs != 0 && sourceTimestampUs < m_lastStepCountTimestampUs) {
        result.fault = QStringLiteral("step_timestamp_regressed");
        return result;
    }
    const bool newObservation = !m_hasStepCountFingerprint ||
        count != m_lastStepCountValue || sourceTimestampUs > m_lastStepCountTimestampUs;
    if (newObservation) {
        m_hasStepCountFingerprint = true;
        m_lastStepCountValue = count;
        if (sourceTimestampUs != 0)
            m_lastStepCountTimestampUs = sourceTimestampUs;
        ++m_stepCountSequence;
    }
    result.valid = true;
    result.fresh = newObservation;
    result.value = count;
    result.quality = 0;
    result.sourceTimestampMs = observedAtMs;
    result.timestampOrigin = signalObservation
        ? QStringLiteral("sensorfw_signal_observation")
        : QStringLiteral("sensorfw_property_observation");
    result.sequence = m_stepCountSequence;
    return result;
}

void SensorFwBackend::onStepCounterChanged(
    const SensorFwTimedUnsigned &value)
{
    const QString sensorId =
        sensorIdFor(QStringLiteral("step_count"));
    const auto it = m_activeSensors.constFind(sensorId);
    if (it == m_activeSensors.constEnd() || !it->running ||
        !it->signalsConnected) {
        return;
    }
    const SensorReading reading = stepReadingFromValues(
        value.timestamp, value.value,
        QDateTime::currentMSecsSinceEpoch(), true);
    emit stepCountReadingAvailable(reading);
}

SensorController::SensorReading SensorFwBackend::lastGpsReading() const
{
    SensorReading reading = m_lastGpsReading;
    reading.source = QStringLiteral("geoclue2");
    reading.backendGeneration = m_backendGeneration;
    if (m_gpsRequestedIntervalMs <= 0) {
        reading.valid = false;
        reading.fresh = false;
        reading.fault = QStringLiteral("not_active");
        return reading;
    }
    if (!reading.valid) {
        if (reading.fault.isEmpty())
            reading.fault = QStringLiteral("gps_readback_unavailable");
        return reading;
    }

    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    const qint64 ageMs = nowMs - reading.sourceTimestampMs;
    if (ageMs > MAX_GPS_READING_AGE_MS) {
        reading.valid = false;
        reading.fresh = false;
        reading.fault = QStringLiteral("stale_location");
    } else if (ageMs < -MAX_GPS_FUTURE_SKEW_MS) {
        reading.valid = false;
        reading.fresh = false;
        reading.fault = QStringLiteral("location_timestamp_future");
    }
    return reading;
}

SensorController::SensorReading
SensorFwBackend::lastBarometerReading() const
{
    SensorReading result;
    result.source = backendName();
    result.backendGeneration = m_backendGeneration;

    const QString sensorId = sensorIdFor(QStringLiteral("barometer"));
    const auto it = m_activeSensors.constFind(sensorId);
    if (!isReady() || it == m_activeSensors.constEnd() || !it->running ||
        !it->interface || !it->interface->isValid()) {
        result.fault = QStringLiteral("not_active");
        return result;
    }

    SensorFwTimedUnsigned parsed;
    if (!readPressureProperty(it->interface, &parsed)) {
        result.fault = QStringLiteral("sensorfw_pressure_read_unsupported");
        return result;
    }

    return barometerReadingFromValues(
        static_cast<quint64>(parsed.timestamp),
        parsed.value, QDateTime::currentMSecsSinceEpoch());
}

SensorController::SensorReading SensorFwBackend::gpsReadingFromValues(
    double latitude, double longitude, double altitude, double accuracy,
    qint64 sourceTimestampMs, qint64 observedAtMs) const
{
    SensorReading result;
    result.source = QStringLiteral("geoclue2");
    result.backendGeneration = m_backendGeneration;
    result.sourceTimestampMs = sourceTimestampMs;
    result.observedAtMs = observedAtMs;
    result.timestampOrigin = QStringLiteral("geoclue2_timestamp");
    result.latitude = latitude;
    result.longitude = longitude;
    result.altitude = altitude;
    result.accuracy = accuracy;
    result.quality = 2;
    result.sessionMarker = m_gpsSessionMarker;
    result.sequence = m_gpsSequence;

    if (!std::isfinite(latitude) || latitude < -90.0 || latitude > 90.0) {
        result.fault = QStringLiteral("invalid_latitude");
        m_lastGpsReading = result;
        return result;
    }
    if (!std::isfinite(longitude) ||
        longitude < -180.0 || longitude > 180.0) {
        result.fault = QStringLiteral("invalid_longitude");
        m_lastGpsReading = result;
        return result;
    }
    if (!std::isfinite(altitude) ||
        altitude < -500.0 || altitude > 100000.0) {
        result.fault = QStringLiteral("invalid_altitude");
        m_lastGpsReading = result;
        return result;
    }
    if (!std::isfinite(accuracy) ||
        accuracy <= 0.0 || accuracy > 1000000.0) {
        result.fault = QStringLiteral("invalid_accuracy");
        m_lastGpsReading = result;
        return result;
    }
    if (sourceTimestampMs <= 0 || observedAtMs <= 0) {
        result.fault = QStringLiteral("invalid_location_timestamp");
        m_lastGpsReading = result;
        return result;
    }
    const qint64 ageMs = observedAtMs - sourceTimestampMs;
    if (ageMs > MAX_GPS_READING_AGE_MS) {
        result.fault = QStringLiteral("stale_location");
        m_lastGpsReading = result;
        return result;
    }
    if (ageMs < -MAX_GPS_FUTURE_SKEW_MS) {
        result.fault = QStringLiteral("location_timestamp_future");
        m_lastGpsReading = result;
        return result;
    }

    const bool newObservation =
        !m_hasGpsFingerprint ||
        latitude != m_lastGpsLatitude ||
        longitude != m_lastGpsLongitude ||
        altitude != m_lastGpsAltitude ||
        accuracy != m_lastGpsAccuracy ||
        sourceTimestampMs != m_lastGpsSourceTimestampMs;
    if (newObservation) {
        m_hasGpsFingerprint = true;
        m_lastGpsLatitude = latitude;
        m_lastGpsLongitude = longitude;
        m_lastGpsAltitude = altitude;
        m_lastGpsAccuracy = accuracy;
        m_lastGpsSourceTimestampMs = sourceTimestampMs;
        ++m_gpsSequence;
    }

    result.sequence = m_gpsSequence;
    result.quality = accuracy <= 50.0 ? 0 :
        (accuracy <= 500.0 ? 1 : 2);
    result.valid = true;
    result.fresh =
        newObservation && m_gpsSequence > m_gpsSequenceAtStart;
    m_lastGpsReading = result;
    return result;
}

void SensorFwBackend::markGpsSessionStarted()
{
    ++m_gpsSessionMarker;
    m_hasGpsFingerprint = false;
    m_gpsSequenceAtStart = m_gpsSequence;
    m_lastGpsReading = SensorReading();
}

SensorController::SensorReading
SensorFwBackend::barometerReadingFromValues(
    quint64 sourceTimestampUs, quint32 pressure,
    qint64 observedAtMs) const
{
    SensorReading result;
    result.source = backendName();
    result.backendGeneration = m_backendGeneration;
    result.sourceTimestampMs =
        sourceTimestampUs / 1000ULL <= static_cast<quint64>(
            std::numeric_limits<qint64>::max())
            ? static_cast<qint64>(sourceTimestampUs / 1000ULL)
            : std::numeric_limits<qint64>::max();
    result.observedAtMs = observedAtMs;
    result.timestampOrigin = QStringLiteral("sensorfw_monotonic");
    result.value = pressure;
    result.quality = 0;
    result.sessionMarker = m_barometerSessionMarker;
    result.sequence = m_barometerSequence;

    if (pressure < 10000U || pressure > 130000U) {
        result.fault = QStringLiteral("invalid_pressure");
        m_lastBarometerReading = result;
        return result;
    }
    if (sourceTimestampUs == 0 || observedAtMs <= 0) {
        result.fault = QStringLiteral("invalid_pressure_timestamp");
        m_lastBarometerReading = result;
        return result;
    }

    const bool newObservation =
        !m_hasBarometerFingerprint ||
        sourceTimestampUs != m_lastBarometerTimestampUs ||
        pressure != m_lastBarometerPressure;
    if (newObservation) {
        m_hasBarometerFingerprint = true;
        m_lastBarometerTimestampUs = sourceTimestampUs;
        m_lastBarometerPressure = pressure;
        ++m_barometerSequence;
    }

    result.sequence = m_barometerSequence;
    result.valid = true;
    result.fresh =
        newObservation &&
        m_barometerSequence > m_barometerSequenceAtStart;
    m_lastBarometerReading = result;
    return result;
}

void SensorFwBackend::markBarometerSessionStarted()
{
    ++m_barometerSessionMarker;
    m_barometerSequenceAtStart = m_barometerSequence;
    m_lastBarometerReading = SensorReading();
}

bool SensorFwBackend::setAccelerometerMode(SensorMode mode)
{
    const QString sensorId = m_sensorIdMap[QStringLiteral("accelerometer")];
    
    if (mode == SensorMode::Off) {
        m_currentConfig.accelerometer = mode;
        return stopSensor(sensorId);
    }

    int interval = getAccelGyroInterval(mode);
    m_currentConfig.accelerometer = mode;
    return startSensor(sensorId, interval);
}

bool SensorFwBackend::setGyroscopeMode(SensorMode mode)
{
    const QString sensorId = m_sensorIdMap[QStringLiteral("gyroscope")];
    
    if (mode == SensorMode::Off) {
        m_currentConfig.gyroscope = mode;
        return stopSensor(sensorId);
    }

    int interval = getAccelGyroInterval(mode);
    m_currentConfig.gyroscope = mode;
    return startSensor(sensorId, interval);
}

bool SensorFwBackend::setHeartRateMode(SensorMode mode)
{
    const QString sensorId = m_sensorIdMap[QStringLiteral("heart_rate")];
    
    if (mode == SensorMode::Off) {
        m_currentConfig.heart_rate = mode;
        return stopSensor(sensorId);
    }

    int interval = getHeartRateInterval(mode);
    m_currentConfig.heart_rate = mode;
    return startSensor(sensorId, interval);
}

bool SensorFwBackend::setHrvMode(HrvMode mode)
{
    m_currentConfig.hrv = mode;

    if (mode == HrvMode::Off)
        return true;

    if (!isAvailable(QStringLiteral("hrv"))) {
        qWarning() << "HRV sensor not available on this device";
        emit sensorError(QStringLiteral("hrv"),
                         QStringLiteral("Unsupported by current sensor backend"));
        return false;
    }

    // HRV implementation would go here
    // For now, just log
    if (mode == HrvMode::SleepOnly) {
        qDebug() << "HRV enabled for sleep hours only (22:00-06:00)";
        // Would need timer to enable/disable based on time
    } else if (mode == HrvMode::Always) {
        qDebug() << "HRV enabled continuously";
    }

    return true;
}

bool SensorFwBackend::setSpo2Mode(Spo2Mode mode)
{
    m_currentConfig.spo2 = mode;

    if (mode == Spo2Mode::Off)
        return true;

    if (!isAvailable(QStringLiteral("spo2"))) {
        qWarning() << "SpO2 sensor not available on this device";
        emit sensorError(QStringLiteral("spo2"),
                         QStringLiteral("Unsupported by current sensor backend"));
        return false;
    }

    // SpO2 implementation would go here
    if (mode == Spo2Mode::Periodic) {
        qDebug() << "SpO2 enabled periodically";
    } else if (mode == Spo2Mode::Continuous) {
        qDebug() << "SpO2 enabled continuously";
    }

    return true;
}

bool SensorFwBackend::setBarometerMode(BaroMode mode)
{
    const QString sensorId = m_sensorIdMap[QStringLiteral("barometer")];
    
    if (mode == BaroMode::Off) {
        m_currentConfig.barometer = mode;
        return stopSensor(sensorId);
    }

    int interval = getBarometerInterval(mode);
    m_currentConfig.barometer = mode;
    return startSensor(sensorId, interval);
}

bool SensorFwBackend::setCompassMode(CompassMode mode)
{
    const QString sensorId = m_sensorIdMap[QStringLiteral("compass")];
    
    if (mode == CompassMode::Off) {
        m_currentConfig.compass = mode;
        return stopSensor(sensorId);
    }

    // For on_demand, we start the sensor but with a longer interval
    // Apps can request faster updates when needed
    int interval = (mode == CompassMode::OnDemand) ? 5000 : 1000;
    m_currentConfig.compass = mode;
    return startSensor(sensorId, interval);
}

bool SensorFwBackend::setAmbientLightMode(AmbientLightMode mode)
{
    const QString sensorId = m_sensorIdMap[QStringLiteral("ambient_light")];
    
    if (mode == AmbientLightMode::Off) {
        m_currentConfig.ambient_light = mode;
        return stopSensor(sensorId);
    }

    int interval = getAmbientLightInterval(mode);
    m_currentConfig.ambient_light = mode;
    return startSensor(sensorId, interval);
}

bool SensorFwBackend::setGpsMode(GpsMode mode)
{
    m_currentConfig.gps = mode;

    if (mode == GpsMode::Off) {
        return stopGps();
    } else if (mode == GpsMode::Periodic) {
        return startGpsPeriodic();
    } else if (mode == GpsMode::Continuous) {
        return startGpsContinuous();
    }

    return false;
}

QLocalSocket *SensorFwBackend::attachSensorDataSocket(
    const QString &owner, int sessionId, QString *error)
{
    if (error)
        error->clear();

    QElapsedTimer elapsed;
    elapsed.start();
    auto remainingTime = [&elapsed]() {
        return qMax(
            1, SENSOR_DATA_HANDSHAKE_TIMEOUT_MS -
                static_cast<int>(elapsed.elapsed()));
    };
    auto fail = [error](QLocalSocket *socket, const QString &reason) {
        if (error)
            *error = reason;
        socket->abort();
        socket->deleteLater();
        return static_cast<QLocalSocket *>(nullptr);
    };

    QLocalSocket *socket = new QLocalSocket(this);
    socket->setReadBufferSize(SENSOR_DATA_DRAIN_CHUNKS * SENSOR_DATA_DRAIN_BYTES);
    const QString path = sensorFwDataSocketPath();
    socket->connectToServer(path, QIODevice::ReadWrite);
    if (socket->state() != QLocalSocket::ConnectedState &&
        !socket->waitForConnected(remainingTime())) {
        return fail(
            socket,
            QStringLiteral("SensorFW data socket connect failed: %1")
                .arg(socket->errorString()));
    }

    struct ucred peer = {};
    socklen_t peerSize = sizeof peer;
    if (::getsockopt(static_cast<int>(socket->socketDescriptor()),
                     SOL_SOCKET, SO_PEERCRED, &peer, &peerSize) != 0 ||
        peerSize != sizeof peer || peer.pid <= 0) {
        return fail(socket, QStringLiteral("SensorFW data socket peer is unknown"));
    }
    QDBusMessage ownerRequest = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.DBus"), QStringLiteral("/org/freedesktop/DBus"),
        QStringLiteral("org.freedesktop.DBus"), QStringLiteral("GetConnectionUnixProcessID"));
    ownerRequest << owner;
    ownerRequest.setAutoStartService(false);
    const QDBusReply<uint> ownerPid = m_sensorConnection.call(
        ownerRequest, QDBus::Block, qMin(SENSOR_OWNER_QUERY_TIMEOUT_MS, remainingTime()));
    if (!ownerPid.isValid() || ownerPid.value() != static_cast<uint>(peer.pid)) {
        return fail(socket, QStringLiteral("SensorFW data socket peer does not own the D-Bus session"));
    }

    // Match SensorFW's stock client: send the native int session ID, then
    // consume the one-byte server tag.
    const char *sessionBytes =
        reinterpret_cast<const char *>(&sessionId);
    const qint64 written = socket->write(
        sessionBytes, static_cast<qint64>(sizeof sessionId));
    if (written != static_cast<qint64>(sizeof sessionId)) {
        return fail(
            socket,
            QStringLiteral("SensorFW data socket session ID was not sent"));
    }
    socket->flush();
    while (socket->bytesToWrite() > 0 &&
           elapsed.elapsed() < SENSOR_DATA_HANDSHAKE_TIMEOUT_MS) {
        if (!socket->waitForBytesWritten(remainingTime()))
            break;
    }
    if (socket->bytesToWrite() > 0) {
        return fail(
            socket,
            QStringLiteral("SensorFW data socket session ID was not flushed"));
    }

    char tag = 0;
    qint64 tagBytes = 0;
    while (tagBytes == 0 &&
           elapsed.elapsed() < SENSOR_DATA_HANDSHAKE_TIMEOUT_MS &&
           socket->state() == QLocalSocket::ConnectedState) {
        tagBytes = socket->read(&tag, 1);
        if (tagBytes == 0 &&
            !socket->waitForReadyRead(remainingTime())) {
            break;
        }
    }
    if (tagBytes != 1) {
        return fail(
            socket,
            QStringLiteral("SensorFW data socket tag was not received"));
    }
    if (tag != '\n') {
        return fail(
            socket,
            QStringLiteral("SensorFW data socket tag is invalid"));
    }

    if (socket->state() != QLocalSocket::ConnectedState) {
        return fail(
            socket,
            QStringLiteral("SensorFW data socket closed during handshake"));
    }
    // The tag/session ID only binds the data socket. Sensor activation is still
    // the responsibility of the following D-Bus start call.
    return socket;
}

void SensorFwBackend::monitorSensorDataSocket(
    const QString &sensorId, SensorSession *session)
{
    if (!session || !session->dataSocket ||
        session->dataSignalsConnected) {
        return;
    }
    QLocalSocket *socket = session->dataSocket;
    const int sessionId = session->sessionId;
    session->dataSignalsConnected = true;
    connect(socket, &QLocalSocket::readyRead, this,
            [this, sensorId, sessionId]() {
        drainSensorDataSocket(sensorId, sessionId);
    });
    connect(socket, &QLocalSocket::disconnected, this,
            [this, sensorId, sessionId]() {
        onSensorDataSocketLost(
            sensorId, sessionId,
            QStringLiteral("sensorfw_data_socket_disconnected"));
    });
    connect(
        socket,
#if QT_VERSION >= QT_VERSION_CHECK(5, 15, 0)
        &QLocalSocket::errorOccurred,
#else
        QOverload<QLocalSocket::LocalSocketError>::of(&QLocalSocket::error),
#endif
        this,
        [this, sensorId, sessionId, socket](
            QLocalSocket::LocalSocketError) {
            onSensorDataSocketLost(
                sensorId, sessionId,
                QStringLiteral("sensorfw_data_socket_error: %1")
                    .arg(socket->errorString()));
        });
    if (socket->bytesAvailable() > 0)
        drainSensorDataSocket(sensorId, sessionId);
    if (socket->state() != QLocalSocket::ConnectedState) {
        onSensorDataSocketLost(
            sensorId, sessionId,
            QStringLiteral("sensorfw_data_socket_not_connected"));
    }
}

void SensorFwBackend::disconnectSensorDataSocket(
    SensorSession *session)
{
    if (!session || !session->dataSocket)
        return;
    QLocalSocket *socket = session->dataSocket;
    socket->disconnect(this);
    socket->abort();
    socket->deleteLater();
    session->dataSocket = nullptr;
    session->dataSignalsConnected = false;
}

QList<SensorFwTimedXyz> SensorFwBackend::parseAccelerometerData(
    QByteArray *remainder, const char *data, int length) const
{
    QList<SensorFwTimedXyz> samples;
    if (!remainder || !data || length <= 0)
        return samples;
    remainder->append(data, length);
    const int headerSize = static_cast<int>(sizeof(quint32));
    const int recordSize = static_cast<int>(sizeof(SensorFwTimedXyz));
    while (remainder->size() >= headerSize) {
        quint32 count = 0;
        std::memcpy(&count, remainder->constData(), sizeof count);
        if (count == 0) {
            remainder->remove(0, headerSize);
            continue;
        }
        if (count > 256 ||
            count > static_cast<quint32>(
                (SENSOR_DATA_DRAIN_BYTES * 2) / recordSize)) {
            remainder->clear();
            return samples;
        }
        const int frameSize =
            headerSize + static_cast<int>(count) * recordSize;
        if (remainder->size() < frameSize)
            break;
        for (quint32 index = 0; index < count; ++index) {
            SensorFwTimedXyz sample;
            std::memcpy(
                &sample,
                remainder->constData() +
                    headerSize + index * recordSize,
                static_cast<size_t>(recordSize));
            samples.append(sample);
        }
        remainder->remove(0, frameSize);
    }
    return samples;
}

void SensorFwBackend::drainSensorDataSocket(
    const QString &sensorId, int sessionId)
{
    auto it = m_activeSensors.find(sensorId);
    if (it == m_activeSensors.end() ||
        it->sessionId != sessionId || !it->dataSocket) {
        return;
    }
    char buffer[SENSOR_DATA_DRAIN_BYTES];
    QLocalSocket *socket = it->dataSocket;
    const bool accelerometer =
        sensorId == sensorIdFor(QStringLiteral("accelerometer"));
    QList<SensorFwTimedXyz> accelerometerSamples;
    for (int chunk = 0;
         chunk < SENSOR_DATA_DRAIN_CHUNKS &&
             socket->bytesAvailable() > 0;
         ++chunk) {
        const qint64 bytes = socket->read(
            buffer,
            qMin<qint64>(
                static_cast<qint64>(sizeof buffer),
                socket->bytesAvailable()));
        if (bytes <= 0) {
            break;
        }
        if (!accelerometer)
            continue;
        it = m_activeSensors.find(sensorId);
        if (it == m_activeSensors.end() ||
            it->sessionId != sessionId || !it->dataSocket) {
            return;
        }
        accelerometerSamples.append(parseAccelerometerData(
            &it->dataRemainder, buffer, static_cast<int>(bytes)));
    }
    for (const SensorFwTimedXyz &sample : accelerometerSamples)
        processAccelerometerSample(
            sample.timestamp, sample.x, sample.y, sample.z);
}

bool SensorFwBackend::releaseSensorSession(
    const QString &sensorId, int sessionId,
    const QSharedPointer<SensorFwDbusEndpoint> &manager)
{
    if (!manager || !manager->isValid() ||
        sessionId < 0) {
        return false;
    }
    const QDBusReply<bool> reply = manager->call(
        QStringLiteral("releaseSensor"),
        QVariantList{
            sensorId,
            sessionId,
            static_cast<qlonglong>(
                QCoreApplication::applicationPid())
        });
    return reply.isValid() && reply.value();
}

bool SensorFwBackend::discardSensorSession(
    const QString &sensorId, const QString &reason,
    bool stopSession)
{
    auto it = m_activeSensors.find(sensorId);
    if (it == m_activeSensors.end())
        return false;
    SensorSession session = it.value();
    m_activeSensors.erase(it);
    disconnectSensorSignals(session);
    if (session.dataSocket)
        session.dataSocket->disconnect(this);

    bool stopped = !stopSession;
    if (stopSession) {
        const QDBusMessage reply = callSensor(
            session.interface, QStringLiteral("stop"),
            QVariantList{session.sessionId});
        stopped = reply.type() == QDBusMessage::ReplyMessage;
        if (!stopped) {
            qWarning().noquote()
                << "SensorFW: failed to stop discarded sensor"
                << sensorId << ":" << reply.errorMessage();
        }
    }
    // SensorFW's release removes the socket/session but does not stop a running channel.
    const bool released =
        stopped && releaseSensorSession(sensorId, session.sessionId, session.manager);
    disconnectSensorDataSocket(&session);
    if (!released) {
        m_socketAttachBlocked.insert(sensorId);
        qWarning().noquote()
            << "SensorFW: release did not confirm session"
            << session.sessionId << "for" << sensorId;
        emit sensorError(sensorId, QStringLiteral("sensorfw_session_release_unconfirmed"));
    }
    if (sensorId == sensorIdFor(QStringLiteral("heart_rate")))
        m_heartRateSignalPending = false;
    emit sensorError(sensorId, reason);
    return released;
}

void SensorFwBackend::onSensorDataSocketLost(
    const QString &sensorId, int sessionId, const QString &reason)
{
    auto it = m_activeSensors.find(sensorId);
    if (it == m_activeSensors.end() ||
        it->sessionId != sessionId) {
        return;
    }
    const bool restart = it->running;
    const int intervalMs = it->currentInterval;
    const bool standbyOverride = it->standbyOverride;
    const quint64 backendGeneration = m_backendGeneration;
    const bool mayRecover =
        restart && m_sensorfwAvailable && !m_socketRecoveryAttempted.contains(sensorId);
    if (mayRecover)
        m_socketRecoveryQueued.insert(sensorId);
    const bool released = discardSensorSession(sensorId, reason, restart);
    if (backendGeneration != m_backendGeneration)
        return;
    if (!released || !restart || !m_sensorfwAvailable) {
        m_socketRecoveryQueued.remove(sensorId);
        return;
    }
    if (!mayRecover) {
        m_socketAttachBlocked.insert(sensorId);
        emit sensorError(sensorId,
                         QStringLiteral("sensorfw_data_socket_reattach_exhausted"));
        return;
    }
    if (!m_socketRecoveryQueued.contains(sensorId))
        return;
    m_socketRecoveryAttempted.insert(sensorId);
    QTimer::singleShot(0, this,
        [this, sensorId, intervalMs, standbyOverride,
         backendGeneration]() {
            if (backendGeneration != m_backendGeneration ||
                !m_socketRecoveryQueued.remove(sensorId)) {
                return;
            }
            if (!startSensor(sensorId, intervalMs, standbyOverride)) {
                m_socketAttachBlocked.insert(sensorId);
                emit sensorError(
                    sensorId, QStringLiteral("sensorfw_data_socket_reattach_failed"));
            }
        });
}

bool SensorFwBackend::connectSensorSignals(
    SensorSession *session, const QString &sensorId)
{
    if (!session || !session->interface ||
        !session->interface->isValid()) {
        return false;
    }
    if (session->signalsConnected)
        return true;
    QString signal;
    const char *slot = nullptr;
    if (sensorId == sensorIdFor(QStringLiteral("heart_rate"))) {
        signal = QStringLiteral("HeartRateChanged");
        slot = SLOT(onHeartRateChanged(SensorFwHeartRate));
    } else if (sensorId == sensorIdFor(QStringLiteral("step_count"))) {
        signal = QStringLiteral("StepCounterChanged");
        slot = SLOT(onStepCounterChanged(SensorFwTimedUnsigned));
    } else {
        session->signalsConnected = true;
        return true;
    }

    const bool connected = session->interface->connection().connect(
        session->interface->service(), session->interface->path(),
        session->interface->interface(), signal, this, slot);
    if (!connected) {
        emit sensorError(
            sensorId == sensorIdFor(QStringLiteral("step_count"))
                ? QStringLiteral("step_count") : QStringLiteral("heart_rate"),
            signal + QStringLiteral(" subscription failed"));
        return false;
    }
    session->signalsConnected = true;
    return true;
}

void SensorFwBackend::disconnectSensorSignals(
    const SensorSession &session)
{
    if (!session.signalsConnected || !session.interface) {
        return;
    }
    if (session.sensorId == sensorIdFor(QStringLiteral("heart_rate"))) {
        session.interface->connection().disconnect(
            session.interface->service(), session.interface->path(),
            session.interface->interface(), QStringLiteral("HeartRateChanged"),
            this, SLOT(onHeartRateChanged(SensorFwHeartRate)));
    } else if (session.sensorId == sensorIdFor(QStringLiteral("step_count"))) {
        session.interface->connection().disconnect(
            session.interface->service(), session.interface->path(),
            session.interface->interface(), QStringLiteral("StepCounterChanged"),
            this, SLOT(onStepCounterChanged(SensorFwTimedUnsigned)));
    }
}

bool SensorFwBackend::startSensor(const QString &sensorId, int intervalMs,
                                  bool standbyOverride)
{
    m_socketRecoveryQueued.remove(sensorId);
    if (!m_sensorfwAvailable) {
        qWarning() << "SensorFW not available, cannot start sensor" << sensorId;
        return false;
    }
    if (m_socketAttachBlocked.contains(sensorId)) {
        emit sensorError(
            sensorId,
            QStringLiteral("sensorfw_data_socket_unavailable"));
        return false;
    }

    if (!ensureSensorSession(sensorId)) {
        emit sensorError(sensorId, QStringLiteral("Failed to get sensor session"));
        return false;
    }

    SensorSession &trackedSession = m_activeSensors[sensorId];
    const int sessionId = trackedSession.sessionId;
    const auto session = trackedSession.interface;
    if (!connectSensorSignals(&trackedSession, sensorId)) {
        discardSensorSession(
            sensorId,
            QStringLiteral("sensor signal subscription failed"),
            false);
        return false;
    }

    if (trackedSession.running && trackedSession.currentInterval == intervalMs &&
        trackedSession.standbyOverride == standbyOverride)
        return true;

    if (!trackedSession.running) {
        if (sensorId == sensorIdFor(QStringLiteral("heart_rate")))
            markHeartRateSessionStarted();
        else if (sensorId == sensorIdFor(QStringLiteral("barometer")))
            markBarometerSessionStarted();
        else if (sensorId == sensorIdFor(QStringLiteral("accelerometer")))
            markAccelerometerSessionStarted();
        QDBusMessage startReply = callSensor(
            session, QStringLiteral("start"), QVariantList{sessionId});
        if (startReply.type() == QDBusMessage::ErrorMessage) {
            discardSensorSession(
                sensorId, startReply.errorMessage(), true);
            return false;
        }
        auto active = m_activeSensors.find(sensorId);
        if (active == m_activeSensors.end() ||
            active->sessionId != sessionId) {
            return false;
        }
        active->running = true;
    }

    auto active = m_activeSensors.find(sensorId);
    if (active == m_activeSensors.end() ||
        active->sessionId != sessionId) {
        return false;
    }
    if (active->standbyOverride != standbyOverride) {
        // Only a health/workout lease overrides SensorFW's display-off standby.
        const QDBusReply<bool> overrideReply = callSensor(
            session, QStringLiteral("setStandbyOverride"),
            QVariantList{sessionId, standbyOverride});
        if (!overrideReply.isValid() || !overrideReply.value()) {
            discardSensorSession(
                sensorId,
                QStringLiteral("SensorFW standby override rejected"),
                true);
            return false;
        }
        active = m_activeSensors.find(sensorId);
        if (active == m_activeSensors.end() ||
            active->sessionId != sessionId) {
            return false;
        }
        active->standbyOverride = standbyOverride;
    }

    // start(sessionId) installs the default interval; apply the lease after it.
    const QDBusMessage intervalReply = callSensor(
        session, QStringLiteral("setInterval"), QVariantList{sessionId, intervalMs});
    if (intervalReply.type() == QDBusMessage::ErrorMessage) {
        discardSensorSession(
            sensorId, intervalReply.errorMessage(), true);
        return false;
    }
    active = m_activeSensors.find(sensorId);
    if (active == m_activeSensors.end() ||
        active->sessionId != sessionId) {
        return false;
    }
    active->currentInterval = intervalMs;
    monitorSensorDataSocket(sensorId, &active.value());
    const auto ready = m_activeSensors.constFind(sensorId);
    if (ready == m_activeSensors.constEnd() ||
        ready->sessionId != sessionId ||
        !ready->dataSocket ||
        ready->dataSocket->state() != QLocalSocket::ConnectedState) {
        return false;
    }
    m_socketAttachBlocked.remove(sensorId);

    qDebug() << "Started sensor" << sensorId << "with interval" << intervalMs << "ms";
    return true;
}

bool SensorFwBackend::stopSensor(const QString &sensorId)
{
    m_socketRecoveryQueued.remove(sensorId);
    if (!m_activeSensors.contains(sensorId)) {
        // Not running, nothing to do
        return true;
    }

    SensorSession &session = m_activeSensors[sensorId];
    if (session.running &&
        session.interface && session.interface->isValid()) {
        QDBusMessage reply = callSensor(
            session.interface, QStringLiteral("stop"),
            QVariantList{session.sessionId});
        if (reply.type() == QDBusMessage::ErrorMessage) {
            qWarning() << "Failed to stop sensor" << sensorId << ":" << reply.errorMessage();
            emit sensorError(sensorId, reply.errorMessage());
            return false;
        }
        // SensorFW stop removes the session's interval and standby requests.
        session.running = false;
        session.currentInterval = 0;
        session.standbyOverride = false;
    }
    if (sensorId == sensorIdFor(QStringLiteral("heart_rate")))
        m_heartRateSignalPending = false;

    // SensorFW sessions belong to this D-Bus client. Keep the stopped session
    // dormant for reuse; SensorFW drops it when this process disconnects.
    qDebug() << "Stopped sensor" << sensorId;
    return true;
}

bool SensorFwBackend::ensureSensorSession(const QString &sensorId)
{
    // Check if we already have a session
    const auto existing = m_activeSensors.constFind(sensorId);
    if (existing != m_activeSensors.constEnd()) {
        if (existing->dataSocket &&
            existing->dataSocket->state() == QLocalSocket::ConnectedState &&
            existing->interface && existing->interface->isValid()) {
            return true;
        }
        if (!discardSensorSession(
                sensorId, QStringLiteral("sensorfw_data_socket_not_connected"),
                existing->running)) {
            return false;
        }
    }

    // Create new session via SensorManager
    const QSharedPointer<SensorFwDbusEndpoint> requestedManager =
        m_sensorManager;
    if (!requestedManager || !requestedManager->isValid()) {
        qWarning() << "SensorManager not available";
        return false;
    }

    QDBusReply<bool> loadReply =
        requestedManager->call(
            QStringLiteral("loadPlugin"), QVariantList{sensorId});
    if (!loadReply.isValid() || !loadReply.value()) {
        qWarning() << "Failed to load sensor plugin" << sensorId
                   << ":" << (loadReply.isValid()
                       ? QStringLiteral("rejected")
                       : loadReply.error().message());
        return false;
    }

    QDBusReply<int> requestReply = requestedManager->call(
        QStringLiteral("requestSensor"),
        QVariantList{
            sensorId,
            static_cast<qlonglong>(QCoreApplication::applicationPid())
        });
    if (!requestReply.isValid() || requestReply.value() < 0) {
        if (!requestReply.isValid())
            m_socketAttachBlocked.insert(sensorId);
        qWarning() << "Failed to request sensor session" << sensorId
                   << ":" << (requestReply.isValid()
                       ? QStringLiteral("not registered")
                       : requestReply.error().message());
        return false;
    }

    const int requestedSessionId = requestReply.value();
    QString socketError;
    QLocalSocket *requestedSocket =
        attachSensorDataSocket(requestedManager->service(), requestedSessionId, &socketError);
    if (!requestedSocket) {
        m_socketAttachBlocked.insert(sensorId);
        qWarning().noquote()
            << "SensorFW: data socket attach failed for"
            << sensorId << ":" << socketError;
        emit sensorError(
            sensorId,
            QStringLiteral("sensorfw_data_socket_unavailable"));
        if (!releaseSensorSession(
                sensorId, requestedSessionId, requestedManager)) {
            qWarning().noquote()
                << "SensorFW: failed to release unbound session"
                << requestedSessionId << "for" << sensorId;
        }
        return false;
    }
    const QString sessionPath =
        SENSOR_MANAGER_PATH + QStringLiteral("/") + sensorId;
    SensorSession session;
    session.interface = QSharedPointer<SensorFwDbusEndpoint>::create(
        requestedManager->service(),
        sessionPath,
        sensorInterfaceFor(sensorId),
        m_sensorConnection,
        SENSOR_OPERATION_TIMEOUT_MS);

    session.manager = requestedManager;
    session.sensorId = sensorId;
    session.sessionId = requestedSessionId;
    session.dataSocket = requestedSocket;
    m_activeSensors.insert(sensorId, session);
    if (!session.interface->isValid()) {
        discardSensorSession(sensorId,
            QStringLiteral("sensorfw_data_session_interface_invalid"), false);
        return false;
    }
    return true;
}

bool SensorFwBackend::startGpsContinuous()
{
    if (!stopGps())
        return false;
    m_gpsRequestedIntervalMs = 1000;
    m_gpsActiveInCycle = startGpsClient();
    if (!m_gpsActiveInCycle) {
        m_gpsRequestedIntervalMs = 0;
        return false;
    }
    qDebug() << "GPS started in continuous mode";
    return true;
}

bool SensorFwBackend::startGpsClient()
{
    if (!m_geoclueManager || !m_geoclueManager->isValid()) {
        m_geoclueManager = QSharedPointer<QDBusInterface>::create(
            QStringLiteral("org.freedesktop.GeoClue2"),
            QStringLiteral("/org/freedesktop/GeoClue2/Manager"),
            QStringLiteral("org.freedesktop.GeoClue2.Manager"),
            QDBusConnection::systemBus()
        );
    }

    if (!m_geoclueManager->isValid()) {
        qWarning() << "GeoClue2 not available:" << m_geoclueManager->lastError().message();
        emit sensorError(QStringLiteral("gps"), QStringLiteral("GeoClue2 not available"));
        return false;
    }

    // Get client
    QDBusReply<QDBusObjectPath> clientReply = m_geoclueManager->call(QStringLiteral("GetClient"));
    if (!clientReply.isValid()) {
        const QString error = clientReply.error().message();
        qWarning() << "Failed to get GeoClue2 client:" << error;
        emit sensorError(QStringLiteral("gps"), error);
        return false;
    }

    QString clientPath = clientReply.value().path();
    m_geoclueClient = QSharedPointer<QDBusInterface>::create(
        QStringLiteral("org.freedesktop.GeoClue2"),
        clientPath,
        QStringLiteral("org.freedesktop.GeoClue2.Client"),
        QDBusConnection::systemBus()
    );

    if (!m_geoclueClient->isValid()) {
        const QString error =
            m_geoclueClient->lastError().message();
        qWarning() << "Failed to create GeoClue2 client interface:" << error;
        emit sensorError(QStringLiteral("gps"), error);
        return false;
    }

    m_geoclueClientPath = clientPath;
    const bool connected = QDBusConnection::systemBus().connect(
        QStringLiteral("org.freedesktop.GeoClue2"),
        clientPath,
        QStringLiteral("org.freedesktop.GeoClue2.Client"),
        QStringLiteral("LocationUpdated"),
        this,
        SLOT(onLocationUpdated(QDBusObjectPath,QDBusObjectPath)));
    if (!connected) {
        qWarning() << "Failed to connect GeoClue2 LocationUpdated signal";
        emit sensorError(
            QStringLiteral("gps"),
            QStringLiteral("LocationUpdated subscription failed"));
        m_geoclueClient.clear();
        m_geoclueClientPath.clear();
        return false;
    }

    m_geoclueClient->setProperty(
        "DesiredAccuracyLevel", static_cast<quint32>(8));
    markGpsSessionStarted();
    QDBusMessage startMessage = QDBusMessage::createMethodCall(
        m_geoclueClient->service(), m_geoclueClient->path(),
        m_geoclueClient->interface(), QStringLiteral("Start"));
    const QDBusMessage startReply =
        QDBusConnection::systemBus().call(startMessage, QDBus::Block, 3000);
    if (startReply.type() == QDBusMessage::ErrorMessage) {
        const QString error = startReply.errorMessage();
        qWarning() << "Failed to start GPS:" << error;
        emit sensorError(QStringLiteral("gps"), error);
        QDBusConnection::systemBus().disconnect(
            QStringLiteral("org.freedesktop.GeoClue2"),
            m_geoclueClientPath,
            QStringLiteral("org.freedesktop.GeoClue2.Client"),
            QStringLiteral("LocationUpdated"),
            this,
            SLOT(onLocationUpdated(QDBusObjectPath,QDBusObjectPath)));
        m_geoclueClient.clear();
        m_geoclueClientPath.clear();
        return false;
    }
    return true;
}

bool SensorFwBackend::startGpsPeriodic(int intervalMs)
{
    if (intervalMs < 15000)
        return false;
    if (!stopGps())
        return false;
    m_gpsRequestedIntervalMs = intervalMs;
    m_gpsActiveInCycle = startGpsClient();
    if (!m_gpsActiveInCycle) {
        m_gpsRequestedIntervalMs = 0;
        return false;
    }
    m_gpsOffTimer->start();
    qDebug() << "GPS started in periodic mode with interval"
             << intervalMs << "ms";
    return true;
}

bool SensorFwBackend::stopGps()
{
    m_gpsPeriodicTimer->stop();
    m_gpsOffTimer->stop();
    m_gpsRequestedIntervalMs = 0;
    const bool stopped = stopGpsClient();
    if (stopped)
        m_gpsActiveInCycle = false;
    return stopped;
}

bool SensorFwBackend::stopGpsClient()
{
    if (m_forceGpsStopFailure) {
        m_forceGpsStopFailure = false;
        m_gpsStopPending = true;
        if (!m_gpsStopRetryTimer->isActive())
            m_gpsStopRetryTimer->start();
        emit sensorError(
            QStringLiteral("gps"), QStringLiteral("stop-not-confirmed"));
        return false;
    }
    if (m_geoclueClient && m_geoclueClient->isValid()) {
        QDBusMessage stopMessage = QDBusMessage::createMethodCall(
            m_geoclueClient->service(), m_geoclueClient->path(),
            m_geoclueClient->interface(), QStringLiteral("Stop"));
        const QDBusMessage stopReply =
            QDBusConnection::systemBus().call(
                stopMessage, QDBus::Block, 3000);
        if (stopReply.type() == QDBusMessage::ErrorMessage) {
            const QString error = stopReply.errorMessage();
            qWarning() << "Failed to stop GPS:" << error;
            emit sensorError(QStringLiteral("gps"), error);
            m_gpsStopPending = true;
            if (!m_gpsStopRetryTimer->isActive())
                m_gpsStopRetryTimer->start();
            return false;
        }
    }
    if (!m_geoclueClientPath.isEmpty()) {
        QDBusConnection::systemBus().disconnect(
            QStringLiteral("org.freedesktop.GeoClue2"),
            m_geoclueClientPath,
            QStringLiteral("org.freedesktop.GeoClue2.Client"),
            QStringLiteral("LocationUpdated"),
            this,
            SLOT(onLocationUpdated(QDBusObjectPath,QDBusObjectPath)));
    }
    m_geoclueClient.clear();
    m_geoclueClientPath.clear();
    m_gpsStopPending = false;
    m_gpsStopRetryTimer->stop();
    return true;
}

void SensorFwBackend::onLocationUpdated(
    const QDBusObjectPath &, const QDBusObjectPath &newLocation)
{
    if (m_gpsRequestedIntervalMs <= 0 ||
        m_geoclueClientPath.isEmpty() ||
        newLocation.path().isEmpty() ||
        newLocation.path() == QLatin1String("/")) {
        return;
    }

    QSharedPointer<QDBusInterface> location =
        QSharedPointer<QDBusInterface>::create(
            QStringLiteral("org.freedesktop.GeoClue2"),
            newLocation.path(),
            QStringLiteral("org.freedesktop.GeoClue2.Location"),
            QDBusConnection::systemBus());
    double latitude = 0.0;
    double longitude = 0.0;
    double altitude = 0.0;
    double accuracy = 0.0;
    qint64 sourceTimestampMs = 0;
    if (!readDoubleProperty(location, QStringLiteral("Latitude"), &latitude) ||
        !readDoubleProperty(location, QStringLiteral("Longitude"), &longitude) ||
        !readDoubleProperty(location, QStringLiteral("Altitude"), &altitude) ||
        !readDoubleProperty(location, QStringLiteral("Accuracy"), &accuracy) ||
        !readLocationTimestamp(location, &sourceTimestampMs)) {
        SensorReading reading;
        reading.source = QStringLiteral("geoclue2");
        reading.backendGeneration = m_backendGeneration;
        reading.sessionMarker = m_gpsSessionMarker;
        reading.fault = QStringLiteral("location_read_failed");
        m_lastGpsReading = reading;
        emit sensorError(QStringLiteral("gps"), reading.fault);
        return;
    }

    m_lastGpsReading = gpsReadingFromValues(
        latitude, longitude, altitude, accuracy, sourceTimestampMs,
        QDateTime::currentMSecsSinceEpoch());
    if (!m_lastGpsReading.valid)
        emit sensorError(QStringLiteral("gps"), m_lastGpsReading.fault);
}

void SensorFwBackend::onGpsTimerTick()
{
    if (m_gpsRequestedIntervalMs <= 0 || m_gpsActiveInCycle)
        return;
    m_gpsActiveInCycle = startGpsClient();
    if (!m_gpsActiveInCycle) {
        m_gpsPeriodicTimer->start(5000);
        return;
    }
    m_gpsOffTimer->start();
}

void SensorFwBackend::onGpsOffTimer()
{
    if (m_gpsRequestedIntervalMs <= 0)
        return;
    if (!stopGpsClient())
        return;
    m_gpsActiveInCycle = false;
    m_gpsPeriodicTimer->start(
        qMax(1000, m_gpsRequestedIntervalMs - 10000));
}

void SensorFwBackend::retryGpsStop()
{
    if (!m_gpsStopPending)
        return;
    if (!stopGpsClient())
        return;
    m_gpsActiveInCycle = false;
    if (m_gpsRequestedIntervalMs > 0) {
        m_gpsPeriodicTimer->start(
            qMax(1000, m_gpsRequestedIntervalMs - 10000));
    }
}

int SensorFwBackend::getAccelGyroInterval(SensorMode mode) const
{
    switch (mode) {
    case SensorMode::Low:     return 200;  // 5 Hz
    case SensorMode::Medium:  return 40;   // 25 Hz
    case SensorMode::High:    return 20;   // 50 Hz
    case SensorMode::Workout: return 10;   // 100 Hz (max)
    case SensorMode::Off:
    default:                  return 1000;
    }
}

int SensorFwBackend::getHeartRateInterval(SensorMode mode) const
{
    switch (mode) {
    case SensorMode::Low:     return 1800000; // 30 minutes
    case SensorMode::Medium:  return 300000;  // 5 minutes
    case SensorMode::High:    return 60000;   // 1 minute
    case SensorMode::Workout: return 1000;    // Continuous (1 second)
    case SensorMode::Off:
    default:                  return 1800000;
    }
}

int SensorFwBackend::getBarometerInterval(BaroMode mode) const
{
    switch (mode) {
    case BaroMode::Low:  return 600000; // 10 minutes
    case BaroMode::High: return 60000;  // 1 minute
    case BaroMode::Off:
    default:             return 600000;
    }
}

int SensorFwBackend::getAmbientLightInterval(AmbientLightMode mode) const
{
    switch (mode) {
    case AmbientLightMode::Low:  return 30000; // 30 seconds
    case AmbientLightMode::High: return 5000;  // 5 seconds
    case AmbientLightMode::Off:
    default:                     return 30000;
    }
}

bool SensorFwBackend::isNightTime() const
{
    QTime now = QTime::currentTime();
    // Night hours: 22:00 to 06:00
    return now >= QTime(22, 0) || now < QTime(6, 0);
}
