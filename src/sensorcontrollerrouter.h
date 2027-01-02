#ifndef SENSORCONTROLLERROUTER_H
#define SENSORCONTROLLERROUTER_H

#include "sensorcontroller.h"
#include "subsystemcontroller.h"
#include <QTimer>
#include <functional>

class SensorControllerRouter : public SensorController
{
    Q_OBJECT

public:
    using BackendFactory = std::function<SensorController *(QObject *)>;

    explicit SensorControllerRouter(SubsystemController *subsystems,
                                    QObject *parent = nullptr);
    SensorControllerRouter(SubsystemController *subsystems,
                           BackendFactory backendFactory,
                           int discoveryTimeoutMs,
                           QObject *parent = nullptr);
    ~SensorControllerRouter() override;

    bool applyConfig(const SensorConfig &config,
                     const QSet<QString> &leasedSensors = {}) override;
    bool setSensorMode(const QString &sensorName, const QString &mode) override;
    SensorConfig currentConfig() const override;
    bool isAvailable(const QString &sensorName) const override;
    QStringList availableSensors() const override;
    MotionGateCapabilities motionGateCapabilities() const override;
    MotionGateReading lastMotionGateReading() const override;
    bool isReady() const override;
    QString backendName() const override;
    bool setSensorInterval(const QString &sensorName, int intervalMs) override;
    int appliedIntervalMs(const QString &sensorName) const override;
    // Remembered, and applied again to every new backend generation.
    bool setWristTilt(bool enabled) override;
    int lastHeartRate() const override;
    qint64 lastStepCount() const override;
    SensorReading lastHeartRateReading() const override;
    SensorReading lastStepCountReading() const override;
    SensorReading lastAccelerometerReading() const override;
    SensorReading lastGpsReading() const override;
    SensorReading lastBarometerReading() const override;

private slots:
    void onSubsystemStateChanged(const QString &subsystem,
                                 const QString &state,
                                 const QString &reason);
    void onSensorDiscoveryFinished(bool available);

private:
    bool activateSensorFw();
    bool finishPendingSensorBackend();
    void deactivateSensorBackend();

    SubsystemController *m_subsystems;
    BackendFactory m_backendFactory;
    SensorController *m_pendingBackend;
    SensorController *m_activeBackend;
    int m_discoveryTimeoutMs;
    SensorConfig m_currentConfig;
    bool m_wristTilt = false;
    QTimer m_retryTimer;
    QTimer m_tiltRetryTimer{this};
};

#endif // SENSORCONTROLLERROUTER_H
