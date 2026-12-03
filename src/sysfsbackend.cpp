#include "sysfsbackend.h"
#include <QDir>
#include <QFile>
#include <QTextStream>
#include <QDebug>

SysfsBackend::SysfsBackend(QObject *parent)
    : SensorController(parent)
{
    discoverSensors();
}

SysfsBackend::~SysfsBackend()
{
}

void SysfsBackend::discoverSensors()
{
    // Discover IIO devices
    QStringList iioDevices = findIioDevices();
    
    for (const QString &devicePath : iioDevices) {
        QString namePath = devicePath + "/name";
        QString name = readSysfsNode(namePath).trimmed().toLower();
        
        if (name.isEmpty()) {
            continue;
        }
        
        SysfsNode node;
        node.path = devicePath;
        node.available = true;
        
        // Try common enable paths
        QStringList enablePaths = {
            devicePath + "/enable",
            devicePath + "/power/control",
            devicePath + "/buffer/enable"
        };
        
        for (const QString &enablePath : enablePaths) {
            if (QFile::exists(enablePath)) {
                node.enablePath = enablePath;
                break;
            }
        }
        
        // Map IIO device names to our sensor names
        if (name.contains("accel")) {
            m_sensors["accelerometer"] = node;
            qDebug() << "SysfsBackend: Found accelerometer at" << devicePath;
        } else if (name.contains("gyro")) {
            m_sensors["gyroscope"] = node;
            qDebug() << "SysfsBackend: Found gyroscope at" << devicePath;
        } else if (name.contains("magn") || name.contains("compass")) {
            m_sensors["compass"] = node;
            qDebug() << "SysfsBackend: Found compass at" << devicePath;
        } else if (name.contains("pressure") || name.contains("baro")) {
            m_sensors["barometer"] = node;
            qDebug() << "SysfsBackend: Found barometer at" << devicePath;
        } else if (name.contains("light") || name.contains("als")) {
            m_sensors["ambient_light"] = node;
            qDebug() << "SysfsBackend: Found ambient light sensor at" << devicePath;
        }
    }
    
    QString hostname;
    QFile hostnameFile(QStringLiteral("/etc/hostname"));
    if (hostnameFile.open(QIODevice::ReadOnly | QIODevice::Text)) {
        hostname = QString::fromLocal8Bit(hostnameFile.readAll().trimmed());
        hostnameFile.close();
    }

    // Beluga PPG is SensorFW/vendor-HAL backed. Do not reinterpret any
    // unrelated sysfs value as heart rate on that platform.
    if (hostname != QLatin1String("beluga")) {
        QStringList hrPaths = {
            "/sys/class/misc/heartrate",
            "/sys/devices/virtual/misc/heartrate",
            "/sys/class/heart_rate/device"
        };

        for (const QString &hrPath : hrPaths) {
            if (QFile::exists(hrPath)) {
                SysfsNode node;
                node.path = hrPath;
                node.available = true;

                if (QFile::exists(hrPath + "/enable")) {
                    node.enablePath = hrPath + "/enable";
                }

                m_sensors["heart_rate"] = node;
                qDebug() << "SysfsBackend: Found heart rate sensor at" << hrPath;
                break;
            }
        }
    }
    
    // GPS is typically a character device, not sysfs
    // Check for common GPS device nodes
    QStringList gpsDevices = {
        "/dev/gps0",
        "/dev/ttymxc2",  // Common on some smartwatches
        "/dev/ttyUSB0"
    };
    
    for (const QString &gpsDevice : gpsDevices) {
        if (QFile::exists(gpsDevice)) {
            SysfsNode node;
            node.path = gpsDevice;
            node.available = true;
            // GPS doesn't have a simple enable file
            m_sensors["gps"] = node;
            qDebug() << "SysfsBackend: Found GPS device at" << gpsDevice;
            break;
        }
    }
    
    if (m_sensors.isEmpty()) {
        qWarning() << "SysfsBackend: No sensors found via sysfs";
    }
}

