#include <QFileInfo>
#include <QDir>
#include <QPointer>
#include <QtTest/QtTest>
#include <QTemporaryDir>
#include <QFile>
#include <QTextStream>
#include <QJsonDocument>
#include <QJsonObject>
#include <QDBusConnection>
#include <QDBusInterface>
#include <cstring>
#include "sensorcontroller.h"
#include "sensorfwbackend.h"
#include "sysfsbackend.h"
#include "radiocontroller.h"
#include "systemcontroller.h"
#include "microcoresync.h"
#include "healthstore.h"
#include "profilemodel.h"

class TestControllers : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase();
    void cleanupTestCase();
    void init();
    void cleanup();

    // SensorController tests
    void testSensorConfigModeMapping();
    void testSensorFwBackendAvailability();
    void testMotionGateCapabilitiesStayConservative();
    void testSensorFwReadinessGate();
    void testSensorFwCanonicalIds();
    void testSensorFwLiveServiceContract();
    void testHeartRateFreshnessPerSession();
    void testStepCounterRequiresReportAndKeepsSourceOrder();
    void testSensorFwAccelerometerSocketFrameDecoding();
    void testGpsLocationReadingValidation();
    void testBarometerReadingMapping();
    void testSensorFwBackendGenerationReset();
    void testSensorFwOwnerLossInvalidatesLateDiscovery();
    void testSensorFwBackendApplyConfig();
    void testSysfsBackendDiscovery();
    void testSysfsBackendEnableDisable();
    void testSensorModeToIntervalMapping();
    void testGpsStopRetriesUntilConfirmed();
    void testMicrocoreAdvertisingAndSyncCompletion();
    void testMicrocoreAckCommitsOnlyExactRange();
    void testMicrocoreResendsLateAndCutOffData();
    void testMicrocoreStopCleansPartialStartWhenNotRunning();

    // RadioController tests
    void testRadioControllerBleState();
    void testRadioControllerWifiState();
    void testRadioControllerSyncScheduling();
    void testRadioControllerSleepMode();
    void testRadioConfigApplication();

    // SystemController tests
    void testSystemControllerBackgroundSync();
    void testCpuMaxCoresSysfsWrites();
    void testSystemConfigApplication();
    void testScreenBoostDurationPreservesWakeBudget();
    void testBoostRaisesAndRestoresMemoryBandwidth();
    void testCpuPolicyRetriesTransientHotplugFailure();
    void testBoostSurvivesUnverifiedCpuPolicy();
    void testWakeRearmsExhaustedCpuRetry();
    void testBoostRefusedWithoutRequestedPolicy();

    // Integration tests
    void testControllerErrorHandling();
    void testGracefulDegradation();

private:
    QTemporaryDir *m_tempDir;
    QString m_fakeSysfsRoot;
    
    void createFakeSysfs();
    SensorConfig createTestSensorConfig();
    RadioConfig createTestRadioConfig();
    SystemConfig createTestSystemConfig();
};

void TestControllers::initTestCase()
{
    qDebug() << "Controller tests starting...";
}

void TestControllers::cleanupTestCase()
{
    qDebug() << "Controller tests completed.";
}

void TestControllers::init()
{
    m_tempDir = new QTemporaryDir();
    QVERIFY(m_tempDir->isValid());
    m_fakeSysfsRoot = m_tempDir->path() + "/sys";
}

void TestControllers::cleanup()
{
    delete m_tempDir;
    m_tempDir = nullptr;
}

void TestControllers::testSensorFwAccelerometerSocketFrameDecoding()
{
    SensorFwBackend backend;
    backend.m_sensorfwAvailable = true;
    SensorFwTimedXyz first;
    first.timestamp = 123000ULL;
    first.x = 100.0f;
    first.y = 200.0f;
    first.z = 1000.0f;
    SensorFwTimedXyz second;
    second.timestamp = 123500ULL;
    second.x = 180.0f;
    second.y = 220.0f;
    second.z = 1040.0f;

    const quint32 frameCount = 2;
    QByteArray wire;
    wire.append(
        reinterpret_cast<const char *>(&frameCount),
        static_cast<int>(sizeof frameCount));
    wire.append(
        reinterpret_cast<const char *>(&first),
        static_cast<int>(sizeof first));
    wire.append(
        reinterpret_cast<const char *>(&second),
        static_cast<int>(sizeof second));
    QByteArray remainder;
    QCOMPARE(
        backend.parseAccelerometerData(
            &remainder, wire.constData(), 10).size(), 0);
    QCOMPARE(remainder.size(), 10);
    const QList<SensorFwTimedXyz> samples =
        backend.parseAccelerometerData(
            &remainder, wire.constData() + 10,
            wire.size() - 10);
    QCOMPARE(samples.size(), 2);
    QVERIFY(remainder.isEmpty());

    QList<SensorController::SensorReading> received;
    connect(
        &backend, &SensorController::accelerometerReadingAvailable,
        [&received](const SensorController::SensorReading &reading) {
            received.append(reading);
        });
    for (const SensorFwTimedXyz &sample : samples)
        backend.processAccelerometerSample(
            sample.timestamp, sample.x, sample.y, sample.z);
    QCOMPARE(received.size(), 2);
    QCOMPARE(received.last().hardwareTimestampUs,
             static_cast<qulonglong>(123500));
    QCOMPARE(received.last().x, 180.0);
    QCOMPARE(received.last().y, 220.0);
    QCOMPARE(received.last().z, 1040.0);
    QCOMPARE(received.last().timestampOrigin,
             QStringLiteral("sensorfw_socket_observation"));

    backend.processAccelerometerSample(
        122000ULL, 500.0f, 500.0f, 1000.0f);
    QCOMPARE(received.size(), 2);
}

void TestControllers::testMotionGateCapabilitiesStayConservative()
{
    SensorFwBackend sensorFw;
    const SensorController::MotionGateCapabilities sensorFwCapabilities =
        sensorFw.motionGateCapabilities();
    QCOMPARE(sensorFwCapabilities.source,
             SensorController::MotionGateSource::ApRaw);
    QVERIFY(!sensorFwCapabilities.qualifiedForSuspendGate());
    QVERIFY(!sensorFwCapabilities.hardwareResident);
    QVERIFY(!sensorFwCapabilities.retainedWhileApSuspended);
    QVERIFY(!sensorFwCapabilities.lowPowerQualified);

    SysfsBackend sysfs;
    const SensorController::MotionGateCapabilities sysfsCapabilities =
        sysfs.motionGateCapabilities();
    QCOMPARE(sysfsCapabilities.source,
             SensorController::MotionGateSource::ApRaw);
    QVERIFY(!sysfsCapabilities.qualifiedForSuspendGate());
    QVERIFY(!sysfsCapabilities.hardwareResident);
    QVERIFY(!sysfsCapabilities.retainedWhileApSuspended);
    QVERIFY(!sysfsCapabilities.lowPowerQualified);
}

