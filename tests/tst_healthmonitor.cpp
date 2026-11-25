#include <QtTest/QtTest>
#include <QFile>
#include <QSaveFile>
#include <QTemporaryDir>
#include <QDateTime>
#include <sqlite3.h>
#include <sys/timerfd.h>

#include "fakesensorcontroller.h"
#include "healthmonitor.h"
#include "healthstore.h"
#include "sensorleasemanager.h"

class TestHealthMonitor : public QObject
{
    Q_OBJECT

private slots:
    void testFreshHealthDefaults();
    void testTenMinuteSettingAndRawMotionIndependence();
    void testStaleHeartRateDeduplication();
    void testTenMinuteBurstReleasesLease();
    void testHighHeartRateWaitsForFreshSignalAndLeavesStepsActive();
    void testHighHeartRateTimesOutWithoutRetryAndStopsForWorkout();
    void testHighHeartRateDoesNotStreamWithoutSuspendSupport();
    void testHealthSettingsReloadAcrossAtomicReplacements();
    void testExplicitHeartRateMiss();
    void testStepCounterUnavailableIsExplicit();
    void testScreenWakeDrainsDedicatedStepCounterWithoutAnotherLease();
    void testLateSensorReadinessResumesStepLease();
    void testStepBaselineSurvivesRestart();
    void testAtomicStepFlushRetainsPendingData();
    void testHealthSchemaMigrationPreservesSamples();
    void testWorkoutImportLedgerSurvivesReopen();

private:
    static void useTestWakeAlarm(HealthMonitor &monitor, const QString &path);
    static void advanceAlarm(HealthMonitor &monitor);
    static void replaceSettings(const QString &path, const QByteArray &contents);
};

void TestHealthMonitor::testTenMinuteSettingAndRawMotionIndependence()
{
    HealthSettings settings;
    settings.enabled = true;
    settings.heartRate.enabled = true;
    settings.heartRate.samplingMode = QStringLiteral("ten_minute_burst");
    settings.heartRate.cadenceSeconds = 600;
    settings.steps.enabled = true;

    const QJsonDocument restoredDoc(settings.toJson());
    const HealthSettings restored =
        HealthSettings::fromJson(restoredDoc.object());
    QCOMPARE(restored.heartRate.samplingMode,
             QStringLiteral("ten_minute_burst"));
    QCOMPARE(restored.heartRate.cadenceSeconds, 600);

    SensorConfig profile;
    profile.accelerometer = SensorMode::Off;
    profile.gyroscope = SensorMode::Off;
    profile.heart_rate = SensorMode::High;
    const SensorConfig effective = restored.effectiveSensorConfig(profile);
    QCOMPARE(effective.accelerometer, SensorMode::Off);
    QCOMPARE(effective.gyroscope, SensorMode::Off);
    QCOMPARE(effective.heart_rate, SensorMode::Off);
    QCOMPARE(restored.effectiveSensorConfig(profile, true).heart_rate,
             SensorMode::High);
}

void TestHealthMonitor::testFreshHealthDefaults()
{
    const HealthSettings fresh;
    QVERIFY(fresh.enabled);
    QVERIFY(fresh.heartRate.enabled);
    QCOMPARE(fresh.heartRate.samplingMode,
             QStringLiteral("ten_minute_burst"));
    QCOMPARE(fresh.heartRate.cadenceSeconds, 600);
    QVERIFY(fresh.steps.enabled);

    const HealthSettings parsed = HealthSettings::fromJson(QJsonObject());
    QVERIFY(parsed.enabled);
    QVERIFY(parsed.heartRate.enabled);
    QVERIFY(parsed.steps.enabled);
    QCOMPARE(parsed.heartRate.samplingMode,
             QStringLiteral("ten_minute_burst"));
}