QStringList SysfsBackend::findIioDevices()
{
    QStringList devices;
    
    // Check /sys/bus/iio/devices/
    QDir iioDir("/sys/bus/iio/devices");
    if (iioDir.exists()) {
        QStringList entries = iioDir.entryList(QStringList() << "iio:device*", QDir::Dirs);
        for (const QString &entry : entries) {
            devices.append(iioDir.absoluteFilePath(entry));
        }
    }
    
    // Also check /sys/class/iio/
    QDir classDir("/sys/class/iio");
    if (classDir.exists()) {
        QStringList entries = classDir.entryList(QStringList() << "iio:device*", QDir::Dirs | QDir::NoDotAndDotDot);
        for (const QString &entry : entries) {
            QString path = classDir.absoluteFilePath(entry);
            if (!devices.contains(path)) {
                devices.append(path);
            }
        }
    }
    
    return devices;
}

QString SysfsBackend::findIioDeviceByName(const QString &name)
{
    QStringList devices = findIioDevices();
    
    for (const QString &devicePath : devices) {
        QString namePath = devicePath + "/name";
        QString deviceName = readSysfsNode(namePath).trimmed().toLower();
        
        if (deviceName.contains(name.toLower())) {
            return devicePath;
        }
    }
    
    return QString();
}

bool SysfsBackend::applyConfig(const SensorConfig &config,
                              const QSet<QString> &leasedSensors)
{
    qDebug() << "SysfsBackend: Applying sensor configuration";
    
    bool success = true;
    
    const auto apply = [this, &leasedSensors](const QString &sensor, bool enable) {
        return leasedSensors.contains(sensor) || enableSensor(sensor, enable);
    };
    success &= apply(QStringLiteral("accelerometer"), config.accelerometer != SensorMode::Off);
    success &= apply(QStringLiteral("gyroscope"), config.gyroscope != SensorMode::Off);
    success &= apply(QStringLiteral("heart_rate"), config.heart_rate != SensorMode::Off);
    success &= apply(QStringLiteral("barometer"), config.barometer != BaroMode::Off);
    success &= apply(QStringLiteral("compass"), config.compass != CompassMode::Off);
    success &= apply(QStringLiteral("ambient_light"), config.ambient_light != AmbientLightMode::Off);
    
    // GPS - just log, can't control easily via sysfs
    if (config.gps != GpsMode::Off) {
        qDebug() << "SysfsBackend: GPS control not supported via sysfs, use geoclue2";
    }
    
    // HRV, SpO2 - log warnings
    if (config.hrv != HrvMode::Off) {
        qWarning() << "SysfsBackend: HRV control not supported via sysfs";
    }
    if (config.spo2 != Spo2Mode::Off) {
        qWarning() << "SysfsBackend: SpO2 control not supported via sysfs";
    }
    
    if (success) {
        m_currentConfig = config;
    }
    
    return success;
}

bool SysfsBackend::setSensorMode(const QString &sensorName, const QString &mode)
{
    qDebug() << "SysfsBackend: Setting sensor" << sensorName << "to mode" << mode;
    
    bool enable = (mode.toLower() != "off");
    bool result = enableSensor(sensorName, enable);
    
    if (result) {
        // Update current config
        if (sensorName == "accelerometer") {
            m_currentConfig.accelerometer = sensorModeFromString(mode);
        } else if (sensorName == "gyroscope") {
            m_currentConfig.gyroscope = sensorModeFromString(mode);
        } else if (sensorName == "heart_rate") {
            m_currentConfig.heart_rate = sensorModeFromString(mode);
        } else if (sensorName == "barometer") {
            m_currentConfig.barometer = baroModeFromString(mode);
        } else if (sensorName == "compass") {
            m_currentConfig.compass = compassModeFromString(mode);
        } else if (sensorName == "ambient_light") {
            m_currentConfig.ambient_light = ambientLightModeFromString(mode);
        } else if (sensorName == "gps") {
            m_currentConfig.gps = gpsModeFromString(mode);
        }
    }
    
    return result;
}