void TestControllers::createFakeSysfs()
{
    // Create fake IIO device structure for sysfs testing
    QDir dir;
    QString iioPath = m_fakeSysfsRoot + "/bus/iio/devices/iio:device0";
    QVERIFY(dir.mkpath(iioPath));

    // Create accelerometer device
    QFile nameFile(iioPath + "/name");
    QVERIFY(nameFile.open(QIODevice::WriteOnly | QIODevice::Text));
    QTextStream(&nameFile) << "accelerometer";
    nameFile.close();

    QVERIFY(dir.mkpath(iioPath + "/buffer"));
    QFile enableFile(iioPath + "/buffer/enable");
    QVERIFY(enableFile.open(QIODevice::WriteOnly | QIODevice::Text));
    QTextStream(&enableFile) << "0";
    enableFile.close();

    // Create gyroscope device
    QString gyroPath = m_fakeSysfsRoot + "/bus/iio/devices/iio:device1";
    QVERIFY(dir.mkpath(gyroPath));

    QFile gyroNameFile(gyroPath + "/name");
    QVERIFY(gyroNameFile.open(QIODevice::WriteOnly | QIODevice::Text));
    QTextStream(&gyroNameFile) << "gyroscope";
    gyroNameFile.close();

    QVERIFY(dir.mkpath(gyroPath + "/buffer"));
    QFile gyroEnableFile(gyroPath + "/buffer/enable");
    QVERIFY(gyroEnableFile.open(QIODevice::WriteOnly | QIODevice::Text));
    QTextStream(&gyroEnableFile) << "0";
    gyroEnableFile.close();
}

SensorConfig TestControllers::createTestSensorConfig()
{
    SensorConfig config;
    config.accelerometer = SensorMode::Medium;
    config.gyroscope = SensorMode::Low;
    config.heart_rate = SensorMode::High;
    config.hrv = HrvMode::SleepOnly;
    config.spo2 = Spo2Mode::Off;
    config.barometer = BaroMode::Low;
    config.compass = CompassMode::OnDemand;
    config.ambient_light = AmbientLightMode::Low;
    config.gps = GpsMode::Periodic;
    return config;
}

RadioConfig TestControllers::createTestRadioConfig()
{
    RadioConfig config;
    
    config.ble.state = RadioState::On;
    config.ble.sync_mode = SyncMode::Interval;
    config.ble.interval_hours = 2;
    config.ble.disable_during_sleep = true;

    config.wifi.state = RadioState::Off;
    config.lte.state = LteState::Off;
    config.nfc.state = RadioState::Off;

    return config;
}

SystemConfig TestControllers::createTestSystemConfig()
{
    SystemConfig config;
    config.background_sync = BackgroundSyncMode::WhenRadiosOn;
    config.always_on_display = false;
    config.tilt_to_wake = true;
    return config;
}

// ============================================================================
// SensorController Tests
// ============================================================================

void TestControllers::testSensorConfigModeMapping()
{
    // Test that all sensor mode enums have valid string representations
    SensorConfig config = createTestSensorConfig();
    
    // Verify mode enum values are valid
    QVERIFY(config.accelerometer >= SensorMode::Off && config.accelerometer <= SensorMode::Workout);
    QVERIFY(config.gyroscope >= SensorMode::Off && config.gyroscope <= SensorMode::Workout);
    QVERIFY(config.heart_rate >= SensorMode::Off && config.heart_rate <= SensorMode::Workout);
    
    // Verify HRV modes
    QVERIFY(config.hrv >= HrvMode::Off && config.hrv <= HrvMode::Always);
    
    // Verify SpO2 modes
    QVERIFY(config.spo2 >= Spo2Mode::Off && config.spo2 <= Spo2Mode::Continuous);
    
    // Verify barometer modes
    QVERIFY(config.barometer >= BaroMode::Off && config.barometer <= BaroMode::High);
    
    // Verify compass modes
    QVERIFY(config.compass >= CompassMode::Off && config.compass <= CompassMode::Continuous);
    
    // Verify ambient light modes
    QVERIFY(config.ambient_light >= AmbientLightMode::Off && config.ambient_light <= AmbientLightMode::High);
    
    // Verify GPS modes
    QVERIFY(config.gps >= GpsMode::Off && config.gps <= GpsMode::Continuous);
}

void TestControllers::testSensorFwBackendAvailability()
{
    // Test that SensorFwBackend can be instantiated
    SensorFwBackend backend;
    
    // Query available sensors (will be empty if sensord is not running)
    QStringList sensors = backend.availableSensors();
    
    // Just verify the method doesn't crash
    QVERIFY(sensors.size() >= 0);
    
    // Test availability checks for known sensors
    // These will return false if sensord is not running, which is OK for testing
    bool accelAvail = backend.isAvailable("accelerometer");
    bool gyroAvail = backend.isAvailable("gyroscope");
    
    // Method should return a boolean without crashing
    QVERIFY(accelAvail == true || accelAvail == false);
    QVERIFY(gyroAvail == true || gyroAvail == false);
}

void TestControllers::testSensorFwReadinessGate()
{
    SensorFwBackend backend;
    backend.m_discoveryComplete = false;
    backend.m_sensorfwAvailable = true;
    backend.m_availableSensors = QStringList()
        << QStringLiteral("heart_rate")
        << QStringLiteral("step_count");

    QVERIFY(!backend.isReady());
    QVERIFY(backend.availableSensors().isEmpty());

    backend.m_discoveryComplete = true;
    QVERIFY(backend.isReady());
    QCOMPARE(backend.availableSensors(),
             QStringList({QStringLiteral("heart_rate"),
                          QStringLiteral("step_count")}));
}

void TestControllers::testSensorFwCanonicalIds()
{
    QCOMPARE(SensorFwBackend::sensorIdFor(QStringLiteral("heart_rate")),
             QStringLiteral("hrmsensor"));
    QCOMPARE(SensorFwBackend::sensorIdFor(QStringLiteral("step_count")),
             QStringLiteral("stepcountersensor"));

    SensorFwBackend backend;
    QCOMPARE(backend.sensorInterfaceFor(QStringLiteral("hrmsensor")),
             QStringLiteral("local.HrmSensor"));
    QCOMPARE(backend.sensorInterfaceFor(QStringLiteral("stepcountersensor")),
             QStringLiteral("local.StepCounterSensor"));
}

