#include <QtTest/QtTest>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QTemporaryDir>
#include <QDateTime>
#include <QProcess>
#include <QProcessEnvironment>
#include <cstdlib>
#include <sqlite3.h>
#include <sys/timerfd.h>
#include <sys/epoll.h>

#include "fakesensorcontroller.h"
#include "healthmonitor.h"
#include "activityclassifier.h"
#include "healthstore.h"
#include "sensorleasemanager.h"

class TestHealthMonitor : public QObject
{
    Q_OBJECT

private slots:
    void testFreshHealthDefaults();
    void testTenMinuteSettingAndRawMotionIndependence();
    void testTenMinuteHealthWakeCoalescesStepRecovery();
    void testHeartRateStaysInRamUntilWakeOrHour();
    void testTenMinuteWakeFailureFlushesWithoutRetry();
    void testTenMinuteWakeUnavailableIsExplicit();
    void testProfilePolicyLimitsWithoutChangingSavedSettings();
    void testStaleHeartRateDeduplication();
    void testTenMinuteBurstReleasesLease();
    void testTenMinuteNoContactKeepsTenMinuteCadence();
    void testTenMinuteNoContactFinishesAfterConfirmation();
    void testStillWearerBacksOffHeartRateBursts();
    void testHeartRateMissRetriesNextTickEvenWhenStill();
    void testOffWristBacksOffAfterRepeatedNoContact();
    void testUnreportedStepCounterCountsAsNoMotionForBackoff();
    void testCachedContactDoesNotCutOffFreshCapture();
    void testUnconfirmedContactTimesOutWithoutRetry();
    void testFullWindowQualityMissEndsBurstWithoutRetry();
    void testHighHeartRateWaitsForFreshSignalAndLeavesStepsActive();
    void testHighHeartRateTimesOutWithoutRetryAndStopsForWorkout();
    void testHighHeartRateDoesNotStreamWithoutSuspendSupport();
    void testHealthSettingsReloadAcrossAtomicReplacements();
    void testAdaptiveActivityUsesActiveCadenceAndOffWristFallback();
    void testAdaptiveActivityUnavailableKeepsTenMinuteFallback();
    void testAdaptiveActivityApRawCapabilityIsNeverLeased();
    void testAdaptiveActivityRequiresFreshQualifiedGate();
    void testAdaptiveActivityRestartDoesNotReviveGate();
    void testActivityClassifierRequiresSustainedMotion();
    void testAdaptiveActivitySettingsValidateBounds();
    void testAdaptiveIdleAndStrongStepEvidencePolicy();
    void testAdaptiveFreshnessCoarseRenewalAndResetPolicy();
    void testAdaptiveBatteryGateBlocksEscalation();
    void testAdaptiveProbeBudgetBlocksFifthProbe();
    void testExplicitHeartRateMiss();
    void testStepCounterUnavailableIsExplicit();
    void testScreenOffStepTimerCommitsWithoutAnotherWake();
    void testStepSignalCommitsImmediatelyWithoutAnotherWake();
    void testStepSignalSurvivesProcessExitWithOpenStore();
    void testScreenWakeDrainsDedicatedStepCounterWithoutAnotherLease();
    void testLateSensorReadinessResumesStepLease();
    void testStepBaselineSurvivesRestart();
    void testStepCounterResetCarriesForwardAcrossRestart();
    void testStepCounterNewBootEpochCarriesRawCounter();
    void testAtomicStepFlushRetainsPendingData();
    void testPersistentFlushFailureBoundsMemoryWithoutAdvancingBaseline();
    void testFailedStopJournalsAndRecoversWithoutDuplicates();
    void testStopFailsExplicitlyWhenAllStorageFails();
    void testCommittedReplayWithJournalPresentIsIdempotent();
    void testUnreadableJournalBlocksIngestionAndIsPreserved();
    void testHealthSchemaMigrationPreservesSamples();
    void testWorkoutImportLedgerSurvivesReopen();
    void testMovementBurstPiggybacksOnPeriodicHrWakeAndRecordsSample();
    void testHeartRateCadenceAllowListAcceptsAndRejectsValues();
    void testChargingGateSkipsHeartRateBurstWhenConfigured();
    void testConsumptionSampleRecordsOffWristBackoffOutcome();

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
    QVERIFY(restored.activity.enabled);
    QVERIFY(!restored.activity.diagnostics);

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
    QVERIFY(fresh.activity.enabled);
    QVERIFY(!fresh.activity.diagnostics);

    const HealthSettings parsed = HealthSettings::fromJson(QJsonObject());
    QVERIFY(parsed.enabled);
    QVERIFY(parsed.heartRate.enabled);
    QVERIFY(parsed.steps.enabled);
    QVERIFY(parsed.activity.enabled);
    QCOMPARE(parsed.heartRate.samplingMode,
             QStringLiteral("ten_minute_burst"));
}

void TestHealthMonitor::testTenMinuteHealthWakeCoalescesStepRecovery()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    HealthStore store(dir.filePath(QStringLiteral("health.db")));
    FakeSensorController controller;
    controller.available
        << QStringLiteral("heart_rate")
        << QStringLiteral("step_count");
    SensorLeaseManager leases(&controller);
    HealthMonitor monitor(&store, &controller, &leases, dir.path());
    useTestWakeAlarm(monitor, dir.path());
    monitor.start();
    monitor.onDisplayStateChanged(QStringLiteral("off"));

    QVERIFY(!monitor.m_sampleTimer->isActive());
    QVERIFY(monitor.m_minuteHeartRateFd >= 0);
    QVERIFY(monitor.m_minuteHeartRateEpollFd >= 0);
    QCOMPARE(monitor.m_healthWakeIntervalMs, 10 * 60 * 1000);
    QVERIFY(!monitor.m_stepTimer->isActive());
    QCOMPARE(controller.appliedIntervalMs(QStringLiteral("step_count")),
             10 * 60 * 1000);
    QCOMPARE(leases.leaseCount(QStringLiteral("step_count")), 1);
    const QJsonArray activeLeases =
        leases.diagnostics().value(QStringLiteral("leases")).toArray();
    int stepLeaseTtlMs = 0;
    for (const QJsonValue &value : activeLeases) {
        const QJsonObject lease = value.toObject();
        if (lease.value(QStringLiteral("sensor")).toString() ==
            QLatin1String("step_count")) {
            stepLeaseTtlMs = lease.value(QStringLiteral("ttl_ms")).toInt();
            break;
        }
    }
    QVERIFY(stepLeaseTtlMs >= 3 * 10 * 60 * 1000);
    QVERIFY(monitor.diagnostics()
                .value(QStringLiteral("step_recovery_coalesced")).toBool());
    QVERIFY(monitor.diagnostics()
                .value(QStringLiteral("hr_wake_alarm_armed")).toBool());

    controller.stepCount.valid = true;
    controller.stepCount.fresh = true;
    controller.stepCount.value = 25;
    controller.stepCount.quality = 0;
    controller.stepCount.source = QStringLiteral("sensorfw");
    controller.stepCount.sourceTimestampMs =
        QDateTime::currentMSecsSinceEpoch();
    controller.stepCount.timestampOrigin =
        QStringLiteral("sensorfw_property_observation");
    timespec boot{};
    QVERIFY(::clock_gettime(CLOCK_BOOTTIME, &boot) == 0);
    const qint64 bootMs =
        static_cast<qint64>(boot.tv_sec) * 1000 + boot.tv_nsec / 1000000;
    monitor.m_nextMinuteHeartRateMs = bootMs - 70000;
    advanceAlarm(monitor);
    QTRY_VERIFY(monitor.m_heartRateBurstActive);
    QCOMPARE(monitor.m_lastStepCount, qint64(25));
    QVERIFY(monitor.m_lastHeartRateWakeOverdueMs >= 60000);
    QVERIFY(monitor.m_nextMinuteHeartRateMs >= bootMs + 590000);
    QVERIFY(monitor.m_minuteHeartRateWakeHeld);
    epoll_event pending{};
    QCOMPARE(::epoll_wait(monitor.m_minuteHeartRateEpollFd, &pending, 1, 0), 0);
    const QJsonArray audit =
        leases.diagnostics().value(QStringLiteral("audit")).toArray();
    bool deliveryRecorded = false;
    for (const QJsonValue &value : audit) {
        const QJsonObject entry = value.toObject();
        if (entry.value(QStringLiteral("event")).toString() !=
            QLatin1String("hr_wake_alarm_delivered"))
            continue;
        const QJsonObject details =
            entry.value(QStringLiteral("details")).toObject();
        QCOMPARE(details.value(QStringLiteral("phase")).toString(),
                 QStringLiteral("cadence"));
        QVERIFY(details.value(QStringLiteral("overdue_ms")).toDouble() >= 60000);
        deliveryRecorded = true;
    }
    QVERIFY(deliveryRecorded);
    QVERIFY(!monitor.m_stepTimer->isActive());
    QVERIFY(!monitor.m_flushTimer->isActive());
    QVERIFY(store.open());
    QCOMPARE(store.stepCounterState(QStringLiteral("stepcountersensor")).counter,
             qint64(25));
    store.close();

    controller.heartRate.valid = true;
    controller.heartRate.fresh = true;
    controller.heartRate.value = 67;
    controller.heartRate.quality = 0;
    controller.heartRate.source = QStringLiteral("sensorfw");
    controller.heartRate.sourceTimestampMs =
        QDateTime::currentMSecsSinceEpoch();
    controller.heartRate.observedAtMs =
        controller.heartRate.sourceTimestampMs;
    controller.heartRate.sequence = 1;
    controller.heartRate.timestampOrigin =
        QStringLiteral("sensorfw_signal_observation");
    monitor.onHeartRatePoll();

    QVERIFY(!monitor.m_heartRateBurstActive);
    QVERIFY(!monitor.m_minuteHeartRateWakeHeld);
    // The reading stays in RAM. The coarse timer is only a backstop; the
    // next health wake writes it once an hour has passed.
    QVERIFY(monitor.m_flushTimer->isActive());
    QVERIFY(!monitor.m_sampleBuffer.isEmpty());
    monitor.flushIfDue();
    QVERIFY(!monitor.m_sampleBuffer.isEmpty());
    QVERIFY(monitor.m_minuteHeartRateFd >= 0);
    QCOMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 0);
    QCOMPARE(leases.leaseCount(QStringLiteral("step_count")), 1);
    monitor.stop();
}

void TestHealthMonitor::testHeartRateStaysInRamUntilWakeOrHour()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    HealthStore store(dir.filePath(QStringLiteral("health.db")));
    FakeSensorController controller;
    SensorLeaseManager leases(&controller);
    HealthMonitor monitor(&store, &controller, &leases, dir.path());
    HealthSettings settings;
    settings.enabled = true;
    monitor.setSettings(settings);
    monitor.start();

    HealthStore::Sample sample;
    sample.ts = QDateTime::currentMSecsSinceEpoch();
    sample.metric = QStringLiteral("hr");
    sample.value = 70;
    sample.quality = 0;
    sample.source = QStringLiteral("sensorfw");
    sample.sourceTs = sample.ts;
    monitor.m_sampleBuffer.append(sample);
    monitor.m_lastSuccessfulFlushMs = sample.ts;
    monitor.onDisplayStateChanged(QStringLiteral("off"));
    monitor.flushIfDue();
    QCOMPARE(monitor.m_sampleBuffer.size(), 1);

    monitor.onDisplayStateChanged(QStringLiteral("on"));
    QCOMPARE(monitor.m_sampleBuffer.size(), 0);
    QVERIFY(store.open());
    QCOMPARE(store.querySamples(QStringLiteral("hr"), 0, sample.ts + 1000).size(), 1);
    store.close();

    // The UI reads the store while the screen is on, so nothing waits.
    sample.ts += 1000;
    sample.value = 71;
    monitor.m_sampleBuffer.append(sample);
    monitor.flushIfDue();
    QCOMPARE(monitor.m_sampleBuffer.size(), 0);

    monitor.onDisplayStateChanged(QStringLiteral("off"));
    sample.ts += 1000;
    sample.value = 72;
    monitor.m_sampleBuffer.append(sample);
    monitor.m_lastSuccessfulFlushMs =
        QDateTime::currentMSecsSinceEpoch() - (60LL * 60 * 1000) - 1;
    monitor.flushIfDue();
    QCOMPARE(monitor.m_sampleBuffer.size(), 0);
    QVERIFY(store.open());
    QCOMPARE(store.querySamples(QStringLiteral("hr"), 0, sample.ts + 1000).size(), 3);
    store.close();
    monitor.stop();
}