bool SysfsBackend::enableSensor(const QString &sensorName, bool enable)
{
    if (!m_sensors.contains(sensorName)) {
        qDebug() << "SysfsBackend: Sensor" << sensorName << "not available";
        return false;
    }
    
    const SysfsNode &node = m_sensors[sensorName];
    
    if (node.enablePath.isEmpty()) {
        qDebug() << "SysfsBackend: No enable path for sensor" << sensorName;
        // Not an error - sensor might always be on
        return true;
    }
    
    QString value = enable ? "1" : "0";
    bool result = writeSysfsNode(node.enablePath, value);
    
    if (result) {
        qDebug() << "SysfsBackend: Sensor" << sensorName << (enable ? "enabled" : "disabled");
    } else {
        qWarning() << "SysfsBackend: Failed to" << (enable ? "enable" : "disable") << "sensor" << sensorName;
        emit sensorError(sensorName, QString("Failed to write to %1").arg(node.enablePath));
    }
    
    return result;
}

bool SysfsBackend::writeSysfsNode(const QString &path, const QString &value)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        qWarning() << "SysfsBackend: Cannot open" << path << "for writing:" << file.errorString();
        return false;
    }
    
    QTextStream out(&file);
    out << value;
    file.close();
    
    if (file.error() != QFile::NoError) {
        qWarning() << "SysfsBackend: Error writing to" << path << ":" << file.errorString();
        return false;
    }
    
    return true;
}

QString SysfsBackend::readSysfsNode(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        return QString();
    }
    
    QTextStream in(&file);
    QString content = in.readAll();
    file.close();
    
    return content;
}

SensorConfig SysfsBackend::currentConfig() const
{
    return m_currentConfig;
}

bool SysfsBackend::isAvailable(const QString &sensorName) const
{
    return m_sensors.contains(sensorName) && m_sensors[sensorName].available;
}

QStringList SysfsBackend::availableSensors() const
{
    return m_sensors.keys();
}

SensorController::MotionGateCapabilities
SysfsBackend::motionGateCapabilities() const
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
SysfsBackend::lastMotionGateReading() const
{
    MotionGateReading reading;
    reading.source = MotionGateSource::ApRaw;
    reading.fault =
        QStringLiteral("ap_raw_motion_gate_unqualified");
    return reading;
}

int SysfsBackend::lastHeartRate() const
{
    // Beluga HR is SensorFW/binder backed. Sysfs does not expose a value here.
    return -1;
}

qint64 SysfsBackend::lastStepCount() const
{
    // Beluga's cumulative step counter is SensorFW/binder backed.
    return -1;
}

bool SysfsBackend::setSensorInterval(const QString &sensorName, int intervalMs)
{
    if (!m_sensors.contains(sensorName)) {
        qWarning() << "SysfsBackend: no exact-interval support for" << sensorName;
        return false;
    }

    if (intervalMs == 0) {
        bool profileEnabled = false;
        if (sensorName == QLatin1String("accelerometer"))
            profileEnabled = m_currentConfig.accelerometer != SensorMode::Off;
        else if (sensorName == QLatin1String("gyroscope"))
            profileEnabled = m_currentConfig.gyroscope != SensorMode::Off;
        else if (sensorName == QLatin1String("heart_rate"))
            profileEnabled = m_currentConfig.heart_rate != SensorMode::Off;
        else if (sensorName == QLatin1String("barometer"))
            profileEnabled = m_currentConfig.barometer != BaroMode::Off;
        else if (sensorName == QLatin1String("compass"))
            profileEnabled = m_currentConfig.compass != CompassMode::Off;
        else if (sensorName == QLatin1String("ambient_light"))
            profileEnabled =
                m_currentConfig.ambient_light != AmbientLightMode::Off;
        return enableSensor(sensorName, profileEnabled);
    }

    // IIO interval tuning is not implemented for this fallback. Leaving an
    // already-profile-enabled raw sensor running is safe, but claiming a new
    // exact interval would be false.
    if (intervalMs > 0) {
        qWarning() << "SysfsBackend: exact interval" << intervalMs
                   << "ms is unsupported for" << sensorName;
        return false;
    }
    return false;
}

int SysfsBackend::appliedIntervalMs(const QString &sensorName) const
{
    Q_UNUSED(sensorName);
    return 0;
}

SensorController::SensorReading SysfsBackend::lastHeartRateReading() const
{
    SensorReading result;
    result.source = backendName();
    result.fault = QStringLiteral("unsupported_on_beluga");
    return result;
}

SensorController::SensorReading SysfsBackend::lastStepCountReading() const
{
    SensorReading result;
    result.source = backendName();
    result.fault = QStringLiteral("unsupported_on_beluga");
    return result;
}