void TestHealthMonitor::testStaleHeartRateDeduplication()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    HealthStore store(dir.path() + QStringLiteral("/health.db"));
    QVERIFY(store.open());
    store.close();

    FakeSensorController controller;
    controller.ready = true;
    controller.available << QStringLiteral("heart_rate");
    SensorLeaseManager leases(&controller);
    HealthMonitor monitor(&store, &controller, &leases, dir.path());

    SensorController::SensorReading reading;
    reading.valid = true;
    reading.fresh = true;
    reading.value = 72;
    reading.quality = 0;
    reading.sourceTimestampMs = 1000;
    reading.observedAtMs = 1000;
    reading.sequence = 1;
    reading.backendGeneration = 1;
    reading.sessionMarker = 10;
    reading.source = QStringLiteral("sensorfw");
    reading.timestampOrigin = QStringLiteral("test_source");

    QVERIFY(monitor.acceptHeartRateReading(reading));
    QVERIFY(!monitor.acceptHeartRateReading(reading));
    reading.backendGeneration = 2;
    reading.sessionMarker = 11;
    QVERIFY(monitor.acceptHeartRateReading(reading));
    reading.backendGeneration = 2;
    reading.sessionMarker = 11;
    reading.sourceTimestampMs = 2000;
    reading.observedAtMs = 2000;
    reading.sequence = 2;
    QVERIFY(monitor.acceptHeartRateReading(reading));

    monitor.flushBuffer();
    QVERIFY(store.open());
    const QJsonArray samples =
        store.querySamples(QStringLiteral("hr"), 0, 3000);
    store.close();
    QCOMPARE(samples.size(), 3);
    QCOMPARE(samples.at(0).toObject().value(QStringLiteral("quality")).toInt(), 0);
}

void TestHealthMonitor::testTenMinuteBurstReleasesLease()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    HealthStore store(dir.path() + QStringLiteral("/health.db"));
    FakeSensorController controller;
    controller.available << QStringLiteral("heart_rate");
    SensorLeaseManager leases(&controller);
    HealthMonitor monitor(&store, &controller, &leases, dir.path());

    HealthSettings settings;
    settings.enabled = true;
    settings.heartRate.enabled = true;
    settings.heartRate.samplingMode = QStringLiteral("ten_minute_burst");
    settings.heartRate.cadenceSeconds = 600;
    monitor.setSettings(settings);
    SensorConfig profile;
    profile.heart_rate = SensorMode::Off;
    monitor.onProfileChanged(profile);
    monitor.start();

    monitor.startHeartRateBurst();
    QCOMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 1);
    QCOMPARE(controller.appliedIntervalMs(QStringLiteral("heart_rate")), 1000);

    controller.heartRate.valid = true;
    controller.heartRate.fresh = true;
    controller.heartRate.value = 68;
    controller.heartRate.quality = 0;
    controller.heartRate.sourceTimestampMs = QDateTime::currentMSecsSinceEpoch();
    controller.heartRate.observedAtMs =
        controller.heartRate.sourceTimestampMs;
    controller.heartRate.sequence = 1;
    controller.heartRate.source = QStringLiteral("sensorfw");
    controller.heartRate.timestampOrigin =
        QStringLiteral("sensorfw_observation");
    monitor.onHeartRatePoll();

    QCOMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 0);
    QCOMPARE(controller.appliedIntervalMs(QStringLiteral("heart_rate")), 0);
    QVERIFY(!monitor.m_heartRateBurstActive);
    monitor.stop();
}

void TestHealthMonitor::useTestWakeAlarm(
    HealthMonitor &monitor, const QString &path)
{
    monitor.m_minuteHeartRateClock = CLOCK_BOOTTIME;
    monitor.m_wakeLockDirectory = path;
    for (const QString &node : {QStringLiteral("/wake_lock"),
                               QStringLiteral("/wake_unlock")}) {
        QFile file(path + node);
        QVERIFY(file.open(QIODevice::WriteOnly));
    }
}

void TestHealthMonitor::advanceAlarm(HealthMonitor &monitor)
{
    itimerspec timer{};
    timer.it_value.tv_nsec = 1;
    QVERIFY(::timerfd_settime(monitor.m_minuteHeartRateFd, 0,
                              &timer, nullptr) == 0);
}