void TestHealthMonitor::testTenMinuteWakeFailureFlushesWithoutRetry()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    HealthStore store(dir.filePath(QStringLiteral("health.db")));
    FakeSensorController controller;
    controller.available
        << QStringLiteral("heart_rate")
        << QStringLiteral("step_count");
    SensorLeaseManager leases(&controller);
    HealthMonitor monitor(&store, &controller, &leases, dir.path());
    useTestWakeAlarm(monitor, dir.path());
    monitor.start();

    controller.stepCount.valid = true;
    controller.stepCount.fresh = true;
    controller.stepCount.value = 31;
    controller.stepCount.source = QStringLiteral("sensorfw");
    controller.stepCount.sourceTimestampMs =
        QDateTime::currentMSecsSinceEpoch();
    advanceAlarm(monitor);
    QTRY_VERIFY(monitor.m_heartRateBurstActive);
    QVERIFY(monitor.m_minuteHeartRateWakeHeld);
    QFile wakeLock(dir.filePath(QStringLiteral("wake_lock")));
    QVERIFY(wakeLock.open(QIODevice::ReadOnly));
    const QList<QByteArray> hold = wakeLock.readAll().split(' ');
    QCOMPARE(hold.size(), 2);
    QCOMPARE(hold.first(), QByteArrayLiteral("bolide_hr_10m"));
    bool timeoutOk = false;
    const qint64 timeoutNs = hold.last().toLongLong(&timeoutOk);
    QVERIFY(timeoutOk);
    QCOMPARE(timeoutNs, 90000000000LL);
    QVERIFY(QFile::remove(dir.filePath(QStringLiteral("wake_unlock"))));

    monitor.failMinuteHeartRateAlarm(
        QStringLiteral("timer-notification-lost"));

    QVERIFY(!monitor.m_heartRateBurstActive);
    QVERIFY(!monitor.m_minuteHeartRateWakeHeld);
    QVERIFY(!monitor.m_heartRateRetryTimer->isActive());
    QVERIFY(!monitor.m_flushTimer->isActive());
    QCOMPARE(monitor.m_minuteHeartRateFd, -1);
    QVERIFY(monitor.diagnostics()
                .value(QStringLiteral("hr_wake_alarm_fault"))
                .toString()
                .contains(QStringLiteral("wake_unlock")));
    QCOMPARE(monitor.diagnostics().value(
                 QStringLiteral("hr_misses")).toInt(), 1);
    QCOMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 0);
    QCOMPARE(leases.leaseCount(QStringLiteral("step_count")), 1);
    QVERIFY(store.open());
    QCOMPARE(store.stepCounterState(
                 QStringLiteral("stepcountersensor")).counter, qint64(31));
    store.close();
    monitor.stop();
}

void TestHealthMonitor::testTenMinuteWakeUnavailableIsExplicit()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    HealthStore store(dir.filePath(QStringLiteral("health.db")));
    FakeSensorController controller;
    controller.available
        << QStringLiteral("heart_rate")
        << QStringLiteral("step_count");
    SensorLeaseManager leases(&controller);
    HealthMonitor monitor(&store, &controller, &leases, dir.path());
    HealthSettings retained = monitor.settings();
    retained.retentionDays = 73;
    QVERIFY(monitor.setSettings(retained));
    monitor.start();

    QVERIFY(!monitor.m_sampleTimer->isActive());
    QCOMPARE(monitor.m_minuteHeartRateFd, -1);
    QVERIFY(monitor.m_stepTimer->isActive());
    const QJsonObject diagnostics = monitor.diagnostics();
    QVERIFY(!diagnostics.value(
                 QStringLiteral("hr_wake_alarm_armed")).toBool());
    QVERIFY(!diagnostics.value(
                 QStringLiteral("hr_wake_alarm_fault")).toString().isEmpty());
    QCOMPARE(monitor.settings().retentionDays, 73);
    QVERIFY(monitor.settings().heartRate.enabled);
    QCOMPARE(monitor.settings().heartRate.samplingMode,
             QStringLiteral("ten_minute_burst"));
    QVERIFY(monitor.settings().steps.enabled);
    QCOMPARE(leases.leaseCount(QStringLiteral("step_count")), 1);
    monitor.stop();
}

void TestHealthMonitor::testProfilePolicyLimitsWithoutChangingSavedSettings()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    HealthStore store(dir.filePath(QStringLiteral("health.db")));
    FakeSensorController controller;
    controller.available
        << QStringLiteral("heart_rate")
        << QStringLiteral("step_count");
    SensorLeaseManager leases(&controller);
    HealthMonitor monitor(&store, &controller, &leases, dir.path());
    HealthSettings saved = monitor.settings();
    saved.retentionDays = 41;
    QVERIFY(monitor.setSettings(saved));
    monitor.start();
    QVERIFY(monitor.m_stepTimer->isActive());
    QCOMPARE(leases.leaseCount(QStringLiteral("step_count")), 1);

    QFile file(dir.filePath(QStringLiteral("health_settings.json")));
    QVERIFY(file.open(QIODevice::ReadOnly));
    const QByteArray savedFile = file.readAll();
    file.close();

    // Steps only: heart rate stops, steps keep counting.
    monitor.setProfilePolicy(false, true);
    QVERIFY(monitor.settings().heartRate.enabled);
    QVERIFY(!monitor.effectiveSettings().heartRate.enabled);
    QVERIFY(monitor.effectiveSettings().steps.enabled);
    QVERIFY(monitor.m_stepTimer->isActive());
    QCOMPARE(leases.leaseCount(QStringLiteral("step_count")), 1);

    // Time only: nothing is sampled, and the steps lease is released.
    monitor.setProfilePolicy(false, false);
    QVERIFY(monitor.settings().steps.enabled);
    QVERIFY(!monitor.effectiveSettings().steps.enabled);
    QVERIFY(!monitor.m_stepTimer->isActive());
    QCOMPARE(leases.leaseCount(QStringLiteral("step_count")), 0);
    QCOMPARE(monitor.diagnostics().value(
                 QStringLiteral("profile_steps_allowed")).toBool(), false);
    QCOMPARE(monitor.settings().retentionDays, 41);

    // Leaving the profile restores what the user saved.
    monitor.setProfilePolicy(true, true);
    QVERIFY(monitor.effectiveSettings().heartRate.enabled);
    QVERIFY(monitor.effectiveSettings().steps.enabled);
    QVERIFY(monitor.m_stepTimer->isActive());
    QCOMPARE(leases.leaseCount(QStringLiteral("step_count")), 1);

    QVERIFY(file.open(QIODevice::ReadOnly));
    QCOMPARE(file.readAll(), savedFile);
    file.close();
    monitor.stop();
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

    monitor.finishHeartRateAttempt(false, QStringLiteral("backend_restart"));
    QCOMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 0);
    QVERIFY(monitor.m_heartRateBurstActive);
    QVERIFY(monitor.m_heartRateRetryTimer->isActive());
    monitor.m_heartRateRetryTimer->stop();
    monitor.onHeartRateRetry();
    QCOMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 1);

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

    monitor.flushBuffer();
    QVERIFY(store.open());
    const QJsonArray samples =
        store.querySamples(QStringLiteral("hr"), 0,
                           QDateTime::currentMSecsSinceEpoch() + 1000);
    QCOMPARE(samples.size(), 1);
    const QJsonObject metadata =
        samples.at(0).toObject().value(QStringLiteral("metadata")).toObject();
    QVERIFY(metadata.value(QStringLiteral("burst")).toBool());
    QCOMPARE(metadata.value(QStringLiteral("attempts")).toInt(), 2);
    QCOMPARE(metadata.value(QStringLiteral("retries")).toInt(), 1);
    QCOMPARE(store.querySamples(QStringLiteral("hr_miss"), 0,
                               QDateTime::currentMSecsSinceEpoch() + 1000)
                 .size(),
             0);
    store.close();
    monitor.stop();
}

void TestHealthMonitor::testTenMinuteNoContactKeepsTenMinuteCadence()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    HealthStore store(dir.filePath(QStringLiteral("health.db")));
    FakeSensorController controller;
    controller.available
        << QStringLiteral("heart_rate")
        << QStringLiteral("step_count");
    SensorLeaseManager leases(&controller);
    HealthMonitor monitor(&store, &controller, &leases, dir.path());
    useTestWakeAlarm(monitor, dir.path());
    monitor.start();

    controller.stepCount.valid = true;
    controller.stepCount.fresh = true;
    controller.stepCount.value = 25;
    controller.stepCount.source = QStringLiteral("sensorfw");
    controller.stepCount.sourceTimestampMs =
        QDateTime::currentMSecsSinceEpoch();
    controller.stepCount.timestampOrigin =
        QStringLiteral("sensorfw_signal_observation");
    monitor.onStepCountReadingAvailable(controller.stepCount);

    const qint64 scheduledDeadline =
        monitor.m_nextMinuteHeartRateMs;
    monitor.startHeartRateBurst();
    QCOMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 1);
    monitor.finishHeartRateAttempt(false, QStringLiteral("no_contact"));
    QVERIFY(!monitor.m_heartRateBurstActive);
    QVERIFY(!monitor.m_heartRateRetryTimer->isActive());
    QCOMPARE(monitor.m_nextMinuteHeartRateMs,
             scheduledDeadline);

    monitor.startHeartRateBurst();
    QCOMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 1);
    monitor.finishHeartRateAttempt(false, QStringLiteral("no_contact"));
    QVERIFY(!monitor.m_heartRateBurstActive);

    monitor.startHeartRateBurst();
    QCOMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 1);
    QCOMPARE(monitor.diagnostics()
                 .value(QStringLiteral("hr_cadence_seconds")).toInt(),
             600);
    QCOMPARE(leases.leaseCount(QStringLiteral("step_count")), 1);
    monitor.stop();
}

void TestHealthMonitor::testTenMinuteNoContactFinishesAfterConfirmation()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    HealthStore store(dir.filePath(QStringLiteral("health.db")));
    FakeSensorController controller;
    controller.available << QStringLiteral("heart_rate")
                         << QStringLiteral("step_count");
    SensorLeaseManager leases(&controller);
    HealthMonitor monitor(&store, &controller, &leases, dir.path());
    useTestWakeAlarm(monitor, dir.path());
    monitor.start();

    monitor.startHeartRateBurst();
    QCOMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 1);
    timespec boot{};
    QVERIFY(::clock_gettime(CLOCK_BOOTTIME, &boot) == 0);
    monitor.m_minuteHeartRateDeadlineMs =
        static_cast<qint64>(boot.tv_sec) * 1000 +
        boot.tv_nsec / 1000000 + 90000;
    SensorController::SensorReading reading;
    reading.source = QStringLiteral("sensorfw");
    reading.timestampOrigin =
        QStringLiteral("sensorfw_signal_observation");
    reading.fault = QStringLiteral("no_contact");
    reading.observedAtMs = QDateTime::currentMSecsSinceEpoch();
    monitor.onMinuteHeartRateReading(reading);
    QVERIFY(monitor.m_heartRateBurstActive);

    monitor.m_heartRateAttemptStartedMs -= 5000;
    reading.observedAtMs = QDateTime::currentMSecsSinceEpoch();
    monitor.onMinuteHeartRateReading(reading);
    QVERIFY(!monitor.m_heartRateBurstActive);
    QCOMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 0);
    monitor.stop();
}

void TestHealthMonitor::testStillWearerBacksOffHeartRateBursts()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    HealthStore store(dir.filePath(QStringLiteral("health.db")));
    FakeSensorController controller;
    controller.available << QStringLiteral("heart_rate")
                         << QStringLiteral("step_count");
    SensorLeaseManager leases(&controller);
    HealthMonitor monitor(&store, &controller, &leases, dir.path());
    useTestWakeAlarm(monitor, dir.path());
    monitor.start();

    quint64 sequence = 0;
    auto setSteps = [&](int value) {
        controller.stepCount.valid = true;
        controller.stepCount.fresh = true;
        controller.stepCount.value = value;
        controller.stepCount.source = QStringLiteral("sensorfw");
        controller.stepCount.sourceTimestampMs =
            QDateTime::currentMSecsSinceEpoch();
        controller.stepCount.timestampOrigin =
            QStringLiteral("sensorfw_signal_observation");
        monitor.onStepCountReadingAvailable(controller.stepCount);
    };
    auto measure = [&]() {
        monitor.startHeartRateBurst();
        controller.heartRate.valid = true;
        controller.heartRate.fresh = true;
        controller.heartRate.value = 68;
        controller.heartRate.quality = 0;
        controller.heartRate.sourceTimestampMs =
            QDateTime::currentMSecsSinceEpoch();
        controller.heartRate.observedAtMs =
            controller.heartRate.sourceTimestampMs;
        controller.heartRate.sequence = ++sequence;
        controller.heartRate.source = QStringLiteral("sensorfw");
        controller.heartRate.timestampOrigin =
            QStringLiteral("sensorfw_observation");
        monitor.onHeartRatePoll();
        QVERIFY(!monitor.m_heartRateBurstActive);
    };

    setSteps(100);
    QVERIFY(!monitor.stillHeartRateBackoffApplies(true));
    measure();
    QVERIFY(monitor.m_lastHeartRateBurstSucceeded);
    QCOMPARE(monitor.m_stepsSinceHeartRateSuccess, qint64(0));
    QVERIFY(monitor.stillHeartRateBackoffApplies(true));
    QVERIFY(!monitor.stillHeartRateBackoffApplies(false));

    setSteps(110);
    QCOMPARE(monitor.m_stepsSinceHeartRateSuccess, qint64(10));
    QVERIFY(monitor.stillHeartRateBackoffApplies(true));
    monitor.onSampleTimer();
    QCOMPARE(monitor.diagnostics().value(QStringLiteral("hr_still_skips")).toInt(), 1);
    QVERIFY(!monitor.m_heartRateBurstActive);
    QCOMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 0);

    setSteps(140);
    QVERIFY(monitor.m_stepsSinceHeartRateSuccess >= 30);
    QVERIFY(!monitor.stillHeartRateBackoffApplies(true));
    monitor.onSampleTimer();
    QVERIFY(monitor.m_heartRateBurstActive);
    monitor.finishHeartRateAttempt(true, QString());

    measure();
    QVERIFY(monitor.stillHeartRateBackoffApplies(true));
    monitor.m_lastHeartRateSuccessBootMs -= 27 * 60 * 1000;
    QVERIFY(monitor.stillHeartRateBackoffApplies(true));
    monitor.m_lastHeartRateSuccessBootMs -= 60 * 1000;
    QVERIFY(!monitor.stillHeartRateBackoffApplies(true));

    measure();
    monitor.m_stepLastFault = QStringLiteral("read_failed");
    QVERIFY(!monitor.stillHeartRateBackoffApplies(true));
    monitor.m_stepLastFault.clear();
    QVERIFY(monitor.stillHeartRateBackoffApplies(true));
    monitor.setWorkoutActive(true);
    QVERIFY(!monitor.stillHeartRateBackoffApplies(true));
    monitor.stop();
}

