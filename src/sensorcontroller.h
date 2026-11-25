#ifndef SENSORCONTROLLER_H
#define SENSORCONTROLLER_H

#include <QObject>
#include <QSet>
#include <QString>
#include "profilemodel.h"

class SensorController : public QObject {
    Q_OBJECT
    Q_DISABLE_COPY(SensorController)

public:
    struct SensorReading {
        bool valid = false;
        bool fresh = false;
        double value = 0.0;
        double latitude = 0.0;
        double longitude = 0.0;
        double altitude = 0.0;
        double accuracy = 0.0;
        int quality = -1;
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
    virtual bool isReady() const = 0;
    virtual QString backendName() const = 0;
    virtual bool discoveryComplete() const { return true; }

    // Exact minimum interval requested by a lease. A zero interval restores
    // the active profile state for that sensor.
    virtual bool setSensorInterval(const QString &sensorName, int intervalMs) = 0;
    virtual int appliedIntervalMs(const QString &sensorName) const = 0;

    // Read last sensor value (returns -1 if unavailable)
    virtual int lastHeartRate() const = 0;
    virtual qint64 lastStepCount() const = 0;
    virtual SensorReading lastHeartRateReading() const = 0;
    virtual SensorReading lastStepCountReading() const = 0;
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
    void sensorError(const QString &sensorName, const QString &error);
    void backendChanged(const QString &backendName);
    void discoveryFinished(bool available);
};

#endif // SENSORCONTROLLER_H