void TestHealthMonitor::testHighHeartRateWaitsForFreshSignalAndLeavesStepsActive()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    HealthStore store(dir.path() + QStringLiteral("/health.db"));
    FakeSensorController controller;
    controller.available << QStringLiteral("heart_rate") << QStringLiteral("step_count");
    SensorLeaseManager leases(&controller);
    HealthMonitor monitor(&store, &controller, &leases, dir.path());
    useTestWakeAlarm(monitor, dir.path());
    monitor.start();
    const QString stepLease = monitor.m_stepLeaseId;
    QVERIFY(!stepLease.isEmpty());

    HealthSettings settings = monitor.settings();
    settings.heartRate.samplingMode = QStringLiteral("profile");
    settings.heartRate.minimumMode = SensorMode::High;
    monitor.setSettings(settings);
    QCOMPARE(monitor.m_stepLeaseId, stepLease);
    QVERIFY(!monitor.m_sampleTimer->isActive());
    QVERIFY(leases.hasLease(stepLease));

    SensorConfig profile;
    profile.heart_rate = SensorMode::High;
    monitor.onProfileChanged(profile);
    QCOMPARE(monitor.settings().effectiveSensorConfig(profile).heart_rate,
             SensorMode::Off);
    QCOMPARE(monitor.settings().effectiveSensorConfig(profile, true).heart_rate,
             SensorMode::High);
    QCOMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 0);
    QCOMPARE(monitor.diagnostics().value(QStringLiteral("hr_cadence_seconds")).toInt(), 60);
    itimerspec next{};
    QVERIFY(::timerfd_gettime(monitor.m_minuteHeartRateFd, &next) == 0);
    QVERIFY(next.it_value.tv_sec >= 58 && next.it_value.tv_sec <= 60);

    advanceAlarm(monitor);
    QTRY_COMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 1);
    QVERIFY(monitor.m_minuteHeartRateWakeHeld);
    QFile wakeLock(dir.path() + QStringLiteral("/wake_lock"));
    QVERIFY(wakeLock.open(QIODevice::ReadOnly));
    const QList<QByteArray> hold = wakeLock.readAll().split(' ');
    QCOMPARE(hold.size(), 2);
    bool timeoutOk = false;
    const qint64 timeoutNs = hold.at(1).toLongLong(&timeoutOk);
    QVERIFY(timeoutOk && timeoutNs > 0 && timeoutNs < 60000000000LL);
    QVERIFY(!monitor.m_heartRatePollTimer->isActive());
    QVERIFY(::timerfd_gettime(monitor.m_minuteHeartRateFd, &next) == 0);
    QVERIFY(next.it_value.tv_sec >= 28 && next.it_value.tv_sec <= 30);

    SensorController::SensorReading reading;
    reading.valid = true;
    reading.fresh = true;
    reading.value = 72;
    reading.quality = 0;
    reading.observedAtMs = QDateTime::currentMSecsSinceEpoch();
    reading.sourceTimestampMs = reading.observedAtMs;
    reading.sequence = 1;
    reading.source = QStringLiteral("sensorfw");
    reading.timestampOrigin = QStringLiteral("sensorfw_property_observation");
    emit controller.heartRateReadingAvailable(reading);
    QCOMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 1);
    reading.timestampOrigin = QStringLiteral("sensorfw_signal_observation");
    reading.fresh = false;
    emit controller.heartRateReadingAvailable(reading);
    QCOMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 1);

    reading.fresh = true;
    emit controller.heartRateReadingAvailable(reading);
    QCOMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 0);
    QVERIFY(!monitor.m_minuteHeartRateWakeHeld);
    QFile wakeUnlock(dir.path() + QStringLiteral("/wake_unlock"));
    QVERIFY(wakeUnlock.open(QIODevice::ReadOnly));
    QCOMPARE(wakeUnlock.readAll(), hold.at(0));
    QCOMPARE(controller.appliedIntervalMs(QStringLiteral("heart_rate")), 0);
    QVERIFY(leases.hasLease(stepLease));
    emit controller.heartRateReadingAvailable(reading);
    monitor.stop();

    QVERIFY(store.open());
    const QJsonArray samples = store.querySamples(QStringLiteral("hr"), 0,
                                                  reading.observedAtMs + 1000);
    QCOMPARE(samples.size(), 1);
    const QJsonObject sample = samples.at(0).toObject();
    QCOMPARE(sample.value(QStringLiteral("source")).toString(), QStringLiteral("sensorfw"));
    QCOMPARE(sample.value(QStringLiteral("value")).toInt(), 72);
}