void TestHealthMonitor::testHeartRateMissRetriesNextTickEvenWhenStill()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    HealthStore store(dir.filePath(QStringLiteral("health.db")));
    FakeSensorController controller;
    controller.available << QStringLiteral("heart_rate")
                         << QStringLiteral("step_count");
    SensorLeaseManager leases(&controller);
    HealthMonitor monitor(&store, &controller, &leases, dir.path());
    useTestWakeAlarm(monitor, dir.path());
    monitor.start();

    controller.stepCount.valid = true;
    controller.stepCount.fresh = true;
    controller.stepCount.value = 100;
    controller.stepCount.source = QStringLiteral("sensorfw");
    controller.stepCount.sourceTimestampMs =
        QDateTime::currentMSecsSinceEpoch();
    controller.stepCount.timestampOrigin =
        QStringLiteral("sensorfw_signal_observation");
    monitor.onStepCountReadingAvailable(controller.stepCount);

    monitor.startHeartRateBurst();
    controller.heartRate.valid = true;
    controller.heartRate.fresh = true;
    controller.heartRate.value = 68;
    controller.heartRate.quality = 0;
    controller.heartRate.sourceTimestampMs =
        QDateTime::currentMSecsSinceEpoch();
    controller.heartRate.observedAtMs =
        controller.heartRate.sourceTimestampMs;
    controller.heartRate.sequence = 1;
    controller.heartRate.source = QStringLiteral("sensorfw");
    controller.heartRate.timestampOrigin =
        QStringLiteral("sensorfw_observation");
    monitor.onHeartRatePoll();
    QVERIFY(monitor.stillHeartRateBackoffApplies(true));

    // An off-wrist or failed burst must be retried on the very next tick.
    monitor.startHeartRateBurst();
    monitor.finishHeartRateAttempt(false, QStringLiteral("no_contact"));
    QVERIFY(!monitor.stillHeartRateBackoffApplies(true));
    monitor.onSampleTimer();
    QVERIFY(monitor.m_heartRateBurstActive);
    QCOMPARE(monitor.diagnostics().value(QStringLiteral("hr_still_skips")).toInt(), 0);
    monitor.stop();
}

void TestHealthMonitor::testOffWristBacksOffAfterRepeatedNoContact()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    HealthStore store(dir.filePath(QStringLiteral("health.db")));
    FakeSensorController controller;
    controller.available << QStringLiteral("heart_rate")
                         << QStringLiteral("step_count");
    SensorLeaseManager leases(&controller);
    HealthMonitor monitor(&store, &controller, &leases, dir.path());
    useTestWakeAlarm(monitor, dir.path());
    monitor.start();

    auto setSteps = [&](int value) {
        controller.stepCount.valid = true;
        controller.stepCount.fresh = true;
        controller.stepCount.value = value;
        controller.stepCount.source = QStringLiteral("sensorfw");
        controller.stepCount.sourceTimestampMs =
            QDateTime::currentMSecsSinceEpoch();
        controller.stepCount.timestampOrigin =
            QStringLiteral("sensorfw_signal_observation");
        monitor.onStepCountReadingAvailable(controller.stepCount);
    };
    auto miss = [&](const QString &reason) {
        monitor.startHeartRateBurst();
        monitor.finishHeartRateAttempt(false, reason);
    };
    auto skips = [&]() {
        return monitor.diagnostics()
            .value(QStringLiteral("hr_off_wrist_skips")).toInt();
    };

    setSteps(100);
    miss(QStringLiteral("no_contact"));
    QCOMPARE(monitor.m_consecutiveNoContactMisses, 1);
    QVERIFY(!monitor.offWristHeartRateBackoffApplies(true));
    monitor.onSampleTimer();
    QVERIFY(monitor.m_heartRateBurstActive);
    QCOMPARE(skips(), 0);
    monitor.finishHeartRateAttempt(false, QStringLiteral("no_contact"));

    // Two misses in a row: the next 10-minute tick skips its burst.
    QCOMPARE(monitor.m_consecutiveNoContactMisses, 2);
    QVERIFY(monitor.offWristHeartRateBackoffApplies(true));
    QVERIFY(!monitor.offWristHeartRateBackoffApplies(false));
    monitor.onSampleTimer();
    QCOMPARE(skips(), 1);
    QVERIFY(!monitor.m_heartRateBurstActive);
    QCOMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 0);

    // The gap is 20 minutes after two misses.
    monitor.m_lastNoContactBootMs -= 17 * 60 * 1000;
    QVERIFY(monitor.offWristHeartRateBackoffApplies(true));
    monitor.m_lastNoContactBootMs -= 2 * 60 * 1000;
    QVERIFY(!monitor.offWristHeartRateBackoffApplies(true));

    // A third miss stretches it to 40 minutes, capped at 60.
    miss(QStringLiteral("no_contact"));
    QCOMPARE(monitor.m_consecutiveNoContactMisses, 3);
    monitor.m_lastNoContactBootMs -= 37 * 60 * 1000;
    QVERIFY(monitor.offWristHeartRateBackoffApplies(true));
    monitor.m_lastNoContactBootMs -= 2 * 60 * 1000;
    QVERIFY(!monitor.offWristHeartRateBackoffApplies(true));
    miss(QStringLiteral("no_contact"));
    monitor.m_consecutiveNoContactMisses = 12;
    monitor.m_lastNoContactBootMs -= 57 * 60 * 1000;
    QVERIFY(monitor.offWristHeartRateBackoffApplies(true));
    monitor.m_lastNoContactBootMs -= 2 * 60 * 1000;
    QVERIFY(!monitor.offWristHeartRateBackoffApplies(true));

    // Movement ends the back-off.
    miss(QStringLiteral("no_contact"));
    QVERIFY(monitor.offWristHeartRateBackoffApplies(true));
    setSteps(110);
    QVERIFY(monitor.offWristHeartRateBackoffApplies(true));
    setSteps(140);
    QVERIFY(!monitor.offWristHeartRateBackoffApplies(true));

    // So do a screen wake, a success and any other kind of miss.
    miss(QStringLiteral("no_contact"));
    QVERIFY(monitor.offWristHeartRateBackoffApplies(true));
    monitor.onDisplayStateChanged(QStringLiteral("off"));
    monitor.onDisplayStateChanged(QStringLiteral("on"));
    QCOMPARE(monitor.m_consecutiveNoContactMisses, 0);
    QVERIFY(!monitor.offWristHeartRateBackoffApplies(true));

    miss(QStringLiteral("no_contact"));
    miss(QStringLiteral("no_contact"));
    QVERIFY(monitor.offWristHeartRateBackoffApplies(true));
    miss(QStringLiteral("contact_unconfirmed"));
    QCOMPARE(monitor.m_consecutiveNoContactMisses, 0);

    miss(QStringLiteral("no_contact"));
    miss(QStringLiteral("no_contact"));
    monitor.startHeartRateBurst();
    monitor.finishHeartRateAttempt(true, QString());
    QCOMPARE(monitor.m_consecutiveNoContactMisses, 0);

    miss(QStringLiteral("no_contact"));
    miss(QStringLiteral("no_contact"));
    monitor.setWorkoutActive(true);
    QVERIFY(!monitor.offWristHeartRateBackoffApplies(true));
    monitor.stop();
}

void TestHealthMonitor::testUnreportedStepCounterCountsAsNoMotionForBackoff()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    HealthStore store(dir.filePath(QStringLiteral("health.db")));
    FakeSensorController controller;
    controller.available << QStringLiteral("heart_rate")
                         << QStringLiteral("step_count");
    SensorLeaseManager leases(&controller);
    HealthMonitor monitor(&store, &controller, &leases, dir.path());
    useTestWakeAlarm(monitor, dir.path());
    monitor.start();

    auto setSteps = [&](int value) {
        controller.stepCount.valid = true;
        controller.stepCount.fresh = true;
        controller.stepCount.value = value;
        controller.stepCount.fault.clear();
        controller.stepCount.source = QStringLiteral("sensorfw");
        controller.stepCount.sourceTimestampMs =
            QDateTime::currentMSecsSinceEpoch();
        controller.stepCount.timestampOrigin =
            QStringLiteral("sensorfw_signal_observation");
        monitor.onStepCountReadingAvailable(controller.stepCount);
    };
    auto stepFault = [&](const QString &fault) {
        controller.stepCount.valid = false;
        controller.stepCount.fault = fault;
        monitor.onStepCountReadingAvailable(controller.stepCount);
        QCOMPARE(monitor.m_stepLastFault, fault);
    };
    auto miss = [&](const QString &reason) {
        monitor.startHeartRateBurst();
        monitor.finishHeartRateAttempt(false, reason);
    };

    // A watch that has been motionless since boot: the hub reports nothing.
    setSteps(100);
    stepFault(QStringLiteral("step_counter_not_reported"));
    miss(QStringLiteral("no_contact"));
    QVERIFY(!monitor.offWristHeartRateBackoffApplies(true));
    miss(QStringLiteral("no_contact"));
    QVERIFY(monitor.offWristHeartRateBackoffApplies(true));
    monitor.onSampleTimer();
    QCOMPARE(monitor.diagnostics()
                 .value(QStringLiteral("hr_off_wrist_skips")).toInt(), 1);
    QVERIFY(!monitor.m_heartRateBurstActive);

    // Any other counter fault still falls back to the normal cadence.
    stepFault(QStringLiteral("read_failed"));
    QVERIFY(!monitor.offWristHeartRateBackoffApplies(true));
    stepFault(QStringLiteral("step_counter_not_reported"));
    QVERIFY(monitor.offWristHeartRateBackoffApplies(true));

    // The same evidence lets a still wearer's measured burst back off.
    monitor.startHeartRateBurst();
    monitor.finishHeartRateAttempt(true, QString());
    QVERIFY(monitor.stillHeartRateBackoffApplies(true));
    stepFault(QStringLiteral("read_failed"));
    QVERIFY(!monitor.stillHeartRateBackoffApplies(true));
    monitor.stop();
}

void TestHealthMonitor::testCachedContactDoesNotCutOffFreshCapture()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    HealthStore store(dir.filePath(QStringLiteral("health.db")));
    FakeSensorController controller;
    controller.available << QStringLiteral("heart_rate")
                         << QStringLiteral("step_count");
    SensorLeaseManager leases(&controller);
    HealthMonitor monitor(&store, &controller, &leases, dir.path());
    useTestWakeAlarm(monitor, dir.path());
    monitor.start();
    advanceAlarm(monitor);
    QTRY_COMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 1);
    const qint64 scheduledDeadline = monitor.m_nextMinuteHeartRateMs;
    monitor.m_heartRateAttemptStartedMs -= 6000;

    controller.heartRate.source = QStringLiteral("sensorfw");
    controller.heartRate.fault = QStringLiteral("no_contact");
    controller.heartRate.timestampOrigin =
        QStringLiteral("sensorfw_property_observation");
    controller.heartRate.observedAtMs = QDateTime::currentMSecsSinceEpoch();
    monitor.onHeartRatePoll();
    QVERIFY(monitor.m_heartRateBurstActive);
    QCOMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 1);
    QCOMPARE(monitor.m_heartRateLastFault, QStringLiteral("contact_unconfirmed"));

    SensorController::SensorReading reading = controller.heartRate;
    reading.timestampOrigin = QStringLiteral("sensorfw_signal_observation");
    reading.observedAtMs = monitor.m_heartRateAttemptStartedMs - 1;
    emit controller.heartRateReadingAvailable(reading);
    QVERIFY(monitor.m_heartRateBurstActive);
    QCOMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 1);

    reading.fault.clear();
    reading.valid = true;
    reading.fresh = true;
    reading.quality = 0;
    reading.value = 72;
    reading.observedAtMs = QDateTime::currentMSecsSinceEpoch();
    reading.sourceTimestampMs = reading.observedAtMs;
    reading.sequence = 1;
    emit controller.heartRateReadingAvailable(reading);
    QVERIFY(!monitor.m_heartRateBurstActive);
    QCOMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 0);
    QVERIFY(!monitor.m_heartRateRetryTimer->isActive());
    QCOMPARE(monitor.m_nextMinuteHeartRateMs, scheduledDeadline);
    QCOMPARE(leases.leaseCount(QStringLiteral("step_count")), 1);
    monitor.flushBuffer();
    QVERIFY(store.open());
    const qint64 end = QDateTime::currentMSecsSinceEpoch() + 1000;
    QCOMPARE(store.querySamples(QStringLiteral("hr"), 0, end).size(), 1);
    QCOMPARE(store.querySamples(QStringLiteral("hr_miss"), 0, end).size(), 0);
    monitor.stop();
}

