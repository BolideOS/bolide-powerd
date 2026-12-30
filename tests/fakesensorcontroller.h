#ifndef FAKESENSORCONTROLLER_H
#define FAKESENSORCONTROLLER_H

#include "sensorcontroller.h"

#include <QMap>
#include <QList>
#include <QPair>
#include <QSet>

class FakeSensorController : public SensorController
{
public:
    explicit FakeSensorController(QObject *parent = nullptr)
        : SensorController(parent)
    {
    }

    bool applyConfig(const SensorConfig &config,
                     const QSet<QString> &leasedSensors = {}) override
    {
        Q_UNUSED(leasedSensors);
        m_profileConfig = config;
        ++profileApplyCount;
        return true;
    }

    bool setSensorMode(const QString &sensorName, const QString &mode) override
    {
        Q_UNUSED(sensorName);
        Q_UNUSED(mode);
        return true;
    }

    SensorConfig currentConfig() const override
    {
        return m_profileConfig;
    }

    bool isAvailable(const QString &sensorName) const override
    {
        return ready && available.contains(sensorName);
    }

    QStringList availableSensors() const override
    {
        return available.toList();
    }

    MotionGateCapabilities motionGateCapabilities() const override
    {
        return motionGateCapabilitiesValue;
    }

    MotionGateReading lastMotionGateReading() const override
    {
        return motionGateReadingValue;
    }

    bool isReady() const override
    {
        return ready;
    }

    QString backendName() const override
    {
        return QStringLiteral("fake");
    }

    bool setSensorInterval(const QString &sensorName, int intervalMs) override
    {
        if (intervalMs > 0 && !isAvailable(sensorName))
            return false;
        if (failNextIntervalApply) {
            failNextIntervalApply = false;
            return false;
        }
        appliedIntervals[sensorName] = intervalMs;
        intervalRequests.append(qMakePair(sensorName, intervalMs));
        return true;
    }

    int appliedIntervalMs(const QString &sensorName) const override
    {
        return appliedIntervals.value(sensorName, 0);
    }

    int lastHeartRate() const override
    {
        return heartRate.valid ? static_cast<int>(heartRate.value) : -1;
    }

    qint64 lastStepCount() const override
    {
        return stepCount.valid ? static_cast<qint64>(stepCount.value) : -1;
    }

    SensorReading lastHeartRateReading() const override
    {
        return heartRate;
    }

    SensorReading lastStepCountReading() const override
    {
        return stepCount;
    }

    SensorReading lastAccelerometerReading() const override
    {
        return accelerometer;
    }

    SensorReading lastGpsReading() const override
    {
        return gps;
    }

    SensorReading lastBarometerReading() const override
    {
        return barometer;
    }

    void notifyBackendChanged()
    {
        emit backendChanged(backendName());
    }

    void notifyStepCount(const SensorReading &reading)
    {
        emit stepCountReadingAvailable(reading);
    }

    void notifyAccelerometer(const SensorReading &reading)
    {
        accelerometer = reading;
        emit accelerometerReadingAvailable(reading);
    }

    void notifyGps(const SensorReading &reading)
    {
        gps = reading;
        emit gpsReadingAvailable(reading);
    }

    bool ready = true;
    QSet<QString> available;
    QMap<QString, int> appliedIntervals;
    QList<QPair<QString, int>> intervalRequests;
    SensorReading heartRate;
    SensorReading stepCount;
    SensorReading accelerometer;
    SensorReading gps;
    SensorReading barometer;
    MotionGateCapabilities motionGateCapabilitiesValue;
    MotionGateReading motionGateReadingValue;
    int profileApplyCount = 0;
    bool failNextIntervalApply = false;

private:
    SensorConfig m_profileConfig;
};

#endif // FAKESENSORCONTROLLER_H
