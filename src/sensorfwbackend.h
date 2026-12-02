#ifndef SENSORFWBACKEND_H
#define SENSORFWBACKEND_H

#include "sensorcontroller.h"
#include <QDBusConnection>
#include <QDBusInterface>
#include <QDBusObjectPath>
#include <QByteArray>
#include <QMap>
#include <QList>
#include <QSet>
#include <QTimer>
#include <QSharedPointer>
#include <QDBusServiceWatcher>

struct SensorFwStatus {
    qlonglong value = 0;
};

struct SensorFwHeartRate {
    SensorFwStatus status;
    qint32 bpm = 0;
};

struct SensorFwTimedUnsigned {
    qulonglong timestamp = 0;
    quint32 value = 0;
};

struct SensorFwTimedXyz {
    qulonglong timestamp = 0;
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
};

class QDBusPendingCallWatcher;
class SensorFwDbusEndpoint;
class QLocalSocket;

class SensorFwBackend : public SensorController {
    Q_OBJECT
    Q_DISABLE_COPY(SensorFwBackend)

public:
    explicit SensorFwBackend(QObject *parent = nullptr);
    explicit SensorFwBackend(
        const QDBusConnection &connection, QObject *parent = nullptr);
    ~SensorFwBackend() override;

    bool applyConfig(const SensorConfig &config,
                     const QSet<QString> &leasedSensors = {}) override;
    bool setSensorMode(const QString &sensorName, const QString &mode) override;
    SensorConfig currentConfig() const override;
    bool isAvailable(const QString &sensorName) const override;
    QStringList availableSensors() const override;
    MotionGateCapabilities motionGateCapabilities() const override;
    MotionGateReading lastMotionGateReading() const override;
    bool isReady() const override;
    QString backendName() const override { return QStringLiteral("sensorfw"); }
    bool setSensorInterval(const QString &sensorName, int intervalMs) override;
    int appliedIntervalMs(const QString &sensorName) const override;
    int lastHeartRate() const override;
    qint64 lastStepCount() const override;
    SensorReading lastHeartRateReading() const override;
    SensorReading lastStepCountReading() const override;
    SensorReading lastAccelerometerReading() const override;
    SensorReading lastGpsReading() const override;
    SensorReading lastBarometerReading() const override;

    bool discoveryComplete() const override { return m_discoveryComplete; }
    static QString sensorIdFor(const QString &sensorName);

private slots:
    void onGpsTimerTick();
    void onGpsOffTimer();
    void onLocationUpdated(const QDBusObjectPath &oldLocation,
                           const QDBusObjectPath &newLocation);
    void onHeartRateChanged(const SensorFwHeartRate &value);
    void onStepCounterChanged(const SensorFwTimedUnsigned &value);
    void onSensorServiceOwnerChanged(
        const QString &service, const QString &oldOwner,
        const QString &newOwner);
    void retrySensorDiscovery();
    void retryGpsStop();

private:
    struct SensorSession {
        QSharedPointer<SensorFwDbusEndpoint> manager;
        QSharedPointer<SensorFwDbusEndpoint> interface;
        QString sensorId;
        int sessionId = -1;
        bool running = false;
        int currentInterval = 0;
        bool standbyOverride = false;
        bool signalsConnected = false;
        bool dataSignalsConnected = false;
        QLocalSocket *dataSocket = nullptr;
        QByteArray dataRemainder;
    };

    // Initialize SensorFW connection
    bool initializeSensorFw();
    void scheduleSensorDiscoveryRetry();
    
    // Sensor-specific control methods
    bool setAccelerometerMode(SensorMode mode);
    bool setGyroscopeMode(SensorMode mode);
    bool setHeartRateMode(SensorMode mode);
    bool setHrvMode(HrvMode mode);
    bool setSpo2Mode(Spo2Mode mode);
    bool setBarometerMode(BaroMode mode);
    bool setCompassMode(CompassMode mode);
    bool setAmbientLightMode(AmbientLightMode mode);
    bool setGpsMode(GpsMode mode);

    // SensorFW session management
    bool startSensor(const QString &sensorId, int intervalMs,
                     bool standbyOverride = false);
    bool stopSensor(const QString &sensorId);
    bool ensureSensorSession(const QString &sensorId);
    QLocalSocket *attachSensorDataSocket(
        const QString &owner, int sessionId, QString *error);
    void monitorSensorDataSocket(
        const QString &sensorId, SensorSession *session);
    void disconnectSensorDataSocket(SensorSession *session);
    void drainSensorDataSocket(
        const QString &sensorId, int sessionId);
    void onSensorDataSocketLost(
        const QString &sensorId, int sessionId,
        const QString &reason);
    bool releaseSensorSession(
        const QString &sensorId, int sessionId,
        const QSharedPointer<SensorFwDbusEndpoint> &manager);
    bool discardSensorSession(
        const QString &sensorId, const QString &reason,
        bool stopSession);
    QString sensorInterfaceFor(const QString &sensorId) const;
    int profileInterval(const QString &sensorName) const;
    void markHeartRateSessionStarted();
    SensorReading heartRateReadingFromValues(
        int status, int bpm, qint64 observedAtMs,
        bool signalObservation) const;
    SensorReading stepReadingFromValues(
        quint64 sourceTimestampUs, quint32 count, qint64 observedAtMs,
        bool signalObservation = false) const;
    void markAccelerometerSessionStarted();
    void processAccelerometerSample(
        quint64 sourceTimestampUs, float x, float y, float z);
    QList<SensorFwTimedXyz> parseAccelerometerData(
        QByteArray *remainder, const char *data, int length) const;
    bool connectSensorSignals(
        SensorSession *session, const QString &sensorId);
    void disconnectSensorSignals(const SensorSession &session);
    void markGpsSessionStarted();
    SensorReading gpsReadingFromValues(
        double latitude, double longitude, double altitude,
        double accuracy, qint64 sourceTimestampMs,
        qint64 observedAtMs) const;
    void markBarometerSessionStarted();
    SensorReading barometerReadingFromValues(
        quint64 sourceTimestampUs, quint32 pressure,
        qint64 observedAtMs) const;
    