void TestHealthMonitor::testFullWindowQualityMissEndsBurstWithoutRetry()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    HealthStore store(dir.filePath(QStringLiteral("health.db")));
    FakeSensorController controller;
    controller.available << QStringLiteral("heart_rate");
    SensorLeaseManager leases(&controller);
    HealthMonitor monitor(&store, &controller, &leases, dir.path());
    useTestWakeAlarm(monitor, dir.path());
    monitor.start();
    advanceAlarm(monitor);
    QTRY_COMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 1);
    QVERIFY(monitor.m_minuteHeartRateWakeHeld);

    // The sensor ran the whole capture window and never settled: a retry would
    // only add a 15 s idle hold plus another window of wake time.
    controller.heartRate.source = QStringLiteral("sensorfw");
    controller.heartRate.valid = false;
    controller.heartRate.quality = 1;
    controller.heartRate.fault = QStringLiteral("quality_not_accepted");
    monitor.m_heartRateAttemptStartedMs -= 30000;
    monitor.onHeartRatePoll();

    QVERIFY(!monitor.m_heartRateBurstActive);
    QVERIFY(!monitor.m_heartRateRetryTimer->isActive());
    QVERIFY(!monitor.m_heartRatePollTimer->isActive());
    QVERIFY(!monitor.m_minuteHeartRateWakeHeld);
    QCOMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 0);
    monitor.flushBuffer();
    QVERIFY(store.open());
    const QJsonArray misses = store.querySamples(
        QStringLiteral("hr_miss"), 0, QDateTime::currentMSecsSinceEpoch() + 1000);
    QCOMPARE(misses.size(), 1);
    const QJsonObject metadata =
        misses.first().toObject().value(QStringLiteral("metadata")).toObject();
    QCOMPARE(metadata.value(QStringLiteral("reason")).toString(),
             QStringLiteral("quality_not_accepted"));
    QCOMPARE(metadata.value(QStringLiteral("attempts")).toInt(), 1);
    QCOMPARE(store.querySamples(
                 QStringLiteral("hr"), 0,
                 QDateTime::currentMSecsSinceEpoch() + 1000).size(), 0);
    store.close();
}

void TestHealthMonitor::testUnconfirmedContactTimesOutWithoutRetry()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    HealthStore store(dir.filePath(QStringLiteral("health.db")));
    FakeSensorController controller;
    controller.available << QStringLiteral("heart_rate");
    SensorLeaseManager leases(&controller);
    HealthMonitor monitor(&store, &controller, &leases, dir.path());
    useTestWakeAlarm(monitor, dir.path());
    monitor.start();
    advanceAlarm(monitor);
    QTRY_COMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 1);
    const qint64 scheduledDeadline = monitor.m_nextMinuteHeartRateMs;
    controller.heartRate.source = QStringLiteral("sensorfw");
    controller.heartRate.fault = QStringLiteral("no_contact");
    controller.heartRate.timestampOrigin =
        QStringLiteral("sensorfw_property_observation");
    controller.heartRate.observedAtMs = QDateTime::currentMSecsSinceEpoch();
    monitor.m_heartRateAttemptStartedMs -= 30000;
    monitor.onHeartRatePoll();
    QVERIFY(!monitor.m_heartRateBurstActive);
    QCOMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 0);
    QVERIFY(!monitor.m_heartRateRetryTimer->isActive());
    QCOMPARE(monitor.m_nextMinuteHeartRateMs, scheduledDeadline);
    monitor.flushBuffer();
    QVERIFY(store.open());
    const QJsonArray misses = store.querySamples(
        QStringLiteral("hr_miss"), 0, QDateTime::currentMSecsSinceEpoch() + 1000);
    QCOMPARE(misses.size(), 1);
    const QJsonObject metadata =
        misses.first().toObject().value(QStringLiteral("metadata")).toObject();
    QCOMPARE(metadata.value(QStringLiteral("reason")).toString(),
             QStringLiteral("contact_unconfirmed"));
    QCOMPARE(metadata.value(QStringLiteral("attempts")).toInt(), 1);
    QVERIFY(metadata.value(QStringLiteral("quiet_miss")).toBool());
    QCOMPARE(metadata.value(QStringLiteral("observation")).toObject()
                 .value(QStringLiteral("timestamp_origin")).toString(),
             QStringLiteral("sensorfw_property_observation"));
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
    QCOMPARE(monitor.m_healthWakeIntervalMs, 60 * 1000);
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
    const QJsonObject metadata =
        sample.value(QStringLiteral("metadata")).toObject();
    QVERIFY(metadata.value(QStringLiteral("burst")).toBool());
    QCOMPARE(metadata.value(QStringLiteral("attempts")).toInt(), 1);
    QCOMPARE(metadata.value(QStringLiteral("retries")).toInt(), 0);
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
    reading.timestampOrigin = QStringLiteral("sensorfw_signal_observation");
    reading.observedAtMs = QDateTime::currentMSecsSinceEpoch();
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

void TestHealthMonitor::testAdaptiveActivityUsesActiveCadenceAndOffWristFallback()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    HealthStore store(dir.filePath(QStringLiteral("health.db")));
    FakeSensorController controller;
    controller.available << QStringLiteral("heart_rate")
                         << QStringLiteral("step_count")
                         << QStringLiteral("accelerometer");
    SensorLeaseManager leases(&controller);
    HealthMonitor monitor(&store, &controller, &leases, dir.path());
    useTestWakeAlarm(monitor, dir.path());
    controller.motionGateCapabilitiesValue.available = true;
    controller.motionGateCapabilitiesValue.source =
        SensorController::MotionGateSource::HubEvent;
    controller.motionGateCapabilitiesValue.hardwareResident = true;
    controller.motionGateCapabilitiesValue.retainedWhileApSuspended = true;
    controller.motionGateCapabilitiesValue.lowPowerQualified = true;
    controller.motionGateCapabilitiesValue.maximumReadingAgeMs = 5000;

    HealthSettings settings;
    settings.enabled = true;
    settings.heartRate.enabled = true;
    settings.heartRate.samplingMode =
        QStringLiteral("ten_minute_burst");
    settings.steps.enabled = true;
    settings.activity.enabled = true;
    settings.activity.diagnostics = true;
    settings.activity.accelerometerIntervalMs = 40;
    settings.activity.burstDurationMs = 10000;
    settings.activity.activeHeartRateCadenceSeconds = 60;
    QVERIFY(monitor.setSettings(settings));
    monitor.setBatteryState(80, false);
    monitor.start();
    monitor.onDisplayStateChanged(QStringLiteral("off"));

    QCOMPARE(leases.leaseCount(QStringLiteral("accelerometer")), 0);
    QVERIFY(!monitor.m_activityBurstTimer->isActive());
    monitor.recordActivitySteps(
        QDateTime::currentMSecsSinceEpoch(),
        settings.activity.probeMinimumSteps);
    controller.motionGateReadingValue.valid = true;
    controller.motionGateReadingValue.fresh = true;
    controller.motionGateReadingValue.active = true;
    controller.motionGateReadingValue.confidence = 0.95;
    controller.motionGateReadingValue.observedAtMs =
        QDateTime::currentMSecsSinceEpoch();
    controller.motionGateReadingValue.sequence = 1;
    controller.motionGateReadingValue.backendGeneration = 1;
    controller.motionGateReadingValue.source =
        SensorController::MotionGateSource::HubEvent;
    advanceAlarm(monitor);
    QTRY_VERIFY(monitor.m_pendingAdaptiveActivation);
    QVERIFY(!monitor.m_adaptiveHeartRateActive);
    QVERIFY(!monitor.m_activityBurstActive);
    QCOMPARE(leases.leaseCount(QStringLiteral("accelerometer")), 0);
    QCOMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 1);
    const QJsonObject active =
        monitor.diagnostics().value(
            QStringLiteral("activity_diagnostics")).toObject();
    QCOMPARE(active.value(QStringLiteral("state")).toString(),
             QStringLiteral("active"));
    QVERIFY(active.value(QStringLiteral("confidence")).toDouble() > 0.0);
    QCOMPARE(monitor.diagnostics().value(
                 QStringLiteral("adaptive_hr_cadence_seconds")).toInt(),
             60);

    SensorController::SensorReading hr;
    hr.valid = true;
    hr.fresh = true;
    hr.value = 72;
    hr.quality = 0;
    hr.observedAtMs = QDateTime::currentMSecsSinceEpoch();
    hr.sourceTimestampMs = hr.observedAtMs;
    hr.source = QStringLiteral("sensorfw");
    hr.timestampOrigin =
        QStringLiteral("sensorfw_signal_observation");
    hr.sequence = 2;
    hr.backendGeneration = 1;
    hr.sessionMarker = 2;
    monitor.onMinuteHeartRateReading(hr);
    QVERIFY(monitor.m_adaptiveHeartRateActive);
    QVERIFY(!monitor.m_pendingAdaptiveActivation);
    QCOMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 0);

    advanceAlarm(monitor);
    QTRY_COMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 1);
    monitor.finishHeartRateAttempt(
        false, QStringLiteral("no_contact"));
    QVERIFY(!monitor.m_adaptiveHeartRateActive);
    QVERIFY(!monitor.m_heartRateRetryTimer->isActive());
    QCOMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 0);
    QCOMPARE(monitor.diagnostics().value(
                 QStringLiteral("hr_misses")).toInt(), 1);
    QVERIFY(!monitor.m_minuteHeartRateWakeHeld);
    monitor.stop();
    QVERIFY(store.open());
    QCOMPARE(store.querySamples(
                 QStringLiteral("accelerometer"), 0,
                 QDateTime::currentMSecsSinceEpoch() + 1000).size(),
             0);
    store.close();
}

void TestHealthMonitor::testActivityClassifierRequiresSustainedMotion()
{
    ActivityClassifier classifier;
    classifier.addSample(1000, 0.0, 0.0, 1000.0);
    for (int index = 1; index <= 12; ++index)
        classifier.addSample(
            1000 + index * 500000, 0.0, 0.0,
            index % 2 ? 800.0 : 1200.0);
    const ActivityClassifier::Result noisy = classifier.finish();
    QCOMPARE(noisy.state, ActivityClassifier::State::Active);
    QVERIFY(noisy.confidence >= 0.25);

    classifier.reset();
    classifier.addSample(2000000, 0.0, 0.0, 1000.0);
    for (int index = 1; index <= 10; ++index)
        classifier.addSample(
            2000000 + index * 500000, 0.0, 0.0,
            1000.0 + (index % 2 ? 2.0 : -2.0));
    const ActivityClassifier::Result quiet = classifier.finish();
    QCOMPARE(quiet.state, ActivityClassifier::State::Still);
    QVERIFY(quiet.confidence >= 0.75);

    classifier.reset();
    classifier.addSample(8000000, 0.0, 0.0, 1000.0);
    classifier.addSample(8500000, 0.0, 0.0, 1220.0);
    classifier.addSample(9000000, 0.0, 0.0, 1010.0);
    const ActivityClassifier::Result sparse = classifier.finish();
    QCOMPARE(sparse.state, ActivityClassifier::State::Unknown);
}

void TestHealthMonitor::testAdaptiveActivitySettingsValidateBounds()
{
    HealthSettings expected;
    expected.activity.enabled = true;
    expected.activity.diagnostics = true;
    QJsonObject json = expected.toJson();
    HealthSettings parsed;
    QString fault;
    QVERIFY(HealthSettings::parseJson(
        QJsonDocument(json).toJson(), parsed, fault));
    QCOMPARE(parsed.activity.accelerometerIntervalMs, 40);
    QCOMPARE(parsed.activity.burstDurationMs, 10000);
    QCOMPARE(parsed.activity.freshStepEvidenceSeconds, 90);
    QCOMPARE(parsed.activity.probeMinimumSteps, 150);
    QCOMPARE(parsed.activity.renewalStepsPerMinute, 40);
    QCOMPARE(parsed.activity.renewalMinutesRequired, 2);
    QCOMPARE(parsed.activity.lowStepsPerMinute, 20);
    QVERIFY(parsed.activity.enabled);
    QVERIFY(parsed.activity.diagnostics);

    QJsonObject invalid = json;
    QJsonObject activity = invalid.value(
        QStringLiteral("activity")).toObject();
    activity[QStringLiteral("accelerometer_interval_ms")] = 20;
    invalid[QStringLiteral("activity")] = activity;
    QVERIFY(!HealthSettings::parseJson(
        QJsonDocument(invalid).toJson(), parsed, fault));
    QVERIFY(fault.contains(
        QStringLiteral("accelerometer_interval_ms")));

    invalid = json;
    activity = invalid.value(QStringLiteral("activity")).toObject();
    activity[QStringLiteral("fresh_step_evidence_seconds")] = 30;
    invalid[QStringLiteral("activity")] = activity;
    QVERIFY(!HealthSettings::parseJson(
        QJsonDocument(invalid).toJson(), parsed, fault));
    QVERIFY(fault.contains(
        QStringLiteral("step escalation bounds")));
}