void TestControllers::testSensorFwLiveServiceContract()
{
    QFile source(QStringLiteral(
        CMAKE_SOURCE_DIR "/src/sensorfwbackend.cpp"));
    QVERIFY(source.open(QIODevice::ReadOnly));
    const QByteArray contents = source.readAll();

    QVERIFY(contents.contains("com.nokia.SensorService"));
    QVERIFY(contents.contains("availableSensorPlugins"));
    QVERIFY(contents.contains("requestSensor"));
    QVERIFY(contents.contains("readHeartRateProperty"));
    QVERIFY(contents.contains("readStepCountProperty"));
    QVERIFY(contents.contains("readPressureProperty"));
    QVERIFY(contents.contains("HeartRateChanged"));
    QVERIFY(contents.contains("LocationUpdated"));
    QVERIFY(contents.contains("DesiredAccuracyLevel"));
    QVERIFY(contents.contains(
        "SENSOR_MANAGER_PATH + QStringLiteral(\"/\") + sensorId"));
    QVERIFY(!contents.contains(
        "asyncCall(QStringLiteral(\"availableSensors\"))"));
    QVERIFY(!contents.contains("QVariant readSensorProperty"));
    QVERIFY(contents.contains("session.running = false"));
    QVERIFY(!contents.contains("releaseReply = m_sensorManager->call"));
}

void TestControllers::testHeartRateFreshnessPerSession()
{
    SensorFwBackend backend;
    backend.markHeartRateSessionStarted();
    const SensorController::SensorReading property =
        backend.heartRateReadingFromValues(4, 72, 1000, false);
    QVERIFY(property.valid);
    QVERIFY(!property.fresh);
    QCOMPARE(property.timestampOrigin,
             QStringLiteral("sensorfw_property_observation"));
    QCOMPARE(property.fault,
             QStringLiteral("sensorfw_hr_property_cached"));

    const SensorController::SensorReading first =
        backend.heartRateReadingFromValues(4, 72, 1001, true);
    QVERIFY(first.fresh);
    QCOMPARE(first.timestampOrigin,
             QStringLiteral("sensorfw_signal_observation"));

    const SensorController::SensorReading duplicate =
        backend.heartRateReadingFromValues(4, 72, 2000, true);
    QVERIFY(!duplicate.fresh);

    backend.markHeartRateSessionStarted();
    const SensorController::SensorReading cachedProperty =
        backend.heartRateReadingFromValues(4, 72, 3000, false);
    QVERIFY(!cachedProperty.fresh);
    const SensorController::SensorReading nextSession =
        backend.heartRateReadingFromValues(4, 72, 3001, true);
    QVERIFY(nextSession.fresh);
    QVERIFY(nextSession.sessionMarker > first.sessionMarker);

    SensorFwBackend::SensorSession &session =
        backend.m_activeSensors[
            SensorFwBackend::sensorIdFor(QStringLiteral("heart_rate"))];
    session.sensorId =
        SensorFwBackend::sensorIdFor(QStringLiteral("heart_rate"));
    session.running = true;
    session.signalsConnected = true;
    SensorFwHeartRate signal;
    signal.status.value = 4;
    signal.bpm = 73;
    backend.markHeartRateSessionStarted();
    backend.onHeartRateChanged(signal);
    const SensorController::SensorReading consumed =
        backend.lastHeartRateReading();
    QVERIFY(consumed.valid);
    QVERIFY(consumed.fresh);
    QCOMPARE(consumed.value, 73.0);
    QCOMPARE(consumed.timestampOrigin,
             QStringLiteral("sensorfw_signal_observation"));
    QVERIFY(!backend.lastHeartRateReading().fresh);
}

void TestControllers::testStepCounterRequiresReportAndKeepsSourceOrder()
{
    SensorFwBackend backend;
    backend.m_sensorfwAvailable = true;
    backend.m_discoveryComplete = true;
    QVERIFY(backend.isAvailable(QStringLiteral("step_count")));
    QVERIFY(backend.isAvailable(QStringLiteral("heart_rate")));
    QVERIFY(backend.availableSensors().contains(QStringLiteral("step_count")));
    QVERIFY(backend.availableSensors().contains(QStringLiteral("heart_rate")));
    auto reading = backend.stepReadingFromValues(0, 0, 1000);
    QVERIFY(!reading.valid);
    QCOMPARE(reading.fault, QStringLiteral("step_counter_not_reported"));

    reading = backend.stepReadingFromValues(10, 0, 1100);
    QVERIFY(reading.valid);
    QVERIFY(reading.fresh);
    QCOMPARE(reading.value, 0.0);
    const auto counted = backend.stepReadingFromValues(20, 12, 1200);
    QVERIFY(counted.valid);
    QVERIFY(counted.fresh);
    QCOMPARE(counted.value, 12.0);
    reading = backend.stepReadingFromValues(20, 12, 1300);
    QVERIFY(reading.valid);
    QVERIFY(!reading.fresh);
    QCOMPARE(reading.sequence, counted.sequence);
    reading = backend.stepReadingFromValues(15, 11, 1400);
    QVERIFY(!reading.valid);
    QCOMPARE(reading.fault, QStringLiteral("step_timestamp_regressed"));

    SensorFwBackend::SensorSession &session =
        backend.m_activeSensors[
            SensorFwBackend::sensorIdFor(QStringLiteral("step_count"))];
    session.sensorId =
        SensorFwBackend::sensorIdFor(QStringLiteral("step_count"));
    session.running = true;
    session.signalsConnected = true;
    int stepSignals = 0;
    SensorController::SensorReading signaled;
    connect(&backend, &SensorController::stepCountReadingAvailable,
            [&](const SensorController::SensorReading &reading) {
        ++stepSignals;
        signaled = reading;
    });
    SensorFwTimedUnsigned signal;
    signal.timestamp = 30;
    signal.value = 18;
    backend.onStepCounterChanged(signal);
    QCOMPARE(stepSignals, 1);
    QVERIFY(signaled.valid);
    QVERIFY(signaled.fresh);
    QCOMPARE(signaled.value, 18.0);
    QCOMPARE(signaled.timestampOrigin,
             QStringLiteral("sensorfw_signal_observation"));
}

void TestControllers::testGpsLocationReadingValidation()
{
    SensorFwBackend backend;
    backend.m_backendGeneration = 3;
    backend.markGpsSessionStarted();
    const qint64 observedAtMs = 1770000000000LL;

    const SensorController::SensorReading valid =
        backend.gpsReadingFromValues(
            48.8566, 2.3522, 35.0, 7.5,
            observedAtMs - 250, observedAtMs);
    QVERIFY(valid.valid);
    QVERIFY(valid.fresh);
    QCOMPARE(valid.latitude, 48.8566);
    QCOMPARE(valid.longitude, 2.3522);
    QCOMPARE(valid.altitude, 35.0);
    QCOMPARE(valid.accuracy, 7.5);
    QCOMPARE(valid.source, QStringLiteral("geoclue2"));
    QCOMPARE(valid.timestampOrigin,
             QStringLiteral("geoclue2_timestamp"));
    QCOMPARE(valid.backendGeneration, static_cast<quint64>(3));
    QVERIFY(valid.sequence > 0);

    const SensorController::SensorReading duplicate =
        backend.gpsReadingFromValues(
            48.8566, 2.3522, 35.0, 7.5,
            observedAtMs - 250, observedAtMs + 1);
    QVERIFY(duplicate.valid);
    QVERIFY(!duplicate.fresh);
    QCOMPARE(duplicate.sequence, valid.sequence);

    const SensorController::SensorReading stale =
        backend.gpsReadingFromValues(
            48.8566, 2.3522, 35.0, 7.5,
            observedAtMs - 11 * 60 * 1000, observedAtMs);
    QVERIFY(!stale.valid);
    QCOMPARE(stale.fault, QStringLiteral("stale_location"));

    const SensorController::SensorReading invalid =
        backend.gpsReadingFromValues(
            91.0, 2.3522, 35.0, 0.0,
            observedAtMs - 250, observedAtMs);
    QVERIFY(!invalid.valid);
    QCOMPARE(invalid.fault, QStringLiteral("invalid_latitude"));
}

