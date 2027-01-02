#ifndef SENSORCONTROLLER_H
#define SENSORCONTROLLER_H

#include <QJsonObject>
#include <QObject>
#include <QSet>
#include <QString>
#include "profilemodel.h"

class SensorController : public QObject {
    Q_OBJECT
    Q_DISABLE_COPY(SensorController)

public:
    enum class MotionGateSource {
        Unknown,
        ApRaw,
        HubEvent,
        HubBatch,
        HardwareResident
    };

    struct MotionGateCapabilities {
        bool available = false;
        bool hardwareResident = false;
        bool retainedWhileApSuspended = false;
        bool lowPowerQualified = false;
        int maximumReadingAgeMs = 0;
        MotionGateSource source = MotionGateSource::Unknown;
        QString fault;

        bool qualifiedForSuspendGate() const;
        QJsonObject toJson() const;
    };

    struct MotionGateReading {
        bool valid = false;
        bool fresh = false;
        bool active = false;
        double confidence = 0.0;
        qint64 observedAtMs = 0;
        quint64 sequence = 0;
        quint64 backendGeneration = 0;
        MotionGateSource source = MotionGateSource::Unknown;
        QString fault;

        QJsonObject toJson() const;
    };

    struct SensorReading {
        bool valid = false;
        bool fresh = false;
        double value = 0.0;
        double latitude = 0.0;
        double longitude = 0.0;
        double altitude = 0.0;
        double accuracy = 0.0;
        double x = 0.0;
        double y = 0.0;
        double z = 0.0;
        int quality = -1;
        quint64 hardwareTimestampUs = 0;
        qint64 sourceTimestampMs = 0;
        qint64 observedAtMs = 0;
        quint64 sequence = 0;
        quint64 sessionMarker = 0;
        quint64 backendGeneration = 0;
        QString source;
        QString timestampOrigin;
        QString fault;
    };

    explicit SensorController(QObject *parent = nullptr);
    virtual ~SensorController();

    // Update base policy without changing channels the lease manager owns.
    virtual bool applyConfig(const SensorConfig &config,
                             const QSet<QString> &leasedSensors = {}) = 0;

    // Control individual sensors
    virtual bool setSensorMode(const QString &sensorName, const QString &mode) = 0;

    // Query current state
    virtual SensorConfig currentConfig() const = 0;
    virtual bool isAvailable(const QString &sensorName) const = 0;
    virtual QStringList availableSensors() const = 0;
    virtual MotionGateCapabilities motionGateCapabilities() const;
    virtual MotionGateReading lastMotionGateReading() const;
    virtual bool isReady() const = 0;
    virtual QString backendName() const = 0;
    virtual bool discoveryComplete() const { return true; }

    // Exact minimum interval requested by a lease. A zero interval restores
    // the active profile state for that sensor.
    virtual bool setSensorInterval(const QString &sensorName, int intervalMs) = 0;
    virtual int appliedIntervalMs(const QString &sensorName) const = 0;

    // Watch for the wrist being lifted, also while the panel is dark and the
    // system suspended.
    virtual bool setWristTilt(bool enabled)
    {
        return !enabled;
    }

    // Read last sensor value (returns -1 if unavailable)
    virtual int lastHeartRate() const = 0;
    virtual qint64 lastStepCount() const = 0;
    virtual SensorReading lastHeartRateReading() const = 0;
    virtual SensorReading lastStepCountReading() const = 0;
    virtual SensorReading lastAccelerometerReading() const
    {
        SensorReading reading;
        reading.source = backendName();
        reading.fault = QStringLiteral(
            "accelerometer_readback_unavailable");
        return reading;
    }
    virtual SensorReading lastGpsReading() const
    {
        SensorReading reading;
        reading.source = backendName();
        reading.fault = QStringLiteral("gps_readback_unavailable");
        return reading;
    }
    virtual SensorReading lastBarometerReading() const
    {
        SensorReading reading;
        reading.source = backendName();
        reading.fault = QStringLiteral("barometer_readback_unavailable");
        return reading;
    }

signals:
    void heartRateReadingAvailable(const SensorReading &reading);
    void stepCountReadingAvailable(const SensorReading &reading);
    void accelerometerReadingAvailable(
        const SensorReading &reading);
    void gpsReadingAvailable(const SensorReading &reading);
    void wristTilted();
    void sensorError(const QString &sensorName, const QString &error);
    void backendChanged(const QString &backendName);
    void discoveryFinished(bool available);
};

#endif // SENSORCONTROLLER_H