void TestHealthMonitor::testAdaptiveIdleAndStrongStepEvidencePolicy()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    HealthStore store(dir.filePath(QStringLiteral("health.db")));
    FakeSensorController controller;
    controller.available << QStringLiteral("heart_rate")
                         << QStringLiteral("step_count")
                         << QStringLiteral("accelerometer");
    SensorLeaseManager leases(&controller);
    HealthMonitor monitor(&store, &controller, &leases, dir.path());
    useTestWakeAlarm(monitor, dir.path());
    HealthSettings settings;
    settings.heartRate.samplingMode =
        QStringLiteral("ten_minute_burst");
    settings.activity.enabled = true;
    settings.activity.diagnostics = true;
    // This test asserts the adaptive step/HR escalation lease invariants;
    // the movement burst is a separate, independently-tested feature and
    // would transiently hold an accelerometer lease on the same periodic
    // wake, so disable it here to keep those invariants exact.
    settings.activity.sleepMovementEnabled = false;
    QVERIFY(monitor.setSettings(settings));
    monitor.setBatteryState(80, false);
    monitor.start();

    advanceAlarm(monitor);
    QTRY_COMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 1);
    QCOMPARE(leases.leaseCount(QStringLiteral("accelerometer")), 0);
    QVERIFY(!monitor.m_pendingAdaptiveActivation);

    SensorController::SensorReading idleHr;
    idleHr.valid = true;
    idleHr.fresh = true;
    idleHr.value = 70;
    idleHr.quality = 0;
    idleHr.observedAtMs = QDateTime::currentMSecsSinceEpoch();
    idleHr.sourceTimestampMs = idleHr.observedAtMs;
    idleHr.source = QStringLiteral("sensorfw");
    idleHr.timestampOrigin =
        QStringLiteral("sensorfw_signal_observation");
    idleHr.sequence = 1;
    idleHr.backendGeneration = 1;
    idleHr.sessionMarker = 1;
    monitor.onMinuteHeartRateReading(idleHr);
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    for (int index = 0; index < 8; ++index) {
        monitor.recordActivitySteps(
            nowMs - (index + 1) * 60000LL,
            settings.activity.activeStepsPerMinute);
    }
    monitor.setBatteryState(80, false);
    advanceAlarm(monitor);
    QTRY_COMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 1);
    QVERIFY(monitor.m_pendingAdaptiveActivation);
    QVERIFY(!monitor.m_adaptiveHeartRateActive);
    QCOMPARE(leases.leaseCount(QStringLiteral("accelerometer")), 0);

    SensorController::SensorReading hr;
    hr.valid = true;
    hr.fresh = true;
    hr.value = 72;
    hr.quality = 0;
    hr.observedAtMs = QDateTime::currentMSecsSinceEpoch();
    hr.sourceTimestampMs = hr.observedAtMs;
    hr.source = QStringLiteral("sensorfw");
    hr.timestampOrigin =
        QStringLiteral("sensorfw_signal_observation");
    hr.sequence = 2;
    hr.backendGeneration = 1;
    hr.sessionMarker = 2;
    monitor.onMinuteHeartRateReading(hr);
    QVERIFY(monitor.m_adaptiveHeartRateActive);

    monitor.m_activityStepBins.clear();
    monitor.m_lastEvaluatedStepBinMs =
        ((nowMs / 60000LL) * 60000LL) - 60000LL;
    monitor.m_adaptiveActiveUntilMs =
        nowMs + settings.activity.activeHoldSeconds * 1000LL;
    for (int minute = 1; minute <= 3; ++minute)
        monitor.continueAdaptiveActivity(nowMs + minute * 60000LL);
    QVERIFY(!monitor.m_adaptiveHeartRateActive);
    QCOMPARE(monitor.diagnostics().value(
                 QStringLiteral("adaptive_hr_cadence_seconds")).toInt(),
             600);
    monitor.stop();
}

void TestHealthMonitor::testAdaptiveFreshnessCoarseRenewalAndResetPolicy()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    HealthStore store(dir.filePath(QStringLiteral("health.db")));
    FakeSensorController controller;
    controller.available << QStringLiteral("heart_rate")
                         << QStringLiteral("step_count")
                         << QStringLiteral("accelerometer");
    SensorLeaseManager leases(&controller);
    HealthMonitor monitor(&store, &controller, &leases, dir.path());
    useTestWakeAlarm(monitor, dir.path());

    HealthSettings settings;
    settings.heartRate.samplingMode =
        QStringLiteral("ten_minute_burst");
    settings.activity.enabled = true;
    QVERIFY(monitor.setSettings(settings));
    monitor.setBatteryState(80, false);
    monitor.m_healthWakeIntervalMs = 600000;

    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    for (int index = 0; index < 8; ++index) {
        monitor.recordActivitySteps(
            nowMs - (index + 2) * 60000LL,
            settings.activity.activeStepsPerMinute);
    }
    QVERIFY(!monitor.stepActivityEvidenceFresh(nowMs));
    QVERIFY(!monitor.stepActivityIsStrong(nowMs));
    QVERIFY(!monitor.stepActivityNeedsProbe(nowMs));

    monitor.m_activityStepBins.clear();
    monitor.m_lastActivityStepEvidenceMs = 0;
    monitor.recordActivitySteps(
        nowMs, settings.activity.probeMinimumSteps);
    QVERIFY(!monitor.stepActivityIsStrong(nowMs));
    QVERIFY(monitor.stepActivityNeedsProbe(nowMs));

    monitor.m_activityStepBins.clear();
    monitor.m_lastActivityStepEvidenceMs = 0;
    const qint64 currentBin = (nowMs / 60000LL) * 60000LL;
    monitor.recordActivitySteps(
        currentBin - 10 * 60000LL,
        settings.activity.fallbackConsecutiveWindowSteps);
    monitor.recordActivitySteps(
        nowMs, settings.activity.fallbackConsecutiveWindowSteps);
    QVERIFY(monitor.stepActivityIsStrong(nowMs));

    monitor.m_activityStepBins.clear();
    monitor.m_lastActivityStepEvidenceMs = 0;
    const qint64 completedBin = currentBin - 60000LL;
    for (int index = 0;
         index < settings.activity.renewalWindowMinutes;
         ++index) {
        monitor.recordActivitySteps(
            completedBin - index * 60000LL,
            settings.activity.renewalStepsPerMinute);
    }
    monitor.recordActivitySteps(nowMs, 1);
    int renewalBins = 0;
    QVERIFY(monitor.stepActivityRenewable(nowMs, &renewalBins));
    QVERIFY(renewalBins >= settings.activity.renewalMinutesRequired);
    QCOMPARE(renewalBins, settings.activity.renewalWindowMinutes);

    monitor.m_adaptiveHeartRateActive = true;
    monitor.m_lastEvaluatedStepBinMs = completedBin - 60000LL;
    monitor.m_adaptiveActiveUntilMs = nowMs - 1;
    QVERIFY(monitor.continueAdaptiveActivity(nowMs));
    QVERIFY(monitor.m_adaptiveActiveUntilMs > nowMs);

    monitor.m_activityStepBins.clear();
    monitor.m_lastActivityStepEvidenceMs = 0;
    monitor.m_lastEvaluatedStepBinMs = currentBin - 60000LL;
    for (int minute = 1;
         minute <= settings.activity.lowBinsToExit;
         ++minute) {
        const qint64 tickMs = currentBin + minute * 60000LL;
        const qint64 binMs = tickMs - 60000LL;
        monitor.recordActivitySteps(
            binMs, settings.activity.lowStepsPerMinute - 1);
        QVERIFY(monitor.continueAdaptiveActivity(tickMs) ==
            (minute < settings.activity.lowBinsToExit));
    }
    QVERIFY(!monitor.m_adaptiveHeartRateActive);
    QCOMPARE(monitor.diagnostics().value(
                 QStringLiteral("adaptive_hr_cadence_seconds")).toInt(),
             600);

    monitor.m_activityStepBins.clear();
    monitor.m_lastActivityStepEvidenceMs = nowMs;
    monitor.m_lastStepCount = 2000;
    monitor.m_lastHardwareStepCount = 200;
    monitor.m_adaptiveHeartRateActive = true;
    SensorController::SensorReading resetReading;
    resetReading.valid = true;
    resetReading.fresh = true;
    resetReading.value = 5;
    resetReading.sourceTimestampMs = nowMs;
    resetReading.source = QStringLiteral("sensorfw");
    monitor.acceptStepReading(resetReading, true);
    QVERIFY(!monitor.m_adaptiveHeartRateActive);
    QVERIFY(monitor.m_adaptiveCooldownUntilMs > nowMs);
    QCOMPARE(monitor.diagnostics().value(
                 QStringLiteral("adaptive_hr_cadence_seconds")).toInt(),
             600);
}

void TestHealthMonitor::testAdaptiveBatteryGateBlocksEscalation()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    HealthStore store(dir.filePath(QStringLiteral("health.db")));
    FakeSensorController controller;
    controller.available << QStringLiteral("heart_rate")
                         << QStringLiteral("step_count")
                         << QStringLiteral("accelerometer");
    SensorLeaseManager leases(&controller);
    HealthMonitor monitor(&store, &controller, &leases, dir.path());
    useTestWakeAlarm(monitor, dir.path());
    HealthSettings settings;
    settings.heartRate.samplingMode =
        QStringLiteral("ten_minute_burst");
    settings.activity.enabled = true;
    QVERIFY(monitor.setSettings(settings));
    monitor.setBatteryState(100, true);
    monitor.start();
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    for (int index = 0; index < 8; ++index)
        monitor.recordActivitySteps(
            nowMs - index * 60000LL,
            settings.activity.activeStepsPerMinute);
    advanceAlarm(monitor);
    QTRY_COMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 1);
    QVERIFY(!monitor.m_pendingAdaptiveActivation);
    QVERIFY(!monitor.m_adaptiveHeartRateActive);
    QCOMPARE(leases.leaseCount(QStringLiteral("accelerometer")), 0);
    monitor.stop();
}

void TestHealthMonitor::testAdaptiveProbeBudgetBlocksFifthProbe()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    HealthStore store(dir.filePath(QStringLiteral("health.db")));
    FakeSensorController controller;
    controller.available << QStringLiteral("heart_rate")
                         << QStringLiteral("step_count")
                         << QStringLiteral("accelerometer");
    SensorLeaseManager leases(&controller);
    HealthMonitor monitor(&store, &controller, &leases, dir.path());
    useTestWakeAlarm(monitor, dir.path());
    HealthSettings settings;
    settings.heartRate.samplingMode =
        QStringLiteral("ten_minute_burst");
    settings.activity.enabled = true;
    QVERIFY(monitor.setSettings(settings));
    monitor.setBatteryState(80, false);
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    for (int index = 0; index < 4; ++index)
        monitor.m_activityProbeTimesMs.append(
            nowMs - index * 600000LL);
    monitor.start();
    monitor.recordActivitySteps(
        nowMs, settings.activity.probeMinimumSteps);
    advanceAlarm(monitor);
    QTRY_COMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 1);
    QCOMPARE(leases.leaseCount(QStringLiteral("accelerometer")), 0);
    QVERIFY(!monitor.m_activityBurstActive);
    monitor.stop();
}

void TestHealthMonitor::testAdaptiveActivityUnavailableKeepsTenMinuteFallback()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    HealthStore store(dir.filePath(QStringLiteral("health.db")));
    FakeSensorController controller;
    controller.available << QStringLiteral("heart_rate")
                         << QStringLiteral("step_count");
    SensorLeaseManager leases(&controller);
    HealthMonitor monitor(&store, &controller, &leases, dir.path());
    useTestWakeAlarm(monitor, dir.path());
    HealthSettings settings;
    settings.heartRate.samplingMode =
        QStringLiteral("ten_minute_burst");
    settings.activity.enabled = true;
    QVERIFY(monitor.setSettings(settings));
    monitor.setBatteryState(80, false);
    monitor.start();

    monitor.recordActivitySteps(
        QDateTime::currentMSecsSinceEpoch(),
        settings.activity.probeMinimumSteps);
    advanceAlarm(monitor);
    QTRY_COMPARE(
        leases.leaseCount(QStringLiteral("heart_rate")), 1);
    QVERIFY(!monitor.m_activityBurstActive);
    QVERIFY(!monitor.m_adaptiveHeartRateActive);
    QCOMPARE(monitor.m_activityFault,
             QStringLiteral("motion_gate_unavailable"));
    QCOMPARE(monitor.diagnostics().value(
                 QStringLiteral("adaptive_hr_cadence_seconds")).toInt(),
             600);
    monitor.stop();
}

void TestHealthMonitor::testAdaptiveActivityApRawCapabilityIsNeverLeased()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    HealthStore store(dir.filePath(QStringLiteral("health.db")));
    FakeSensorController controller;
    controller.available << QStringLiteral("heart_rate")
                         << QStringLiteral("step_count")
                         << QStringLiteral("accelerometer");
    controller.motionGateCapabilitiesValue.available = true;
    controller.motionGateCapabilitiesValue.source =
        SensorController::MotionGateSource::ApRaw;
    SensorLeaseManager leases(&controller);
    HealthMonitor monitor(&store, &controller, &leases, dir.path());
    useTestWakeAlarm(monitor, dir.path());
    HealthSettings settings;
    settings.heartRate.samplingMode =
        QStringLiteral("ten_minute_burst");
    settings.activity.enabled = true;
    QVERIFY(monitor.setSettings(settings));
    monitor.setBatteryState(80, false);
    monitor.start();
    monitor.recordActivitySteps(
        QDateTime::currentMSecsSinceEpoch(),
        settings.activity.probeMinimumSteps);
    advanceAlarm(monitor);
    QTRY_COMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 1);
    QCOMPARE(leases.leaseCount(QStringLiteral("accelerometer")), 0);
    QVERIFY(!monitor.m_pendingAdaptiveActivation);
    QCOMPARE(monitor.m_activityFault,
             QStringLiteral("motion_gate_ap_raw_unqualified"));
    const QJsonObject motionGate =
        monitor.diagnostics().value(
            QStringLiteral("activity_motion_gate")).toObject();
    QCOMPARE(motionGate.value(QStringLiteral("capabilities")).toObject()
                 .value(QStringLiteral("source")).toString(),
             QStringLiteral("ap_raw"));
    QVERIFY(!motionGate.value(QStringLiteral("capabilities")).toObject()
                 .value(QStringLiteral("qualified_for_suspend_gate")).toBool());
    monitor.stop();
}