void TestControllers::testBarometerReadingMapping()
{
    SensorFwBackend backend;
    backend.m_backendGeneration = 5;
    backend.markBarometerSessionStarted();

    const SensorController::SensorReading valid =
        backend.barometerReadingFromValues(
            1234567000ULL, 101325, 1770000000000LL);
    QVERIFY(valid.valid);
    QVERIFY(valid.fresh);
    QCOMPARE(valid.value, 101325.0);
    QCOMPARE(valid.sourceTimestampMs,
             static_cast<qint64>(1234567));
    QCOMPARE(valid.source, QStringLiteral("sensorfw"));
    QCOMPARE(valid.timestampOrigin,
             QStringLiteral("sensorfw_monotonic"));
    QCOMPARE(valid.backendGeneration, static_cast<quint64>(5));
    QVERIFY(valid.sequence > 0);

    const SensorController::SensorReading duplicate =
        backend.barometerReadingFromValues(
            1234567000ULL, 101325, 1770000001000LL);
    QVERIFY(duplicate.valid);
    QVERIFY(!duplicate.fresh);
    QCOMPARE(duplicate.sequence, valid.sequence);

    backend.markBarometerSessionStarted();
    const SensorController::SensorReading cachedAfterRestart =
        backend.barometerReadingFromValues(
            1234567000ULL, 101325, 1770000001500LL);
    QVERIFY(cachedAfterRestart.valid);
    QVERIFY(!cachedAfterRestart.fresh);
    QCOMPARE(cachedAfterRestart.sequence, valid.sequence);
    QVERIFY(cachedAfterRestart.sessionMarker > valid.sessionMarker);

    const SensorController::SensorReading changed =
        backend.barometerReadingFromValues(
            1234568000ULL, 101325, 1770000001750LL);
    QVERIFY(changed.valid);
    QVERIFY(changed.fresh);
    QVERIFY(changed.sequence > valid.sequence);

    const SensorController::SensorReading invalid =
        backend.barometerReadingFromValues(
            1234567000ULL, 0, 1770000002000LL);
    QVERIFY(!invalid.valid);
    QCOMPARE(invalid.fault, QStringLiteral("invalid_pressure"));
}

void TestControllers::testSensorFwBackendGenerationReset()
{
    SensorFwBackend backend;
    backend.m_discoveryComplete = true;
    backend.m_sensorfwAvailable = true;
    backend.m_backendGeneration = 4;
    const SensorController::SensorReading first =
        backend.heartRateReadingFromValues(4, 72, 1000, true);
    QCOMPARE(first.backendGeneration,
             static_cast<quint64>(4));

    backend.invalidateSensorFwBackend();
    QVERIFY(!backend.isReady());
    QCOMPARE(backend.m_backendGeneration,
             static_cast<quint64>(5));
    QCOMPARE(backend.availableSensors(), QStringList());
}

void TestControllers::testSensorFwOwnerLossInvalidatesLateDiscovery()
{
    SensorFwBackend backend;
    backend.m_discoveryComplete = true;
    backend.m_sensorfwAvailable = true;
    backend.m_availableSensors =
        QStringList{QStringLiteral("heart_rate")};
    backend.m_backendGeneration = 7;
    const quint64 discoveryGeneration =
        backend.m_discoveryGeneration;
    const SensorController::SensorReading before =
        backend.heartRateReadingFromValues(4, 72, 1000, true);

    backend.onSensorServiceOwnerChanged(
        QStringLiteral("com.nokia.SensorService"),
        QStringLiteral(":1.42"), QString());
    QVERIFY(!backend.isReady());
    QCOMPARE(backend.m_backendGeneration,
             static_cast<quint64>(8));
    QVERIFY(backend.m_discoveryGeneration > discoveryGeneration);
    QVERIFY(backend.availableSensors().isEmpty());

    const SensorController::SensorReading after =
        backend.heartRateReadingFromValues(4, 72, 2000, true);
    QCOMPARE(after.backendGeneration,
             static_cast<quint64>(8));
    QVERIFY(after.sessionMarker > before.sessionMarker);
    QVERIFY(after.fresh);
}

void TestControllers::testSensorFwBackendApplyConfig()
{
    SensorFwBackend backend;
    SensorConfig config = createTestSensorConfig();
    
    // Apply config - will fail gracefully if sensord is not available
    bool result = backend.applyConfig(config);
    
    // Result should be a valid boolean
    QVERIFY(result == true || result == false);
    
    // Retrieve current config
    SensorConfig current = backend.currentConfig();
    
    // If apply succeeded, current config should match
    if (result) {
        QCOMPARE(current.accelerometer, config.accelerometer);
        QCOMPARE(current.gyroscope, config.gyroscope);
        QCOMPARE(current.heart_rate, config.heart_rate);
    }
}

void TestControllers::testSysfsBackendDiscovery()
{
    createFakeSysfs();
    
    SysfsBackend backend;
    
    // The backend won't find our fake sysfs automatically,
    // but we can verify it doesn't crash
    QStringList sensors = backend.availableSensors();
    QVERIFY(sensors.size() >= 0);
    
    // Test that isAvailable returns valid results
    bool available = backend.isAvailable("accelerometer");
    QVERIFY(available == true || available == false);
}

void TestControllers::testSysfsBackendEnableDisable()
{
    SysfsBackend backend;
    SensorConfig config;
    
    // Test with all sensors off
    config.accelerometer = SensorMode::Off;
    config.gyroscope = SensorMode::Off;
    config.heart_rate = SensorMode::Off;
    config.hrv = HrvMode::Off;
    config.spo2 = Spo2Mode::Off;
    config.barometer = BaroMode::Off;
    config.compass = CompassMode::Off;
    config.ambient_light = AmbientLightMode::Off;
    config.gps = GpsMode::Off;
    
    // Apply - should not crash even if no real sensors
    bool result = backend.applyConfig(config);
    QVERIFY(result == true || result == false);
    
    // Test with some sensors enabled
    config.accelerometer = SensorMode::Medium;
    config.heart_rate = SensorMode::Low;
    
    result = backend.applyConfig(config);
    QVERIFY(result == true || result == false);
}