    // GPS control (uses geoclue2)
    bool startGpsContinuous();
    bool startGpsPeriodic(int intervalMs = 60000);
    bool stopGps();
    bool startGpsClient();
    bool stopGpsClient();

    // Interval mapping helpers
    int getAccelGyroInterval(SensorMode mode) const;
    int getHeartRateInterval(SensorMode mode) const;
    int getBarometerInterval(BaroMode mode) const;
    int getAmbientLightInterval(AmbientLightMode mode) const;

    // Check if we're in sleep hours for HRV
    bool isNightTime() const;

    QString currentSensorServiceOwner() const;

    QDBusConnection m_sensorConnection;
    QSharedPointer<SensorFwDbusEndpoint> m_sensorManager;
    QDBusServiceWatcher *m_sensorServiceWatcher;
    QTimer *m_discoveryRetryTimer;
    QDBusPendingCallWatcher *m_discoveryWatcher = nullptr;
    int m_discoveryAttempts;
    quint64 m_discoveryGeneration;
    quint64 m_backendGeneration;
    QString m_sensorServiceOwner;
    QMap<QString, SensorSession> m_activeSensors;
    QSet<QString> m_socketRecoveryQueued;
    QSet<QString> m_socketRecoveryAttempted;
    QSet<QString> m_socketAttachBlocked;
    SensorConfig m_currentConfig;
    
    // GPS state
    QSharedPointer<QDBusInterface> m_geoclueManager;
    QSharedPointer<QDBusInterface> m_geoclueClient;
    QString m_geoclueClientPath;
    QTimer *m_gpsPeriodicTimer;
    QTimer *m_gpsOffTimer;
    QTimer *m_gpsStopRetryTimer;
    bool m_gpsActiveInCycle;
    int m_gpsRequestedIntervalMs;
    bool m_gpsStopPending;
    bool m_forceGpsStopFailure;
    
    // Sensor name to SensorFW ID mapping
    QMap<QString, QString> m_sensorIdMap;
    QMap<QString, QString> m_sensorInterfaceMap;
    
    // Available sensors cache
    QStringList m_availableSensors;
    bool m_sensorfwAvailable;
    bool m_discoveryComplete;

    mutable bool m_hasHeartRateFingerprint;
    mutable int m_lastHeartRateStatus;
    mutable int m_lastHeartRateValue;
    mutable quint64 m_heartRateSequence;
    quint64 m_heartRateSequenceAtStart;
    mutable quint64 m_heartRateSessionMarker;
    mutable bool m_heartRateObservedInSession;
    mutable SensorReading m_lastHeartRateReading;
    mutable bool m_heartRateSignalPending;

    mutable bool m_hasStepCountFingerprint;
    mutable qint64 m_lastStepCountValue;
    mutable quint64 m_lastStepCountTimestampUs = 0;
    mutable quint64 m_stepCountSequence;

    mutable bool m_hasAccelerometerFingerprint = false;
    mutable quint64 m_lastAccelerometerTimestampUs = 0;
    mutable double m_lastAccelerometerX = 0.0;
    mutable double m_lastAccelerometerY = 0.0;
    mutable double m_lastAccelerometerZ = 0.0;
    mutable quint64 m_accelerometerSequence = 0;
    quint64 m_accelerometerSessionMarker = 0;
    mutable SensorReading m_lastAccelerometerReading;

    mutable bool m_hasGpsFingerprint;
    mutable double m_lastGpsLatitude;
    mutable double m_lastGpsLongitude;
    mutable double m_lastGpsAltitude;
    mutable double m_lastGpsAccuracy;
    mutable qint64 m_lastGpsSourceTimestampMs;
    mutable quint64 m_gpsSequence;
    quint64 m_gpsSequenceAtStart;
    mutable quint64 m_gpsSessionMarker;
    mutable SensorReading m_lastGpsReading;

    mutable bool m_hasBarometerFingerprint;
    mutable quint64 m_lastBarometerTimestampUs;
    mutable quint32 m_lastBarometerPressure;
    mutable quint64 m_barometerSequence;
    quint64 m_barometerSequenceAtStart;
    mutable quint64 m_barometerSessionMarker;
    mutable SensorReading m_lastBarometerReading;

    void invalidateSensorFwBackend();
    friend class TestControllers;
    friend class TestSensorFwDbus;
};

#endif // SENSORFWBACKEND_H