void TestHealthMonitor::testAdaptiveActivityRequiresFreshQualifiedGate()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    HealthStore store(dir.filePath(QStringLiteral("health.db")));
    FakeSensorController controller;
    controller.available << QStringLiteral("heart_rate")
                         << QStringLiteral("step_count");
    controller.motionGateCapabilitiesValue.available = true;
    controller.motionGateCapabilitiesValue.source =
        SensorController::MotionGateSource::HubBatch;
    controller.motionGateCapabilitiesValue.hardwareResident = true;
    controller.motionGateCapabilitiesValue.retainedWhileApSuspended = true;
    controller.motionGateCapabilitiesValue.lowPowerQualified = true;
    controller.motionGateCapabilitiesValue.maximumReadingAgeMs = 1000;
    controller.motionGateReadingValue.valid = true;
    controller.motionGateReadingValue.fresh = true;
    controller.motionGateReadingValue.active = true;
    controller.motionGateReadingValue.confidence = 1.0;
    controller.motionGateReadingValue.source =
        SensorController::MotionGateSource::HubBatch;
    controller.motionGateReadingValue.observedAtMs =
        QDateTime::currentMSecsSinceEpoch() - 2000;
    SensorLeaseManager leases(&controller);
    HealthMonitor monitor(&store, &controller, &leases, dir.path());
    useTestWakeAlarm(monitor, dir.path());
    HealthSettings settings;
    settings.heartRate.samplingMode =
        QStringLiteral("ten_minute_burst");
    settings.activity.enabled = true;
    QVERIFY(monitor.setSettings(settings));
    monitor.setBatteryState(80, false);
    monitor.start();
    monitor.recordActivitySteps(
        QDateTime::currentMSecsSinceEpoch(),
        settings.activity.probeMinimumSteps);
    advanceAlarm(monitor);
    QTRY_COMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 1);
    QCOMPARE(leases.leaseCount(QStringLiteral("accelerometer")), 0);
    QVERIFY(!monitor.m_pendingAdaptiveActivation);
    QCOMPARE(monitor.m_activityFault,
             QStringLiteral("motion_gate_reading_stale"));
    monitor.stop();
}

void TestHealthMonitor::testAdaptiveActivityRestartDoesNotReviveGate()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString dbPath = dir.filePath(QStringLiteral("health.db"));
    HealthStore store(dbPath);
    FakeSensorController controller;
    controller.available << QStringLiteral("heart_rate")
                         << QStringLiteral("step_count")
                         << QStringLiteral("accelerometer");
    SensorLeaseManager leases(&controller);
    HealthMonitor monitor(&store, &controller, &leases, dir.path());
    useTestWakeAlarm(monitor, dir.path());
    HealthSettings settings;
    settings.heartRate.samplingMode =
        QStringLiteral("ten_minute_burst");
    settings.activity.enabled = true;
    settings.activity.diagnostics = true;
    QVERIFY(monitor.setSettings(settings));
    monitor.setBatteryState(80, false);
    monitor.start();
    controller.motionGateCapabilitiesValue.available = true;
    controller.motionGateCapabilitiesValue.source =
        SensorController::MotionGateSource::HardwareResident;
    controller.motionGateCapabilitiesValue.hardwareResident = true;
    controller.motionGateCapabilitiesValue.retainedWhileApSuspended = true;
    controller.motionGateCapabilitiesValue.lowPowerQualified = true;
    controller.motionGateCapabilitiesValue.maximumReadingAgeMs = 5000;
    controller.motionGateReadingValue.valid = true;
    controller.motionGateReadingValue.fresh = true;
    controller.motionGateReadingValue.active = true;
    controller.motionGateReadingValue.confidence = 1.0;
    controller.motionGateReadingValue.source =
        SensorController::MotionGateSource::HardwareResident;
    controller.motionGateReadingValue.observedAtMs =
        QDateTime::currentMSecsSinceEpoch();
    monitor.recordActivitySteps(
        QDateTime::currentMSecsSinceEpoch(),
        settings.activity.probeMinimumSteps);
    advanceAlarm(monitor);
    QTRY_VERIFY(monitor.m_pendingAdaptiveActivation);
    QVERIFY(!monitor.m_activityBurstActive);
    QVERIFY(!monitor.m_adaptiveHeartRateActive);
    QCOMPARE(leases.leaseCount(QStringLiteral("accelerometer")), 0);
    QCOMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 1);
    monitor.stop();

    HealthStore reopened(dbPath);
    FakeSensorController restartedController;
    restartedController.available
        << QStringLiteral("heart_rate")
        << QStringLiteral("step_count")
        << QStringLiteral("accelerometer");
    SensorLeaseManager restartedLeases(&restartedController);
    HealthMonitor restarted(
        &reopened, &restartedController, &restartedLeases, dir.path());
    useTestWakeAlarm(restarted, dir.path());
    restarted.start();
    QVERIFY(!restarted.m_activityBurstActive);
    QVERIFY(!restarted.m_adaptiveHeartRateActive);
    QCOMPARE(restarted.diagnostics().value(
                 QStringLiteral("adaptive_hr_cadence_seconds")).toInt(),
             600);
    restarted.stop();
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
    QVERIFY(!monitor.m_heartRateBurstActive);
    QVERIFY(!monitor.m_heartRateRetryTimer->isActive());

    monitor.flushBuffer();
    QVERIFY(store.open());
    const QJsonArray misses =
        store.querySamples(QStringLiteral("hr_miss"), 0,
                           QDateTime::currentMSecsSinceEpoch() + 1000);
    store.close();
    QCOMPARE(misses.size(), 1);
    const QJsonObject miss = misses.at(0).toObject();
    QCOMPARE(miss.value(QStringLiteral("quality")).toInt(), 2);
    const QJsonObject metadata =
        miss.value(QStringLiteral("metadata")).toObject();
    QCOMPARE(metadata.value(QStringLiteral("attempts")).toInt(), 1);
    QCOMPARE(metadata.value(QStringLiteral("retries")).toInt(), 0);
    QVERIFY(metadata.value(QStringLiteral("quiet_miss")).toBool());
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

void TestHealthMonitor::testScreenOffStepTimerCommitsWithoutAnotherWake()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString dbPath = dir.filePath(QStringLiteral("health.db"));
    HealthStore store(dbPath);
    FakeSensorController controller;
    controller.available << QStringLiteral("step_count");
    SensorLeaseManager leases(&controller);
    HealthMonitor monitor(&store, &controller, &leases, dir.path());
    monitor.start();
    monitor.onDisplayStateChanged(QStringLiteral("off"));

    controller.stepCount.valid = true;
    controller.stepCount.fresh = true;
    controller.stepCount.value = 1456;
    controller.stepCount.source = QStringLiteral("sensorfw");
    monitor.onStepTimer();
    monitor.flushBuffer();
    const QString leaseId = monitor.m_stepLeaseId;
    QVERIFY(!leaseId.isEmpty());

    controller.stepCount.value = 1490;
    monitor.m_stepTimer->setSingleShot(true);
    monitor.m_stepTimer->start(0);
    QTRY_COMPARE(monitor.m_lastStepCount, qint64(1490));
    QCOMPARE(monitor.m_stepLeaseId, leaseId);
    QVERIFY(!monitor.m_stepStateDirty);
    QVERIFY(!monitor.m_flushTimer->isActive());

    HealthStore reader(dbPath);
    QVERIFY(reader.open());
    QCOMPARE(reader.stepCounterState(QStringLiteral("stepcountersensor")).counter,
             qint64(1490));
    const auto samples = reader.querySamples(QStringLiteral("steps"), 0,
                                              QDateTime::currentMSecsSinceEpoch() + 1000);
    QCOMPARE(samples.size(), 1);
    QCOMPARE(samples.first().toObject().value(QStringLiteral("value")).toInt(), 34);
    monitor.stop();
}

void TestHealthMonitor::testStepSignalCommitsImmediatelyWithoutAnotherWake()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString dbPath = dir.filePath(QStringLiteral("health.db"));
    HealthStore store(dbPath);
    FakeSensorController controller;
    controller.available << QStringLiteral("step_count");
    SensorLeaseManager leases(&controller);
    HealthMonitor monitor(&store, &controller, &leases, dir.path());
    monitor.start();
    monitor.onDisplayStateChanged(QStringLiteral("off"));

    controller.stepCount.valid = true;
    controller.stepCount.fresh = true;
    controller.stepCount.value = 1456;
    controller.stepCount.source = QStringLiteral("sensorfw");
    monitor.onStepTimer();
    monitor.flushBuffer();

    SensorController::SensorReading reading;
    reading.valid = true;
    reading.fresh = true;
    reading.value = 1490;
    reading.quality = 0;
    reading.source = QStringLiteral("sensorfw");
    reading.sourceTimestampMs = QDateTime::currentMSecsSinceEpoch();
    reading.timestampOrigin =
        QStringLiteral("sensorfw_signal_observation");
    controller.notifyStepCount(reading);

    QVERIFY(!monitor.m_stepStateDirty);
    QVERIFY(!monitor.m_flushTimer->isActive());
    QVERIFY(store.isOpen());
    QVERIFY(QFile::exists(dbPath + QStringLiteral("-wal")));
    HealthStore reader(dbPath);
    QVERIFY(reader.open());
    QCOMPARE(reader.stepCounterState(QStringLiteral("stepcountersensor")).counter,
             qint64(1490));
    const auto samples = reader.querySamples(
        QStringLiteral("steps"), 0, QDateTime::currentMSecsSinceEpoch() + 1000);
    QCOMPARE(samples.size(), 1);
    QCOMPARE(samples.first().toObject().value(QStringLiteral("value")).toInt(), 34);
    reader.close();

    reading.value = 1491;
    reading.sourceTimestampMs++;
    controller.notifyStepCount(reading);
    QVERIFY(store.isOpen());
    QVERIFY(!monitor.m_stepStateDirty);
    QVERIFY(!monitor.m_flushTimer->isActive());
    QVERIFY(reader.open());
    QCOMPARE(reader.stepCounterState(QStringLiteral("stepcountersensor")).counter,
             qint64(1491));
    QCOMPARE(reader.querySamples(QStringLiteral("steps"), 0,
                                reading.sourceTimestampMs + 1000).size(), 2);
    monitor.stop();
}