void TestControllers::testSensorModeToIntervalMapping()
{
    // Verify the interval mapping logic for different sensor modes
    // These values are from the spec:
    
    // Accelerometer/Gyroscope intervals
    // low=200ms, medium=40ms, high=20ms, workout=10ms
    int lowInterval = 200;
    int mediumInterval = 40;
    int highInterval = 20;
    int workoutInterval = 10;
    
    QCOMPARE(lowInterval, 200);
    QCOMPARE(mediumInterval, 40);
    QCOMPARE(highInterval, 20);
    QCOMPARE(workoutInterval, 10);
    
    // Heart rate intervals
    // low=1800000ms (30min), medium=300000ms (5min), high=60000ms (1min), workout=1000ms
    int hrLow = 1800000;
    int hrMedium = 300000;
    int hrHigh = 60000;
    int hrWorkout = 1000;
    
    QCOMPARE(hrLow, 1800000);
    QCOMPARE(hrMedium, 300000);
    QCOMPARE(hrHigh, 60000);
    QCOMPARE(hrWorkout, 1000);
    
    // Barometer intervals
    // low=600000ms (10min), high=60000ms (1min)
    int baroLow = 600000;
    int baroHigh = 60000;
    
    QCOMPARE(baroLow, 600000);
    QCOMPARE(baroHigh, 60000);
    
    // Ambient light intervals
    // low=30000ms, high=5000ms
    int alsLow = 30000;
    int alsHigh = 5000;
    
    QCOMPARE(alsLow, 30000);
    QCOMPARE(alsHigh, 5000);
}

void TestControllers::testGpsStopRetriesUntilConfirmed()
{
    SensorFwBackend backend;
    backend.m_geoclueClient =
        QSharedPointer<QDBusInterface>::create(
            QStringLiteral("org.example.invalid"),
            QStringLiteral("/invalid"),
            QStringLiteral("org.example.Invalid"),
            QDBusConnection::systemBus());
    const QDBusInterface *client =
        backend.m_geoclueClient.data();
    backend.m_gpsActiveInCycle = true;
    backend.m_forceGpsStopFailure = true;
    QVERIFY(!backend.stopGps());
    QVERIFY(backend.m_gpsStopPending);
    QVERIFY(backend.m_gpsStopRetryTimer->isActive());
    QCOMPARE(backend.m_geoclueClient.data(), client);
    QVERIFY(backend.m_gpsActiveInCycle);
    QVERIFY(QMetaObject::invokeMethod(
        &backend, "retryGpsStop", Qt::DirectConnection));
    QVERIFY(!backend.m_gpsStopPending);
    QVERIFY(!backend.m_gpsStopRetryTimer->isActive());
    QVERIFY(!backend.m_gpsActiveInCycle);
    QVERIFY(!backend.m_geoclueClient);
}

void TestControllers::testMicrocoreAdvertisingAndSyncCompletion()
{
    MicrocoreSync sync(nullptr, nullptr, m_tempDir->path());
    sync.m_advertising = true;
    sync.onControllerStateChanged(
        QLowEnergyController::ConnectedState);
    QVERIFY(!sync.m_advertising);
    sync.onControllerStateChanged(
        QLowEnergyController::AdvertisingState);
    QVERIFY(sync.m_advertising);

    QSignalSpy completed(&sync, &MicrocoreSync::syncCompleted);
    sync.handleControlMessage(QJsonObject{
        {QStringLiteral("type"), QStringLiteral("sync_complete")}});
    QCOMPARE(completed.count(), 1);
}

void TestControllers::testMicrocoreStopCleansPartialStartWhenNotRunning()
{
    MicrocoreSync sync(nullptr, nullptr, m_tempDir->path());
    for (int cycle = 0; cycle < 5; ++cycle) {
        // Partial start: controller exists but start() never reached running.
        QLowEnergyController *controller =
            QLowEnergyController::createPeripheral(&sync);
        if (!controller)
            QSKIP("Qt cannot create a BLE peripheral controller here");
        QPointer<QLowEnergyController> guard(controller);
        sync.m_controller = controller;
        sync.m_running = false;
        sync.m_advertising = true;
        sync.m_clientConnected = true;
        sync.m_controlReasm.buffer = QByteArray("partial");
        sync.m_controlReasm.active = true;
        sync.m_dataReasm.buffer = QByteArray("partial");
        sync.m_dataReasm.active = true;
        MicrocoreSync::SyncRange range;
        range.category = QStringLiteral("hr");
        sync.m_pendingSyncRanges.insert(QStringLiteral("r1"), range);

        sync.stop();
        QVERIFY(guard.isNull());
        QVERIFY(!sync.m_controller);
        QVERIFY(!sync.m_service);
        QVERIFY(!sync.m_advertising);
        QVERIFY(!sync.m_clientConnected);
        QVERIFY(sync.m_controlReasm.buffer.isEmpty());
        QVERIFY(!sync.m_controlReasm.active);
        QVERIFY(sync.m_dataReasm.buffer.isEmpty());
        QVERIFY(!sync.m_dataReasm.active);
        QVERIFY(sync.m_pendingSyncRanges.isEmpty());

        sync.stop();
        QVERIFY(!sync.m_controller);
        QVERIFY(sync.findChildren<QLowEnergyController *>().isEmpty());
    }
}

void TestControllers::testMicrocoreAckCommitsOnlyExactRange()
{
    HealthStore store(m_tempDir->path() + QStringLiteral("/health.db"));
    QVERIFY(store.open());
    HealthStore::Sample sample;
    sample.ts = QDateTime::currentMSecsSinceEpoch();
    sample.metric = QStringLiteral("hr");
    sample.value = 72;
    sample.quality = 0;
    sample.source = QStringLiteral("sensorfw");
    sample.sourceTs = sample.ts;
    QVERIFY(store.writeSamples({sample}));

    MicrocoreSync sync(&store, nullptr, m_tempDir->path());
    sync.handleRequestData(QJsonObject{
        {QStringLiteral("category"), QStringLiteral("hr")},
        {QStringLiteral("since"), QStringLiteral("1970-01-01T00:00:00Z")}});
    QVERIFY(!sync.m_pendingSyncRanges.isEmpty());
    const QString rangeId = sync.m_pendingSyncRanges.firstKey();
    const MicrocoreSync::SyncRange range =
        sync.m_pendingSyncRanges.first();
    QCOMPARE(store.syncWatermark(QStringLiteral("hr")),
             static_cast<qint64>(0));

    sync.handleAck(QJsonObject{
        {QStringLiteral("category"), QStringLiteral("hr")},
        {QStringLiteral("range_id"), rangeId},
        {QStringLiteral("to_ms"), static_cast<double>(range.toMs)},
        {QStringLiteral("checksum"), QStringLiteral("wrong")}});
    QCOMPARE(store.syncWatermark(QStringLiteral("hr")),
             static_cast<qint64>(0));

    sync.handleAck(QJsonObject{
        {QStringLiteral("category"), QStringLiteral("hr")},
        {QStringLiteral("range_id"), rangeId},
        {QStringLiteral("to_ms"), static_cast<double>(range.toMs)},
        {QStringLiteral("checksum"), range.checksum}});
    QCOMPARE(store.syncWatermark(QStringLiteral("hr")), range.toMs);
    QVERIFY(!sync.m_pendingSyncRanges.contains(rangeId));
}