void TestHealthMonitor::testHighHeartRateTimesOutWithoutRetryAndStopsForWorkout()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    HealthStore store(dir.path() + QStringLiteral("/health.db"));
    FakeSensorController controller;
    controller.available << QStringLiteral("heart_rate") << QStringLiteral("step_count");
    SensorLeaseManager leases(&controller);
    HealthMonitor monitor(&store, &controller, &leases, dir.path());
    useTestWakeAlarm(monitor, dir.path());
    HealthSettings settings;
    settings.heartRate.samplingMode = QStringLiteral("profile");
    settings.heartRate.minimumMode = SensorMode::High;
    monitor.setSettings(settings);
    monitor.start();
    advanceAlarm(monitor);
    QTRY_COMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 1);

    SensorController::SensorReading reading;
    reading.source = QStringLiteral("sensorfw");
    reading.fault = QStringLiteral("no_contact");
    emit controller.heartRateReadingAvailable(reading);
    advanceAlarm(monitor);
    QTRY_COMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 0);
    QVERIFY(!monitor.m_minuteHeartRateWakeHeld);
    QVERIFY(!monitor.m_heartRateRetryTimer->isActive());
    QCOMPARE(monitor.diagnostics().value(QStringLiteral("hr_misses")).toInt(), 1);

    controller.failNextIntervalApply = true;
    advanceAlarm(monitor);
    QTRY_COMPARE(monitor.diagnostics().value(QStringLiteral("hr_misses")).toInt(), 2);
    QCOMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 0);
    QVERIFY(!monitor.m_minuteHeartRateWakeHeld);

    advanceAlarm(monitor);
    QTRY_COMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 1);
    monitor.setWorkoutActive(true);
    QCOMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 0);
    QCOMPARE(leases.leaseCount(QStringLiteral("step_count")), 1);
    QVERIFY(!monitor.m_minuteHeartRateWakeHeld);
    QVERIFY(!monitor.diagnostics().value(QStringLiteral("hr_wake_alarm_armed")).toBool());
    monitor.setWorkoutActive(false);
    QVERIFY(monitor.diagnostics().value(QStringLiteral("hr_wake_alarm_armed")).toBool());
    QCOMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 0);
    monitor.stop();

    QVERIFY(store.open());
    const qint64 end = QDateTime::currentMSecsSinceEpoch() + 1000;
    QCOMPARE(store.querySamples(QStringLiteral("hr"), 0, end).size(), 0);
    const QJsonArray misses = store.querySamples(QStringLiteral("hr_miss"), 0, end);
    QCOMPARE(misses.size(), 2);
    QCOMPARE(misses.at(0).toObject().value(QStringLiteral("metadata")).toObject()
                 .value(QStringLiteral("reason")).toString(), QStringLiteral("no_contact"));
    QCOMPARE(misses.at(1).toObject().value(QStringLiteral("metadata")).toObject()
                 .value(QStringLiteral("reason")).toString(), QStringLiteral("sensor_start_unverified"));
}