void TestHealthMonitor::testStepSignalSurvivesProcessExitWithOpenStore()
{
    const QString workerPath =
        qEnvironmentVariable("BOLIDE_TEST_STEP_CRASH_DB");
    if (!workerPath.isEmpty()) {
        HealthStore store(workerPath);
        FakeSensorController controller;
        controller.available << QStringLiteral("step_count");
        SensorLeaseManager leases(&controller);
        HealthMonitor monitor(&store, &controller, &leases,
                              QFileInfo(workerPath).absolutePath());
        monitor.start();

        SensorController::SensorReading reading;
        reading.valid = true;
        reading.fresh = true;
        reading.value = 100;
        reading.source = QStringLiteral("sensorfw");
        reading.sourceTimestampMs = 1000;
        controller.notifyStepCount(reading);
        reading.value = 107;
        reading.sourceTimestampMs = 2000;
        controller.notifyStepCount(reading);
        QVERIFY(store.isOpen());
        QVERIFY(!monitor.m_stepStateDirty);
        std::_Exit(0);
    }

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString dbPath = dir.filePath(QStringLiteral("health.db"));
    QProcess worker;
    QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
    environment.insert(QStringLiteral("BOLIDE_TEST_STEP_CRASH_DB"), dbPath);
    worker.setProcessEnvironment(environment);
    worker.start(QCoreApplication::applicationFilePath(),
                 {QStringLiteral("testStepSignalSurvivesProcessExitWithOpenStore")});
    QVERIFY(worker.waitForFinished(10000));
    QCOMPARE(worker.exitStatus(), QProcess::NormalExit);
    QVERIFY2(worker.exitCode() == 0,
             worker.readAllStandardOutput().constData());
    QVERIFY(QFile::exists(dbPath + QStringLiteral("-wal")));

    HealthStore reader(dbPath);
    QVERIFY(reader.open());
    QCOMPARE(reader.stepCounterState(QStringLiteral("stepcountersensor")).counter,
             qint64(107));
    const QJsonArray samples = reader.querySamples(QStringLiteral("steps"), 0, 3000);
    QCOMPARE(samples.size(), 1);
    QCOMPARE(samples.first().toObject().value(QStringLiteral("value")).toInt(), 7);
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

void TestHealthMonitor::testStepCounterResetCarriesForwardAcrossRestart()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString dbPath = dir.filePath(QStringLiteral("health.db"));
    HealthSettings settings;
    settings.enabled = true;
    settings.heartRate.enabled = false;
    settings.steps.enabled = true;

    {
        HealthStore store(dbPath);
        QVERIFY(store.open());
        HealthStore::StepCounterState legacy;
        legacy.valid = true;
        legacy.source = QStringLiteral("stepcountersensor");
        legacy.counter = 1898;
        legacy.hardwareCounter = -1;
        legacy.sourceTs = QDateTime::currentMSecsSinceEpoch() - 1000;
        legacy.localDay = QDate::currentDate().toString(Qt::ISODate);
        legacy.updatedAt = legacy.sourceTs;
        QVERIFY(store.setStepCounterState(legacy));
        store.close();

        FakeSensorController controller;
        controller.available << QStringLiteral("step_count");
        SensorLeaseManager leases(&controller);
        HealthMonitor monitor(&store, &controller, &leases, dir.path());
        QVERIFY(monitor.setSettings(settings));
        monitor.start();
        QCOMPARE(monitor.m_lastStepCount, qint64(1898));
        QCOMPARE(monitor.m_lastHardwareStepCount, qint64(-1));

        controller.stepCount.valid = true;
        controller.stepCount.fresh = true;
        controller.stepCount.value = 21;
        controller.stepCount.quality = 0;
        controller.stepCount.sourceTimestampMs =
            QDateTime::currentMSecsSinceEpoch();
        controller.stepCount.observedAtMs =
            controller.stepCount.sourceTimestampMs;
        controller.stepCount.source = QStringLiteral("sensorfw");
        controller.stepCount.timestampOrigin =
            QStringLiteral("sensorfw_signal_observation");
        monitor.collectStepSample();
        monitor.flushBuffer();
        QCOMPARE(monitor.m_lastStepCount, qint64(1919));
        QCOMPARE(monitor.m_lastHardwareStepCount, qint64(21));
        monitor.stop();
    }

    {
        FakeSensorController controller;
        controller.available << QStringLiteral("step_count");
        SensorLeaseManager leases(&controller);
        HealthStore store(dbPath);
        HealthMonitor monitor(&store, &controller, &leases, dir.path());
        monitor.start();
        QCOMPARE(monitor.m_lastStepCount, qint64(1919));
        QCOMPARE(monitor.m_lastHardwareStepCount, qint64(21));

        controller.stepCount.valid = true;
        controller.stepCount.fresh = true;
        controller.stepCount.value = 22;
        controller.stepCount.quality = 0;
        controller.stepCount.sourceTimestampMs =
            QDateTime::currentMSecsSinceEpoch() + 1;
        controller.stepCount.observedAtMs =
            controller.stepCount.sourceTimestampMs;
        controller.stepCount.source = QStringLiteral("sensorfw");
        controller.stepCount.timestampOrigin =
            QStringLiteral("sensorfw_property_observation");
        monitor.collectStepSample();
        monitor.flushBuffer();
        QCOMPARE(monitor.m_lastStepCount, qint64(1920));
        QCOMPARE(monitor.m_lastHardwareStepCount, qint64(22));
        monitor.stop();
    }

    HealthStore reopened(dbPath);
    QVERIFY(reopened.open());
    const HealthStore::StepCounterState finalState =
        reopened.stepCounterState(QStringLiteral("stepcountersensor"));
    QCOMPARE(finalState.counter, qint64(1920));
    QCOMPARE(finalState.hardwareCounter, qint64(22));
    const QJsonArray steps =
        reopened.querySamples(QStringLiteral("steps"), 0,
                              QDateTime::currentMSecsSinceEpoch() + 2000);
    QCOMPARE(steps.size(), 2);
    QCOMPARE(steps.at(0).toObject().value(QStringLiteral("value")).toInt(), 21);
    const QJsonObject firstMetadata =
        steps.at(0).toObject().value(QStringLiteral("metadata")).toObject();
    QCOMPARE(firstMetadata.value(QStringLiteral("hardware_counter")).toInt(),
             21);
    QCOMPARE(firstMetadata.value(QStringLiteral("cumulative_counter")).toInt(),
             1919);
    QVERIFY(firstMetadata.value(QStringLiteral("counter_reset")).toBool());
    const QJsonArray resets =
        reopened.querySamples(QStringLiteral("steps_reset"), 0,
                              QDateTime::currentMSecsSinceEpoch() + 2000);
    QCOMPARE(resets.size(), 1);
    const QJsonObject resetMetadata =
        resets.at(0).toObject().value(QStringLiteral("metadata")).toObject();
    QCOMPARE(resetMetadata.value(QStringLiteral("cumulative_counter")).toInt(),
             1919);
    reopened.close();
}

void TestHealthMonitor::testStepCounterNewBootEpochCarriesRawCounter()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString dbPath = dir.filePath(QStringLiteral("health.db"));
    HealthStore store(dbPath);
    QVERIFY(store.open());
    HealthStore::StepCounterState state;
    state.valid = true;
    state.source = QStringLiteral("stepcountersensor");
    state.counter = 100;
    state.hardwareCounter = 20;
    state.bootId = QStringLiteral("previous-boot");
    state.sourceTs = QDateTime::currentMSecsSinceEpoch() - 1000;
    state.localDay = QDate::currentDate().toString(Qt::ISODate);
    state.updatedAt = state.sourceTs;
    QVERIFY(store.setStepCounterState(state));
    store.close();

    FakeSensorController controller;
    controller.available << QStringLiteral("step_count");
    SensorLeaseManager leases(&controller);
    HealthMonitor monitor(&store, &controller, &leases, dir.path());
    HealthSettings settings;
    settings.heartRate.enabled = false;
    settings.steps.enabled = true;
    settings.activity.enabled = false;
    QVERIFY(monitor.setSettings(settings));
    monitor.start();
    controller.stepCount.valid = true;
    controller.stepCount.fresh = true;
    controller.stepCount.value = 30;
    controller.stepCount.quality = 0;
    controller.stepCount.sourceTimestampMs =
        QDateTime::currentMSecsSinceEpoch();
    controller.stepCount.observedAtMs =
        controller.stepCount.sourceTimestampMs;
    controller.stepCount.source = QStringLiteral("sensorfw");
    controller.stepCount.timestampOrigin =
        QStringLiteral("sensorfw_property_observation");
    monitor.collectStepSample();
    monitor.flushBuffer();
    QCOMPARE(monitor.m_lastStepCount, qint64(130));
    QCOMPARE(monitor.m_lastHardwareStepCount, qint64(30));
    QVERIFY(monitor.m_stepBootId != QStringLiteral("previous-boot"));
    monitor.stop();

    QVERIFY(store.open());
    const auto current =
        store.stepCounterState(QStringLiteral("stepcountersensor"));
    QCOMPARE(current.counter, qint64(130));
    QCOMPARE(current.hardwareCounter, qint64(30));
    QVERIFY(!current.bootId.isEmpty());
    const QJsonArray steps =
        store.querySamples(QStringLiteral("steps"), 0,
                           QDateTime::currentMSecsSinceEpoch() + 1000);
    QCOMPARE(steps.size(), 1);
    QCOMPARE(steps.at(0).toObject().value(QStringLiteral("value")).toInt(),
             30);
    const QJsonObject metadata =
        steps.at(0).toObject().value(QStringLiteral("metadata")).toObject();
    QVERIFY(metadata.value(QStringLiteral("boot_epoch_reset")).toBool());
    store.close();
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

void TestHealthMonitor::testPersistentFlushFailureBoundsMemoryWithoutAdvancingBaseline()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    HealthStore store(dir.path() + QStringLiteral("/missing/health.db"));
    FakeSensorController controller;
    controller.available << QStringLiteral("step_count");
    SensorLeaseManager leases(&controller);
    HealthMonitor monitor(&store, &controller, &leases, dir.path());

    HealthStore::Sample sample;
    sample.ts = QDateTime::currentMSecsSinceEpoch();
    sample.metric = QStringLiteral("hr");
    sample.value = 60;
    sample.source = QStringLiteral("sensorfw");
    for (int i = 0; i < 5000; ++i) {
        if (monitor.reserveSampleSlots(1))
            monitor.m_sampleBuffer.append(sample);
    }
    const int bounded = monitor.m_sampleBuffer.size();
    QVERIFY(bounded > 0 && bounded <= 1024);
    QVERIFY(monitor.m_rejectedSampleCount > 0);
    QCOMPARE(monitor.diagnostics().value(
        QStringLiteral("persistence_fault")).toString(),
        QStringLiteral("sqlite_open_failed"));

    monitor.m_lastStepCount = 100;
    monitor.m_lastHardwareStepCount = 100;
    controller.stepCount.valid = true;
    controller.stepCount.fresh = true;
    controller.stepCount.value = 150;
    controller.stepCount.source = QStringLiteral("sensorfw");
    controller.stepCount.sourceTimestampMs = sample.ts;
    controller.stepCount.observedAtMs = sample.ts;
    controller.stepCount.sequence = 2;
    monitor.acceptStepReading(controller.stepCount, false);
    QCOMPARE(monitor.m_lastStepCount, static_cast<qint64>(100));
    QCOMPARE(monitor.m_lastHardwareStepCount, static_cast<qint64>(100));
    QVERIFY(!monitor.m_stepStateDirty);
    QCOMPARE(monitor.m_sampleBuffer.size(), bounded);
}

void TestHealthMonitor::testFailedStopJournalsAndRecoversWithoutDuplicates()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QDir configDir(dir.path());
    const auto journals = [&configDir]() {
        return configDir.entryList(
            {QStringLiteral("health-pending*.json")}, QDir::Files);
    };
    const qint64 now = QDateTime::currentMSecsSinceEpoch();

    {
        HealthStore store(dir.path() + QStringLiteral("/missing/health.db"));
        FakeSensorController controller;
        HealthMonitor monitor(&store, &controller, dir.path());
        for (int i = 0; i < 3; ++i) {
            HealthStore::Sample sample;
            sample.ts = now + i;
            sample.metric = QStringLiteral("steps");
            sample.value = 10 + i;
            sample.source = QStringLiteral("sensorfw");
            sample.sourceTs = sample.ts;
            sample.metadata[QStringLiteral("counter")] = i;
            monitor.m_sampleBuffer.append(sample);
        }
        monitor.m_lastStepCount = 500;
        monitor.m_lastHardwareStepCount = 500;
        monitor.m_lastStepTs = now;
        monitor.m_lastStepDay = QStringLiteral("2026-12-08");
        monitor.m_stepStateDirty = true;
        QCOMPARE(monitor.stop(), HealthMonitor::StopResult::Journaled);
        QCOMPARE(journals().size(), 1);
        QVERIFY(monitor.m_sampleBuffer.isEmpty());
        QCOMPARE(monitor.stop(), HealthMonitor::StopResult::Journaled);
        QCOMPARE(journals().size(), 1);
    }

    const QString dbPath = dir.path() + QStringLiteral("/health.db");
    HealthStore store(dbPath);
    FakeSensorController controller;
    HealthMonitor monitor(&store, &controller, dir.path());
    monitor.start();
    QVERIFY(journals().isEmpty());
    QCOMPARE(monitor.m_lastStepCount, static_cast<qint64>(500));
    QVERIFY(store.open());
    QCOMPARE(store.querySamples(QStringLiteral("steps"), 0, now + 1000).size(), 3);
    QCOMPARE(store.stepCounterState(
        QStringLiteral("stepcountersensor")).counter, static_cast<qint64>(500));
    store.close();
    QCOMPARE(monitor.stop(), HealthMonitor::StopResult::Flushed);
    QVERIFY(store.open());
    QCOMPARE(store.querySamples(QStringLiteral("steps"), 0, now + 1000).size(), 3);
}

void TestHealthMonitor::testStopFailsExplicitlyWhenAllStorageFails()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    HealthStore store(dir.path() + QStringLiteral("/missing/health.db"));
    FakeSensorController controller;
    HealthMonitor monitor(&store, &controller,
                          dir.path() + QStringLiteral("/missing-config"));
    HealthStore::Sample sample;
    sample.ts = QDateTime::currentMSecsSinceEpoch();
    sample.metric = QStringLiteral("hr");
    sample.value = 61;
    monitor.m_sampleBuffer.append(sample);

    QCOMPARE(monitor.stop(), HealthMonitor::StopResult::Failed);
    QCOMPARE(monitor.m_sampleBuffer.size(), 1);
    QCOMPARE(monitor.diagnostics().value(
        QStringLiteral("persistence_fault")).toString(),
        QStringLiteral("journal_write_failed"));
}

void TestHealthMonitor::testCommittedReplayWithJournalPresentIsIdempotent()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QDir configDir(dir.path());
    const qint64 now = QDateTime::currentMSecsSinceEpoch();

    {
        HealthStore store(dir.path() + QStringLiteral("/missing/health.db"));
        FakeSensorController controller;
        HealthMonitor monitor(&store, &controller, dir.path());
        HealthStore::Sample sample;
        sample.ts = now;
        sample.metric = QStringLiteral("steps");
        sample.value = 5;
        sample.source = QStringLiteral("sensorfw");
        sample.sourceTs = now;
        monitor.m_sampleBuffer.append(sample);
        monitor.m_lastStepCount = 500;
        monitor.m_lastHardwareStepCount = 500;
        monitor.m_lastStepTs = now;
        monitor.m_lastStepDay = QStringLiteral("2026-12-08");
        monitor.m_stepStateDirty = true;
        QCOMPARE(monitor.stop(), HealthMonitor::StopResult::Journaled);
    }
    const QStringList names = configDir.entryList(
        {QStringLiteral("health-pending*.json")}, QDir::Files);
    QCOMPARE(names.size(), 1);
    QFile journalFile(configDir.filePath(names.first()));
    QVERIFY(journalFile.open(QIODevice::ReadOnly));
    const QByteArray original = journalFile.readAll();
    journalFile.close();

    const QString dbPath = dir.path() + QStringLiteral("/health.db");
    {
        HealthStore store(dbPath);
        FakeSensorController controller;
        HealthMonitor monitor(&store, &controller, dir.path());
        monitor.start();
        QVERIFY(!monitor.m_journalBlocked);
        QVERIFY(configDir.entryList(
            {QStringLiteral("health-pending*.json")}, QDir::Files).isEmpty());
    }

    // Simulate a crash after the commit but before the unlink, with newer
    // state already stored.
    {
        HealthStore store(dbPath);
        QVERIFY(store.open());
        HealthStore::StepCounterState newer;
        newer.valid = true;
        newer.source = QStringLiteral("stepcountersensor");
        newer.counter = 900;
        newer.hardwareCounter = 900;
        newer.sourceTs = now + 10;
        newer.localDay = QStringLiteral("2026-12-08");
        newer.updatedAt = now + 10;
        QVERIFY(store.setStepCounterState(newer));
    }
    QFile restored(configDir.filePath(names.first()));
    QVERIFY(restored.open(QIODevice::WriteOnly));
    QCOMPARE(restored.write(original), static_cast<qint64>(original.size()));
    restored.close();

    HealthStore store(dbPath);
    FakeSensorController controller;
    HealthMonitor monitor(&store, &controller, dir.path());
    monitor.start();
    QVERIFY(!monitor.m_journalBlocked);
    QVERIFY(configDir.entryList(
        {QStringLiteral("health-pending*.json")}, QDir::Files).isEmpty());
    QCOMPARE(monitor.m_lastStepCount, static_cast<qint64>(900));
    QVERIFY(store.open());
    QCOMPARE(store.querySamples(QStringLiteral("steps"), 0, now + 1000).size(), 1);
}