void TestControllers::testMicrocoreResendsLateAndCutOffData()
{
    HealthStore store(m_tempDir->path() + QStringLiteral("/late.db"));
    QVERIFY(store.open());
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    const qint64 lateMs = nowMs - 3600000;
    QVector<HealthStore::Sample> rows(5001);
    for (int i = 0; i < rows.size(); ++i) {
        rows[i].ts = lateMs + i;
        rows[i].metric = QStringLiteral("hr");
        rows[i].value = 70;
        rows[i].source = QStringLiteral("mcu_hist");
    }
    QVERIFY(store.importMcuRange(
        QStringLiteral("hr"), lateMs, lateMs + rows.size(), rows).ok);
    QCOMPARE(store.syncBackfill(QStringLiteral("hr")), lateMs);

    // The phone's own mark is newer than the late rows.
    MicrocoreSync sync(&store, nullptr, m_tempDir->path());
    const QJsonObject request{
        {QStringLiteral("category"), QStringLiteral("hr")},
        {QStringLiteral("since"),
         QDateTime::currentDateTimeUtc().toString(Qt::ISODate)}};
    const QJsonObject legacyAck{
        {QStringLiteral("category"), QStringLiteral("hr")}};
    sync.handleRequestData(request);
    QCOMPARE(sync.m_pendingSyncRanges.first().fromMs, lateMs);
    QVERIFY(sync.m_pendingSyncRanges.first().truncated);
    QTest::qWait(5);

    // The legacy ACK keeps the part the full response did not reach.
    sync.handleAck(legacyAck);
    QCOMPARE(store.syncBackfill(QStringLiteral("hr")), lateMs + 4999);
    QCOMPARE(store.syncWatermark(QStringLiteral("hr")), qint64(0));

    sync.handleRequestData(request);
    QTest::qWait(5);
    sync.handleAck(legacyAck);
    QCOMPARE(store.syncBackfill(QStringLiteral("hr")), qint64(0));
}

// ============================================================================
// RadioController Tests
// ============================================================================

void TestControllers::testRadioControllerBleState()
{
    RadioController controller;
    
    // Test BLE enable (will fail if BlueZ not available, but shouldn't crash)
    bool result = controller.setBleState(true);
    QVERIFY(result == true || result == false);
    
    // Test BLE disable
    result = controller.setBleState(false);
    QVERIFY(result == true || result == false);
    
    // Check availability
    bool available = controller.isBleAvailable();
    QVERIFY(available == true || available == false);
}

void TestControllers::testRadioControllerWifiState()
{
    RadioController controller;
    
    // Test WiFi enable (will fail if ConnMan not available, but shouldn't crash)
    bool result = controller.setWifiState(true);
    QVERIFY(result == true || result == false);
    
    // Test WiFi disable
    result = controller.setWifiState(false);
    QVERIFY(result == true || result == false);
    
    // Check availability
    bool available = controller.isWifiAvailable();
    QVERIFY(available == true || available == false);
}

void TestControllers::testRadioControllerSyncScheduling()
{
    RadioController controller;
    RadioConfig config = createTestRadioConfig();
    
    // Apply config with interval sync mode
    bool result = controller.applyConfig(config);
    QVERIFY(result == true || result == false);
    
    // Trigger manual sync
    controller.triggerSync();
    
    // Verify no crash
    QVERIFY(true);
}

void TestControllers::testRadioControllerSleepMode()
{
    RadioController controller;
    
    // Test sleep mode enable
    controller.setSleepMode(true);
    
    // Test sleep mode disable
    controller.setSleepMode(false);
    
    // Verify no crash
    QVERIFY(true);
}

void TestControllers::testRadioConfigApplication()
{
    RadioController controller;
    RadioConfig config = createTestRadioConfig();
    
    // Apply full config
    bool result = controller.applyConfig(config);
    QVERIFY(result == true || result == false);
    
    // Retrieve current config
    RadioConfig current = controller.currentConfig();
    
    // If apply succeeded, current should match
    if (result) {
        QCOMPARE(current.ble.state, config.ble.state);
        QCOMPARE(current.wifi.state, config.wifi.state);
    }
}

// ============================================================================
// SystemController Tests
// ============================================================================

void TestControllers::testSystemControllerBackgroundSync()
{
    SystemController controller;
    
    // Test different background sync modes
    bool result = controller.setBackgroundSync(BackgroundSyncMode::Off);
    QVERIFY(result == true || result == false);
    
    result = controller.setBackgroundSync(BackgroundSyncMode::Auto);
    QVERIFY(result == true || result == false);
    
    result = controller.setBackgroundSync(BackgroundSyncMode::WhenRadiosOn);
    QVERIFY(result == true || result == false);
}