void TestHealthMonitor::testHighHeartRateDoesNotStreamWithoutSuspendSupport()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    HealthStore store(dir.path() + QStringLiteral("/health.db"));
    FakeSensorController controller;
    controller.available << QStringLiteral("heart_rate") << QStringLiteral("step_count");
    SensorLeaseManager leases(&controller);
    HealthMonitor monitor(&store, &controller, &leases, dir.path());
    monitor.m_minuteHeartRateClock = CLOCK_BOOTTIME;
    monitor.m_wakeLockDirectory = dir.path();

    HealthSettings settings;
    settings.heartRate.samplingMode = QStringLiteral("profile");
    settings.heartRate.minimumMode = SensorMode::High;
    monitor.setSettings(settings);
    monitor.start();
    const QJsonObject diagnostics = monitor.diagnostics();
    QVERIFY(!diagnostics.value(QStringLiteral("hr_wake_alarm_armed")).toBool());
    QVERIFY(!diagnostics.value(QStringLiteral("hr_minute_fault")).toString().isEmpty());
    QVERIFY(!monitor.m_sampleTimer->isActive());
    QCOMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 0);
    QCOMPARE(leases.leaseCount(QStringLiteral("step_count")), 1);
    monitor.stop();
}

void TestHealthMonitor::replaceSettings(const QString &path, const QByteArray &contents)
{
    QSaveFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QCOMPARE(file.write(contents), qint64(contents.size()));
    QVERIFY(file.commit());
}

void TestHealthMonitor::testHealthSettingsReloadAcrossAtomicReplacements()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    HealthStore store(dir.path() + QStringLiteral("/health.db"));
    FakeSensorController controller;
    controller.available << QStringLiteral("heart_rate") << QStringLiteral("step_count");
    SensorLeaseManager leases(&controller);
    HealthMonitor monitor(&store, &controller, &leases, dir.path());
    useTestWakeAlarm(monitor, dir.path());
    monitor.start();

    const QString path = dir.filePath(QStringLiteral("health_settings.json"));
    const QString stepLease = monitor.m_stepLeaseId;
    QVERIFY(!QFile::exists(path));
    QVERIFY(!stepLease.isEmpty());

    auto settings = monitor.settings();
    settings.retentionDays = 90;
    settings.heartRate.samplingMode = QStringLiteral("profile");
    settings.heartRate.minimumMode = SensorMode::High;
    settings.heartRate.cadenceSeconds = 0;
    replaceSettings(path, QJsonDocument(settings.toJson()).toJson());
    QTRY_VERIFY(monitor.settings().usesMinuteHeartRateBurst());
    QVERIFY(monitor.diagnostics().value(QStringLiteral("hr_wake_alarm_armed")).toBool());
    QCOMPARE(monitor.m_stepLeaseId, stepLease);

    advanceAlarm(monitor);
    QTRY_COMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 1);
    settings.retentionDays = 120;
    replaceSettings(path, QJsonDocument(settings.toJson()).toJson());
    QTRY_COMPARE(monitor.settings().retentionDays, 120);
    QVERIFY(leases.hasLease(monitor.m_heartRateLeaseId));
    QCOMPARE(monitor.m_stepLeaseId, stepLease);

    replaceSettings(path, QByteArrayLiteral("{\"enabled\":"));
    QTRY_VERIFY(!monitor.diagnostics()
        .value(QStringLiteral("settings_reload_fault")).toString().isEmpty());
    QCOMPARE(monitor.settings().retentionDays, 120);
    QVERIFY(leases.hasLease(monitor.m_heartRateLeaseId));

    QVERIFY(QFile::remove(path));
    QTRY_VERIFY(monitor.m_settingsWatcher.files().isEmpty());
    settings.heartRate.enabled = false;
    auto restored = settings.toJson();
    restored.remove(QStringLiteral("retention_days"));
    replaceSettings(path, QJsonDocument(restored).toJson());
    QTRY_VERIFY(!monitor.settings().heartRate.enabled);
    QCOMPARE(monitor.settings().retentionDays, 120);
    QCOMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 0);
    QVERIFY(!monitor.diagnostics().value(QStringLiteral("hr_wake_alarm_armed")).toBool());
    QVERIFY(monitor.diagnostics().value(QStringLiteral("settings_reload_fault")).toString().isEmpty());
    QCOMPARE(monitor.m_stepLeaseId, stepLease);
    monitor.stop();
}