void TestHealthMonitor::testUnreadableJournalBlocksIngestionAndIsPreserved()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.path() + QStringLiteral("/health-pending.json");
    const QByteArray garbage("{\"version\":1,\"samples\":[{broken");
    QFile bad(path);
    QVERIFY(bad.open(QIODevice::WriteOnly));
    bad.write(garbage);
    bad.close();

    HealthStore store(dir.path() + QStringLiteral("/health.db"));
    FakeSensorController controller;
    HealthMonitor monitor(&store, &controller, dir.path());
    monitor.start();
    QVERIFY(monitor.m_journalBlocked);
    QCOMPARE(monitor.diagnostics().value(
        QStringLiteral("persistence_fault")).toString(),
        QStringLiteral("journal_unreadable"));
    QVERIFY(!monitor.reserveSampleSlots(1));
    QVERIFY(monitor.m_rejectedSampleCount > 0);
    QCOMPARE(monitor.stop(), HealthMonitor::StopResult::Failed);

    QFile after(path);
    QVERIFY(after.open(QIODevice::ReadOnly));
    QCOMPARE(after.readAll(), garbage);
    after.close();

    // Operator moves the evidence aside; ingestion resumes at the next flush.
    QVERIFY(QFile::rename(path, path + QStringLiteral(".evidence")));
    QVERIFY(monitor.flushBuffer());
    QVERIFY(!monitor.m_journalBlocked);
    QVERIFY(monitor.reserveSampleSlots(1));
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
        "INSERT INTO health_samples VALUES (1234, 'hr', 70, 0);"
        "CREATE TABLE step_counter_state "
        "(source TEXT PRIMARY KEY, counter INTEGER NOT NULL, "
        "source_ts INTEGER NOT NULL, local_day TEXT NOT NULL, "
        "updated_at INTEGER NOT NULL);"
        "INSERT INTO step_counter_state VALUES "
        "('stepcountersensor', 1898, 2000, '2025-06-04', 2001);",
        nullptr, nullptr, &error), SQLITE_OK);
    if (error)
        sqlite3_free(error);
    sqlite3_close(raw);

    HealthStore store(dbPath);
    QVERIFY(store.open());
    const QJsonArray samples =
        store.querySamples(QStringLiteral("hr"), 0, 2000);
    QCOMPARE(samples.size(), 1);
    const QJsonObject legacy = samples.at(0).toObject();
    QCOMPARE(legacy.value(QStringLiteral("source")).toString(),
             QStringLiteral("unknown"));
    const QJsonObject legacyMetadata =
        legacy.value(QStringLiteral("metadata")).toObject();
    QVERIFY(!legacyMetadata.contains(QStringLiteral("attempts")));
    QVERIFY(!legacyMetadata.contains(QStringLiteral("retries")));
    const HealthStore::StepCounterState migrated =
        store.stepCounterState(QStringLiteral("stepcountersensor"));
    QVERIFY(migrated.valid);
    QCOMPARE(migrated.counter, qint64(1898));
    QCOMPARE(migrated.hardwareCounter, qint64(-1));

    HealthStore::Sample current;
    current.ts = 1500;
    current.metric = QStringLiteral("hr");
    current.value = 68;
    current.quality = 0;
    current.source = QStringLiteral("sensorfw");
    current.sourceTs = current.ts;
    current.metadata[QStringLiteral("attempts")] = 2;
    current.metadata[QStringLiteral("retries")] = 1;
    current.metadata[QStringLiteral("timestamp_origin")] =
        QStringLiteral("sensorfw_signal_observation");
    QVector<HealthStore::Sample> currentSamples;
    currentSamples.append(current);
    QVERIFY(store.writeSamples(currentSamples));

    const QJsonArray combined =
        store.querySamples(QStringLiteral("hr"), 0, 2000);
    QCOMPARE(combined.size(), 2);
    QCOMPARE(combined.at(0).toObject().value(QStringLiteral("value")).toInt(),
             70);
    QVERIFY(!combined.at(0).toObject()
                 .value(QStringLiteral("metadata")).toObject()
                 .contains(QStringLiteral("attempts")));
    const QJsonObject currentMetadata =
        combined.at(1).toObject().value(QStringLiteral("metadata")).toObject();
    QCOMPARE(currentMetadata.value(QStringLiteral("attempts")).toInt(), 2);
    QCOMPARE(currentMetadata.value(QStringLiteral("retries")).toInt(), 1);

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

void TestHealthMonitor::testMovementBurstPiggybacksOnPeriodicHrWakeAndRecordsSample()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    HealthStore store(dir.filePath(QStringLiteral("health.db")));
    FakeSensorController controller;
    controller.available << QStringLiteral("heart_rate")
                         << QStringLiteral("step_count")
                         << QStringLiteral("accelerometer");
    SensorLeaseManager leases(&controller);
    HealthMonitor monitor(&store, &controller, &leases, dir.path());
    useTestWakeAlarm(monitor, dir.path());
    HealthSettings settings;
    settings.enabled = true;
    settings.heartRate.enabled = true;
    settings.heartRate.samplingMode = QStringLiteral("ten_minute_burst");
    settings.heartRate.cadenceSeconds = 600;
    settings.steps.enabled = true;
    settings.activity.sleepMovementEnabled = true;
    // Keep the burst short so the test does not need to wait out the
    // production 3-second default.
    settings.activity.movementBurstDurationMs = 1000;
    QVERIFY(monitor.setSettings(settings));
    monitor.setBatteryState(80, false);
    monitor.start();

    advanceAlarm(monitor);
    QTRY_COMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 1);

    SensorController::SensorReading hr;
    hr.valid = true;
    hr.fresh = true;
    hr.value = 65;
    hr.quality = 0;
    hr.observedAtMs = QDateTime::currentMSecsSinceEpoch();
    hr.sourceTimestampMs = hr.observedAtMs;
    hr.source = QStringLiteral("sensorfw");
    hr.timestampOrigin = QStringLiteral("sensorfw_signal_observation");
    hr.sequence = 1;
    hr.backendGeneration = 1;
    hr.sessionMarker = 1;
    // Left over from an earlier burst: must not count towards this one.
    monitor.m_movementClassifier.addSample(1, 0, 0, 1000);
    monitor.onMinuteHeartRateReading(hr);

    // The movement burst piggybacks on this same wake: a transient
    // accelerometer lease is taken without acquiring any new wakeup, and the
    // heart-rate wake is held open until the (short) burst completes.
    QTRY_COMPARE(leases.leaseCount(QStringLiteral("accelerometer")), 1);
    QVERIFY(monitor.m_minuteHeartRateWakeHeld);

    QTRY_VERIFY_WITH_TIMEOUT(
        leases.leaseCount(QStringLiteral("accelerometer")) == 0, 5000);
    QTRY_VERIFY_WITH_TIMEOUT(!monitor.m_minuteHeartRateWakeHeld, 5000);
    QVERIFY(!monitor.m_movementBurstActive);

    monitor.flushBuffer();
    QVERIFY(store.open());
    const QJsonArray movement = store.queryLatest(QStringLiteral("movement"), 1);
    QCOMPARE(movement.size(), 1);
    QCOMPARE(movement.first().toObject().value(QStringLiteral("metadata"))
                 .toObject().value(QStringLiteral("samples")).toInt(-1), 0);
    store.close();
    monitor.stop();
}

void TestHealthMonitor::testHeartRateCadenceAllowListAcceptsAndRejectsValues()
{
    HealthSettings expected;
    expected.enabled = true;
    expected.heartRate.enabled = true;
    expected.heartRate.samplingMode = QStringLiteral("ten_minute_burst");
    expected.steps.enabled = true;
    HealthSettings parsed;
    QString fault;

    for (int cadence : {300, 600, 900, 1800, 3600}) {
        expected.heartRate.cadenceSeconds = cadence;
        QVERIFY(HealthSettings::parseJson(
            QJsonDocument(expected.toJson()).toJson(), parsed, fault));
        QCOMPARE(parsed.heartRate.cadenceSeconds, cadence);
    }

    QJsonObject json = expected.toJson();
    QJsonObject heartRate = json.value(QStringLiteral("heart_rate")).toObject();
    heartRate[QStringLiteral("cadence_seconds")] = 450;
    json[QStringLiteral("heart_rate")] = heartRate;
    QVERIFY(!HealthSettings::parseJson(
        QJsonDocument(json).toJson(), parsed, fault));
    QVERIFY(fault.contains(QStringLiteral("cadence_seconds")));
}

void TestHealthMonitor::testChargingGateSkipsHeartRateBurstWhenConfigured()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    HealthStore store(dir.filePath(QStringLiteral("health.db")));
    FakeSensorController controller;
    controller.available << QStringLiteral("heart_rate")
                         << QStringLiteral("step_count");
    SensorLeaseManager leases(&controller);
    HealthMonitor monitor(&store, &controller, &leases, dir.path());
    useTestWakeAlarm(monitor, dir.path());
    HealthSettings settings;
    settings.enabled = true;
    settings.heartRate.enabled = true;
    settings.heartRate.samplingMode = QStringLiteral("ten_minute_burst");
    settings.heartRate.cadenceSeconds = 600;
    settings.heartRate.skipWhenCharging = true;
    settings.steps.enabled = true;
    QVERIFY(monitor.setSettings(settings));
    monitor.setBatteryState(80, /*charging=*/true);
    monitor.start();

    advanceAlarm(monitor);
    QTest::qWait(200);
    QCOMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 0);
    const QJsonArray audit =
        leases.diagnostics().value(QStringLiteral("audit")).toArray();
    bool skipRecorded = false;
    for (const QJsonValue &value : audit) {
        if (value.toObject().value(QStringLiteral("event")).toString() ==
            QLatin1String("hr_burst_skipped_charging"))
            skipRecorded = true;
    }
    QVERIFY(skipRecorded);
    monitor.stop();
}

void TestHealthMonitor::testConsumptionSampleRecordsOffWristBackoffOutcome()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    HealthStore store(dir.filePath(QStringLiteral("health.db")));
    FakeSensorController controller;
    controller.available << QStringLiteral("heart_rate")
                         << QStringLiteral("step_count");
    SensorLeaseManager leases(&controller);
    HealthMonitor monitor(&store, &controller, &leases, dir.path());
    useTestWakeAlarm(monitor, dir.path());
    monitor.start();

    auto setSteps = [&](int value) {
        controller.stepCount.valid = true;
        controller.stepCount.fresh = true;
        controller.stepCount.value = value;
        controller.stepCount.source = QStringLiteral("sensorfw");
        controller.stepCount.sourceTimestampMs =
            QDateTime::currentMSecsSinceEpoch();
        controller.stepCount.timestampOrigin =
            QStringLiteral("sensorfw_signal_observation");
        monitor.onStepCountReadingAvailable(controller.stepCount);
    };
    auto miss = [&](const QString &reason) {
        monitor.startHeartRateBurst();
        monitor.finishHeartRateAttempt(false, reason);
    };

    // Two consecutive no-contact misses arm the off-wrist back-off, so the
    // next 10-minute tick skips the heart-rate attempt entirely (and would
    // leave no hr/hr_miss row in health.db). Confirm the consumption
    // telemetry still records why, so this is diagnosable after the fact.
    setSteps(100);
    miss(QStringLiteral("no_contact"));
    miss(QStringLiteral("no_contact"));
    QVERIFY(monitor.offWristHeartRateBackoffApplies(true));
    monitor.onSampleTimer();
    QVERIFY(!monitor.m_heartRateBurstActive);
    QCOMPARE(monitor.m_lastHeartRateWakeOutcome,
             QStringLiteral("off_wrist_backoff"));

    monitor.recordConsumptionSample(QStringLiteral("hr_wake"));
    monitor.flushBuffer();
    QVERIFY(store.open());
    const QJsonArray consumption =
        store.queryLatest(QStringLiteral("consumption"), 1);
    QCOMPARE(consumption.size(), 1);
    const QJsonObject metadata =
        consumption.first().toObject().value(QStringLiteral("metadata"))
            .toObject();
    QCOMPARE(metadata.value(QStringLiteral("hr_outcome")).toString(),
              QStringLiteral("off_wrist_backoff"));
    QCOMPARE(metadata.value(QStringLiteral("hr_off_wrist_skips")).toInt(), 1);
    store.close();
    monitor.stop();
}

QTEST_MAIN(TestHealthMonitor)
#include "tst_healthmonitor.moc"