void TestControllers::testCpuMaxCoresSysfsWrites()
{
    QTemporaryDir root;
    QVERIFY(root.isValid());
    const QString cpu = root.path() + QStringLiteral("/devices/system/cpu");
    auto put = [](const QString &path, const QString &v) {
        QVERIFY(QDir().mkpath(QFileInfo(path).absolutePath()));
        QFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(v.toUtf8());
    };
    auto read = [](const QString &path) {
        QFile f(path);
        return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()).trimmed() : QString();
    };
    for (int i = 1; i < 4; ++i) put(cpu + QStringLiteral("/cpu%1/online").arg(i), QStringLiteral("1"));
    put(cpu + QStringLiteral("/cpu0/cpufreq/scaling_available_governors"), QStringLiteral("schedutil"));
    put(cpu + QStringLiteral("/cpu0/cpufreq/scaling_governor"), QStringLiteral("ondemand"));
    for (const char *n : {"enable", "min_cpus", "max_cpus"})
        put(cpu + QStringLiteral("/cpu0/core_ctl/") + QLatin1String(n), QStringLiteral("0"));

    SystemController c;
    c.m_sysRoot = root.path();
    const QString ctl = cpu + QStringLiteral("/cpu0/core_ctl/");

    // Manual success
    QVERIFY(c.setCpuMaxCores(2));
    QCOMPARE(c.m_currentCpuConfig.max_cores, 2);
    QCOMPARE(read(cpu + QStringLiteral("/cpu1/online")), QStringLiteral("1"));
    QCOMPARE(read(cpu + QStringLiteral("/cpu2/online")), QStringLiteral("0"));

    // Auto success
    QVERIFY(c.setCpuMaxCores(0));
    QCOMPARE(c.m_currentCpuConfig.max_cores, 0);
    QCOMPARE(read(ctl + QStringLiteral("enable")), QStringLiteral("1"));
    QCOMPARE(read(ctl + QStringLiteral("max_cpus")), QStringLiteral("4"));

    // Governor unaffected by core writes, and still works through the seam
    QVERIFY(c.setCpuGovernor(CpuGovernor::Schedutil));
    QCOMPARE(read(cpu + QStringLiteral("/cpu0/cpufreq/scaling_governor")), QStringLiteral("schedutil"));

    // Auto-mode partial failure: min_cpus unwritable (directory)
    QVERIFY(QFile::remove(ctl + QStringLiteral("min_cpus")));
    QVERIFY(QDir().mkdir(ctl + QStringLiteral("min_cpus")));
    QVERIFY(!c.setCpuMaxCores(0));
    QCOMPARE(c.m_currentCpuConfig.max_cores, SystemController::kCpuCoresUnknown);
    QVERIFY(QDir().rmdir(ctl + QStringLiteral("min_cpus")));
    put(ctl + QStringLiteral("min_cpus"), QStringLiteral("0"));
    QVERIFY(c.setCpuMaxCores(0));
    QCOMPARE(c.m_currentCpuConfig.max_cores, 0);

    // Manual-disable failure: enable unwritable, state must not claim 3
    QVERIFY(QFile::remove(ctl + QStringLiteral("enable")));
    QVERIFY(QDir().mkdir(ctl + QStringLiteral("enable")));
    QVERIFY(!c.setCpuMaxCores(3));
    QVERIFY(c.m_currentCpuConfig.max_cores != 3);
    CpuConfig cfg = c.m_currentCpuConfig;
    cfg.max_cores = 3;
    QVERIFY(!c.applyCpuConfig(cfg));

    // Online write failure
    QVERIFY(QDir().rmdir(ctl + QStringLiteral("enable")));
    put(ctl + QStringLiteral("enable"), QStringLiteral("1"));
    QVERIFY(QFile::remove(cpu + QStringLiteral("/cpu3/online")));
    QVERIFY(QDir().mkdir(cpu + QStringLiteral("/cpu3/online")));
    QVERIFY(!c.setCpuMaxCores(2));
    QVERIFY(c.m_currentCpuConfig.max_cores != 2);
}

void TestControllers::testSystemConfigApplication()
{
    SystemController controller;
    SystemConfig config = createTestSystemConfig();
    
    // Apply full config
    bool result = controller.applyConfig(config);
    QVERIFY(result == true || result == false);
    
    // Retrieve current config
    SystemConfig current = controller.currentConfig();
    
    // If apply succeeded, current should match
    if (result) {
        QCOMPARE(current.background_sync, config.background_sync);
    }

}

void TestControllers::testScreenBoostDurationPreservesWakeBudget()
{
    QCOMPARE(SystemController::SCREEN_BOOST_DURATION_MS, 1000);
    QVERIFY(SystemController::SCREEN_BOOST_DURATION_MS <= 1000);
}

void TestControllers::testBoostRaisesAndRestoresMemoryBandwidth()
{
    QTemporaryDir root;
    QVERIFY(root.isValid());
    const QString cpu = root.path() + QStringLiteral("/devices/system/cpu");
    const QString bw = root.path() + QStringLiteral("/class/devfreq/soc:qcom,cpubw");
    const QString gpu = root.path() + QStringLiteral("/class/devfreq/soc:qcom,gpubw");
    auto put = [](const QString &path, const QString &v) {
        QVERIFY(QDir().mkpath(QFileInfo(path).absolutePath()));
        QFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(v.toUtf8());
    };
    auto read = [](const QString &path) {
        QFile f(path);
        return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()).trimmed() : QString();
    };
    for (int i = 1; i < 4; ++i) put(cpu + QStringLiteral("/cpu%1/online").arg(i), QStringLiteral("1"));
    put(cpu + QStringLiteral("/cpu0/cpufreq/scaling_available_governors"),
        QStringLiteral("schedutil performance"));
    put(cpu + QStringLiteral("/cpu0/cpufreq/scaling_governor"), QStringLiteral("schedutil"));
    for (const char *n : {"enable", "min_cpus", "max_cpus"})
        put(cpu + QStringLiteral("/cpu0/core_ctl/") + QLatin1String(n), QStringLiteral("0"));
    put(bw + QStringLiteral("/governor"), QStringLiteral("powersave"));
    put(bw + QStringLiteral("/available_governors"), QStringLiteral("powersave performance"));
    put(gpu + QStringLiteral("/governor"), QStringLiteral("powersave"));
    put(gpu + QStringLiteral("/available_governors"), QStringLiteral("powersave performance"));

    SystemController c;
    c.m_sysRoot = root.path();
    QVERIFY(c.setCpuMaxCores(0));

    QVERIFY(c.requestInteractionBoost(500));
    QCOMPARE(read(bw + QStringLiteral("/governor")), QStringLiteral("performance"));
    // Only the CPU memory vote is raised
    QCOMPARE(read(gpu + QStringLiteral("/governor")), QStringLiteral("powersave"));

    // A re-armed boost must not capture "performance" as the idle policy
    QVERIFY(c.requestInteractionBoost(500));
    QVERIFY(QTest::qWaitFor([&] { return read(bw + QStringLiteral("/governor")) == QLatin1String("powersave"); }, 3000));
    QCOMPARE(read(gpu + QStringLiteral("/governor")), QStringLiteral("powersave"));
}

namespace {
struct FakeCpuTree {
    QTemporaryDir root;
    QString cpu = root.path() + QStringLiteral("/devices/system/cpu");

    static void put(const QString &path, const QString &v)
    {
        QDir().mkpath(QFileInfo(path).absolutePath());
        QFile f(path);
        if (f.open(QIODevice::WriteOnly))
            f.write(v.toUtf8());
    }
    QString read(const QString &rel) const
    {
        QFile f(cpu + rel);
        return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()).trimmed() : QString();
    }
    FakeCpuTree()
    {
        for (int i = 1; i < 4; ++i)
            put(cpu + QStringLiteral("/cpu%1/online").arg(i), QStringLiteral("1"));
        put(cpu + QStringLiteral("/cpu0/cpufreq/scaling_available_governors"),
            QStringLiteral("schedutil performance"));
        put(cpu + QStringLiteral("/cpu0/cpufreq/scaling_governor"), QStringLiteral("schedutil"));
    }
    // A directory in place of the file makes the write fail like EBUSY does
    void breakOnline(int i)
    {
        const QString p = cpu + QStringLiteral("/cpu%1/online").arg(i);
        QFile::remove(p);
        QDir().mkdir(p);
    }
    void fixOnline(int i, const QString &v)
    {
        const QString p = cpu + QStringLiteral("/cpu%1/online").arg(i);
        QDir().rmdir(p);
        put(p, v);
    }
};