void TestHealthMonitor::testExplicitHeartRateMiss()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    HealthStore store(dir.path() + QStringLiteral("/health.db"));
    FakeSensorController controller;
    controller.available << QStringLiteral("heart_rate");
    SensorLeaseManager leases(&controller);
    HealthMonitor monitor(&store, &controller, &leases, dir.path());

    HealthSettings settings;
    settings.enabled = true;
    settings.heartRate.enabled = true;
    settings.heartRate.samplingMode = QStringLiteral("ten_minute_burst");
    monitor.setSettings(settings);
    monitor.start();
    monitor.startHeartRateBurst();
    monitor.finishHeartRateAttempt(false, QStringLiteral("no_contact"));
    monitor.onHeartRateRetry();
    monitor.finishHeartRateAttempt(false, QStringLiteral("no_contact"));
    QVERIFY(!monitor.m_heartRateBurstActive);

    monitor.flushBuffer();
    QVERIFY(store.open());
    const QJsonArray misses =
        store.querySamples(QStringLiteral("hr_miss"), 0,
                           QDateTime::currentMSecsSinceEpoch() + 1000);
    store.close();
    QCOMPARE(misses.size(), 1);
    QCOMPARE(misses.at(0).toObject()
                 .value(QStringLiteral("quality")).toInt(), 2);
}

void TestHealthMonitor::testStepCounterUnavailableIsExplicit()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    HealthStore store(dir.path() + QStringLiteral("/health.db"));
    FakeSensorController controller;
    SensorLeaseManager leases(&controller);
    HealthMonitor monitor(&store, &controller, &leases, dir.path());

    HealthSettings settings;
    settings.enabled = true;
    settings.steps.enabled = true;
    monitor.setSettings(settings);
    monitor.start();

    QVERIFY(store.open());
    const QJsonArray misses =
        store.querySamples(QStringLiteral("steps_miss"), 0,
                           QDateTime::currentMSecsSinceEpoch() + 1000);
    store.close();
    QCOMPARE(misses.size(), 1);
    QCOMPARE(misses.at(0).toObject()
                 .value(QStringLiteral("quality")).toInt(), 2);
    QCOMPARE(monitor.m_stepLastFault,
             QStringLiteral("sensor_unavailable"));
}

void TestHealthMonitor::testScreenWakeDrainsDedicatedStepCounterWithoutAnotherLease()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    HealthStore store(dir.filePath(QStringLiteral("health.db")));
    FakeSensorController controller;
    controller.available << QStringLiteral("step_count");
    SensorLeaseManager leases(&controller);
    HealthMonitor monitor(&store, &controller, &leases, dir.path());
    monitor.start();

    controller.stepCount.valid = true;
    controller.stepCount.fresh = true;
    controller.stepCount.value = 20;
    controller.stepCount.source = QStringLiteral("sensorfw");
    monitor.onStepTimer();
    const QString leaseId = monitor.m_stepLeaseId;
    QVERIFY(!leaseId.isEmpty());

    monitor.onDisplayStateChanged(QStringLiteral("off"));
    controller.stepCount.value = 60;
    monitor.onDisplayStateChanged(QStringLiteral("on"));
    QCOMPARE(monitor.m_lastStepCount, qint64(20));
    QTRY_COMPARE(monitor.m_lastStepCount, qint64(60));
    QCOMPARE(monitor.m_stepLeaseId, leaseId);
    QCOMPARE(controller.appliedIntervalMs(QStringLiteral("accelerometer")), 0);

    QVERIFY(!monitor.m_stepStateDirty);
    QVERIFY(store.open());
    const auto samples = store.querySamples(QStringLiteral("steps"), 0,
                                             QDateTime::currentMSecsSinceEpoch() + 1000);
    QCOMPARE(samples.size(), 1);
    QCOMPARE(samples.first().toObject().value(QStringLiteral("value")).toInt(), 40);
    QCOMPARE(store.stepCounterState(QStringLiteral("stepcountersensor")).counter,
             qint64(60));
    store.close();
    monitor.stop();
}

void TestHealthMonitor::testLateSensorReadinessResumesStepLease()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    HealthStore store(dir.path() + QStringLiteral("/health.db"));
    FakeSensorController controller;
    controller.ready = false;
    SensorLeaseManager leases(&controller);
    HealthMonitor monitor(&store, &controller, &leases, dir.path());

    HealthSettings settings;
    settings.enabled = true;
    settings.heartRate.enabled = false;
    settings.steps.enabled = true;
    monitor.setSettings(settings);
    monitor.start();
    QVERIFY(monitor.m_stepLeaseId.isEmpty());

    controller.ready = true;
    controller.available << QStringLiteral("step_count");
    controller.notifyBackendChanged();
    QTRY_VERIFY(!monitor.m_stepLeaseId.isEmpty());
    QTRY_VERIFY(monitor.m_stepTimer->isActive());
    QCOMPARE(leases.leaseCount(QStringLiteral("step_count")), 1);
    monitor.stop();
}

void TestHealthMonitor::testStepBaselineSurvivesRestart()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString dbPath = dir.path() + QStringLiteral("/health.db");

    {
        HealthStore store(dbPath);
        FakeSensorController controller;
        controller.available << QStringLiteral("step_count");
        SensorLeaseManager leases(&controller);
        HealthMonitor monitor(&store, &controller, &leases, dir.path());
        HealthSettings settings;
        settings.enabled = true;
        settings.steps.enabled = true;
        monitor.setSettings(settings);
        monitor.start();

        controller.stepCount.valid = true;
        controller.stepCount.fresh = true;
        controller.stepCount.value = 1000;
        controller.stepCount.quality = 0;
        controller.stepCount.sourceTimestampMs =
            QDateTime::currentMSecsSinceEpoch();
        controller.stepCount.observedAtMs =
            controller.stepCount.sourceTimestampMs;
        controller.stepCount.sequence = 1;
        controller.stepCount.source = QStringLiteral("sensorfw");
        controller.stepCount.timestampOrigin =
            QStringLiteral("sensorfw_observation");
        monitor.collectStepSample();
        monitor.flushBuffer();
        monitor.stop();
    }

    {
        HealthStore store(dbPath);
        FakeSensorController controller;
        controller.available << QStringLiteral("step_count");
        SensorLeaseManager leases(&controller);
        HealthMonitor monitor(&store, &controller, &leases, dir.path());
        monitor.start();
        QCOMPARE(monitor.m_lastStepCount, static_cast<qint64>(1000));

        controller.stepCount.valid = true;
        controller.stepCount.fresh = true;
        controller.stepCount.value = 1015;
        controller.stepCount.quality = 0;
        controller.stepCount.sourceTimestampMs =
            QDateTime::currentMSecsSinceEpoch();
        controller.stepCount.observedAtMs =
            controller.stepCount.sourceTimestampMs;
        controller.stepCount.sequence = 2;
        controller.stepCount.source = QStringLiteral("sensorfw");
        controller.stepCount.timestampOrigin =
            QStringLiteral("sensorfw_observation");
        monitor.collectStepSample();
        monitor.flushBuffer();
        monitor.stop();
    }

    HealthStore store(dbPath);
    QVERIFY(store.open());
    const QJsonArray steps =
        store.querySamples(QStringLiteral("steps"), 0,
                           QDateTime::currentMSecsSinceEpoch() + 1000);
    store.close();
    QCOMPARE(steps.size(), 1);
    QCOMPARE(steps.at(0).toObject().value(QStringLiteral("value")).toDouble(),
             15.0);
}

void TestHealthMonitor::testAtomicStepFlushRetainsPendingData()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    HealthStore store(dir.path() + QStringLiteral("/health.db"));
    FakeSensorController controller;
    controller.available << QStringLiteral("step_count");
    SensorLeaseManager leases(&controller);
    HealthMonitor monitor(&store, &controller, &leases, dir.path());

    HealthStore::Sample sample;
    sample.ts = QDateTime::currentMSecsSinceEpoch();
    sample.metric = QStringLiteral("steps");
    sample.value = 7;
    sample.quality = 0;
    sample.source = QStringLiteral("sensorfw");
    sample.sourceTs = sample.ts;
    monitor.m_sampleBuffer.append(sample);
    monitor.m_stepStateDirty = true;
    monitor.m_lastStepCount = -1;

    monitor.flushBuffer();
    QCOMPARE(monitor.m_sampleBuffer.size(), 1);
    QVERIFY(monitor.m_stepStateDirty);

    QVERIFY(store.open());
    QCOMPARE(store.querySamples(QStringLiteral("steps"), 0,
        QDateTime::currentMSecsSinceEpoch() + 1000).size(), 0);
    store.close();
}