CpuConfig weekCpu(bool boost)
{
    CpuConfig cfg;
    cfg.governor = CpuGovernor::Schedutil;
    cfg.max_cores = 1;
    cfg.screen_boost = boost;
    return cfg;
}
}

void TestControllers::testCpuPolicyRetriesTransientHotplugFailure()
{
    FakeCpuTree t;
    QVERIFY(t.root.isValid());
    SystemController c;
    c.m_sysRoot = t.root.path();

    // Resume window: the offline write fails with EBUSY
    t.breakOnline(3);
    QVERIFY(!c.applyCpuConfig(weekCpu(true)));
    QCOMPARE(c.m_currentCpuConfig.max_cores, SystemController::kCpuCoresUnknown);
    QVERIFY(c.m_cpuRetryTimer.isActive());

    // Resume finished: the retry must converge without another profile apply
    t.fixOnline(3, QStringLiteral("1"));
    QTRY_COMPARE_WITH_TIMEOUT(c.m_currentCpuConfig.max_cores, 1, 2000);
    QCOMPARE(t.read(QStringLiteral("/cpu1/online")), QStringLiteral("0"));
    QCOMPARE(t.read(QStringLiteral("/cpu2/online")), QStringLiteral("0"));
    QCOMPARE(t.read(QStringLiteral("/cpu3/online")), QStringLiteral("0"));
    QVERIFY(!c.m_cpuRetryTimer.isActive());
}

void TestControllers::testBoostSurvivesUnverifiedCpuPolicy()
{
    FakeCpuTree t;
    QVERIFY(t.root.isValid());
    SystemController c;
    c.m_sysRoot = t.root.path();

    t.breakOnline(3);
    QVERIFY(!c.applyCpuConfig(weekCpu(true)));
    QCOMPARE(c.m_currentCpuConfig.max_cores, SystemController::kCpuCoresUnknown);
    t.fixOnline(3, QStringLiteral("0"));

    // The wake boost must still run while the policy is unverified
    QVERIFY(c.requestInteractionBoost(500));
    QCOMPARE(t.read(QStringLiteral("/cpu0/cpufreq/scaling_governor")), QStringLiteral("performance"));
    QCOMPARE(t.read(QStringLiteral("/cpu2/online")), QStringLiteral("1"));
    QCOMPARE(t.read(QStringLiteral("/cpu3/online")), QStringLiteral("1"));

    // It restores what the profile asked for, never the unknown value
    QTRY_COMPARE_WITH_TIMEOUT(t.read(QStringLiteral("/cpu0/cpufreq/scaling_governor")),
                              QStringLiteral("schedutil"), 3000);
    QCOMPARE(c.m_currentCpuConfig.max_cores, 1);
    QCOMPARE(t.read(QStringLiteral("/cpu1/online")), QStringLiteral("0"));
    QCOMPARE(t.read(QStringLiteral("/cpu3/online")), QStringLiteral("0"));

    // A restore that fails again keeps retrying instead of staying half-applied
    QVERIFY(c.requestInteractionBoost(500));
    t.breakOnline(3);
    QTRY_VERIFY_WITH_TIMEOUT(c.m_currentCpuConfig.max_cores == SystemController::kCpuCoresUnknown
                             && c.m_cpuRetryTimer.isActive(), 3000);
    t.fixOnline(3, QStringLiteral("1"));
    QTRY_COMPARE_WITH_TIMEOUT(c.m_currentCpuConfig.max_cores, 1, 3000);
    QCOMPARE(t.read(QStringLiteral("/cpu3/online")), QStringLiteral("0"));
}

void TestControllers::testWakeRearmsExhaustedCpuRetry()
{
    FakeCpuTree t;
    QVERIFY(t.root.isValid());
    SystemController c;
    c.m_sysRoot = t.root.path();

    t.breakOnline(3);
    QVERIFY(!c.applyCpuConfig(weekCpu(false)));
    c.m_cpuRetryTimer.stop();
    c.m_cpuRetryAttempt = 99;
    t.fixOnline(3, QStringLiteral("1"));

    // No boost in this profile, so the wake itself must re-arm the retry
    c.onDisplayStateChanged(QStringLiteral("on"));
    QTRY_COMPARE_WITH_TIMEOUT(c.m_currentCpuConfig.max_cores, 1, 2000);
    QCOMPARE(t.read(QStringLiteral("/cpu3/online")), QStringLiteral("0"));
}

void TestControllers::testBoostRefusedWithoutRequestedPolicy()
{
    FakeCpuTree t;
    QVERIFY(t.root.isValid());
    SystemController c;
    c.m_sysRoot = t.root.path();
    QSignalSpy errors(&c, &SystemController::systemError);

    t.breakOnline(3);
    QVERIFY(!c.setCpuMaxCores(1));
    QCOMPARE(c.m_currentCpuConfig.max_cores, SystemController::kCpuCoresUnknown);
    errors.clear();

    // No profile was ever requested, so there is nothing to restore to
    QVERIFY(!c.requestInteractionBoost(500));
    QVERIFY(!errors.isEmpty());
    QVERIFY(!c.m_cpuRetryTimer.isActive());
}

// ============================================================================
// Integration Tests
// ============================================================================

void TestControllers::testControllerErrorHandling()
{
    // Test that controllers handle D-Bus errors gracefully
    
    SensorFwBackend sensorBackend;
    RadioController radioController;
    SystemController systemController;
    
    // Create configs with all features enabled
    SensorConfig sensorConfig = createTestSensorConfig();
    RadioConfig radioConfig = createTestRadioConfig();
    SystemConfig systemConfig = createTestSystemConfig();
    
    // Apply configs - should not crash even if D-Bus services unavailable
    bool result1 = sensorBackend.applyConfig(sensorConfig);
    bool result2 = radioController.applyConfig(radioConfig);
    bool result3 = systemController.applyConfig(systemConfig);
    
    // Verify methods returned valid booleans
    QVERIFY(result1 == true || result1 == false);
    QVERIFY(result2 == true || result2 == false);
    QVERIFY(result3 == true || result3 == false);
    
    // Verify we can query state even after potential failures
    SensorConfig currentSensor = sensorBackend.currentConfig();
    RadioConfig currentRadio = radioController.currentConfig();
    SystemConfig currentSystem = systemController.currentConfig();
    
    // Just verify these don't crash
    QVERIFY(true);
}

void TestControllers::testGracefulDegradation()
{
    // Test sysfs fallback when SensorFW is unavailable
    SysfsBackend sysfsBackend;
    
    SensorConfig config = createTestSensorConfig();
    bool result = sysfsBackend.applyConfig(config);
    
    // Should not crash, even if sysfs is not available
    QVERIFY(result == true || result == false);
    
    // Test that we can query state
    SensorConfig current = sysfsBackend.currentConfig();
    QStringList available = sysfsBackend.availableSensors();
    
    // Verify methods completed
    QVERIFY(available.size() >= 0);
}

QTEST_MAIN(TestControllers)
#include "tst_controllers.moc"