void TestHealthMonitor::testHealthSchemaMigrationPreservesSamples()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString dbPath = dir.path() + QStringLiteral("/legacy-health.db");

    sqlite3 *raw = nullptr;
    QCOMPARE(sqlite3_open(dbPath.toUtf8().constData(), &raw), SQLITE_OK);
    char *error = nullptr;
    QCOMPARE(sqlite3_exec(raw,
        "CREATE TABLE health_samples "
        "(ts INTEGER NOT NULL, metric TEXT NOT NULL, value REAL NOT NULL, "
        "quality INTEGER DEFAULT 0);"
        "INSERT INTO health_samples VALUES (1234, 'hr', 70, 0);",
        nullptr, nullptr, &error), SQLITE_OK);
    if (error)
        sqlite3_free(error);
    sqlite3_close(raw);

    HealthStore store(dbPath);
    QVERIFY(store.open());
    const QJsonArray samples =
        store.querySamples(QStringLiteral("hr"), 0, 2000);
    QCOMPARE(samples.size(), 1);
    QCOMPARE(samples.at(0).toObject().value(QStringLiteral("source")).toString(),
             QStringLiteral("unknown"));

    HealthStore::StepCounterState state;
    state.valid = true;
    state.source = QStringLiteral("stepcountersensor");
    state.counter = 42;
    state.sourceTs = 2000;
    state.localDay = QStringLiteral("2026-11-18");
    state.updatedAt = 2001;
    QVERIFY(store.setStepCounterState(state));
    QCOMPARE(store.stepCounterState(QStringLiteral("stepcountersensor")).counter,
             static_cast<qint64>(42));
    store.close();
}

void TestHealthMonitor::testWorkoutImportLedgerSurvivesReopen()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString dbPath = dir.path() + QStringLiteral("/health.db");
    QJsonObject envelope;
    envelope[QStringLiteral("schema_version")] = 1;
    envelope[QStringLiteral("idempotency_key")] =
        QStringLiteral("companion-reopen-1");
    envelope[QStringLiteral("workout")] = QJsonObject{
        {QStringLiteral("type"), QStringLiteral("hike")},
        {QStringLiteral("startTime"),
         static_cast<double>(QDateTime::currentSecsSinceEpoch() - 120)},
        {QStringLiteral("duration"), 120}
    };
    envelope[QStringLiteral("samples")] = QJsonArray();
    const QString payload = QString::fromUtf8(
        QJsonDocument(envelope).toJson(QJsonDocument::Compact));
    QString sessionId;
    {
        HealthStore store(dbPath);
        QVERIFY(store.open());
        const QJsonObject reply =
            store.importWorkoutEnvelope(payload);
        QVERIFY(reply.value(QStringLiteral("accepted")).toBool());
        sessionId = reply.value(QStringLiteral("session_id")).toString();
        store.close();
    }
    HealthStore reopened(dbPath);
    QVERIFY(reopened.open());
    const QJsonObject duplicate =
        reopened.importWorkoutEnvelope(payload);
    QVERIFY(duplicate.value(QStringLiteral("duplicate")).toBool());
    QCOMPARE(duplicate.value(QStringLiteral("session_id")).toString(),
             sessionId);
    QCOMPARE(duplicate.value(QStringLiteral("status")).toString(),
             QStringLiteral("duplicate"));
    QCOMPARE(reopened.recentWorkouts(10).size(), 1);
    reopened.close();
}

QTEST_MAIN(TestHealthMonitor)
#include "tst_healthmonitor.moc"
