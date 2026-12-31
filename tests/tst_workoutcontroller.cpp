#include <QtTest/QtTest>
#include <QDateTime>
#include <QFile>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <limits>

#include "fakesensorcontroller.h"
#include "healthmonitor.h"
#include "healthstore.h"
#include "profilemanager.h"
#include "sensorleasemanager.h"
#include "subsystemcontroller.h"
#include "subsystempolicy.h"
#include "workoutcontroller.h"
#include "dbusinterface.h"

class WorkoutSubsystemRunner : public SubsystemCommandRunner
{
public:
    Result run(const QString &program, const QStringList &arguments,
               int) override
    {
        Result result;
        result.success = true;
        result.exitCode = 0;
        if (program == QLatin1String("/usr/libexec/bolide-subsystemctl") &&
            arguments.value(0) == QLatin1String("status")) {
            const QString subsystem = arguments.value(1);
            if (subsystem == unavailable) {
                result.output = subsystem +
                    QStringLiteral(" degraded gnss-provider-not-installed\n"
                                   "hardware-") + subsystem +
                    QStringLiteral(" active liveness-verified");
                return result;
            }
            const QString value = states.value(
                subsystem, QStringLiteral("unknown"));
            if (subsystem == QLatin1String("touch")) {
                if (value == QLatin1String("active")) {
                    result.output =
                        QStringLiteral("touch active easy-wake-ready\n")
                        + QStringLiteral(
                            "hardware-touch active easy-wake-enabled");
                } else {
                    result.output =
                        QStringLiteral(
                            "touch inactive consumers-stopped-hardware-stopped\n")
                        + QStringLiteral("hardware-touch inactive stopped");
                }
                return result;
            }
            result.output = subsystem + QLatin1Char(' ') + value +
                QLatin1String(" verified\nhardware-") + subsystem +
                QLatin1Char(' ') + value + QStringLiteral(" verified");
            return result;
        }
        if (program == QLatin1String("/usr/libexec/bolide-subsystemctl") &&
            arguments.value(0) == QLatin1String("stop")) {
            states[arguments.value(1)] = QStringLiteral("inactive");
            return result;
        }
        if (program != QLatin1String("/bin/systemctl") ||
            arguments.size() < 2) {
            return result;
        }
        const QString action =
            arguments.contains(QStringLiteral("start"))
                ? QStringLiteral("start")
                : arguments.contains(QStringLiteral("stop"))
                    ? QStringLiteral("stop")
                    : arguments.contains(QStringLiteral("restart"))
                        ? QStringLiteral("restart")
                        : arguments.at(0);
        QString subsystem = arguments.last();
        subsystem.replace(QStringLiteral("bolide-subsystem@"), QString());
        subsystem.replace(QStringLiteral(".service"), QString());
        if (action == QLatin1String("is-active")) {
            result.success =
                states.value(subsystem) == QLatin1String("active");
            result.exitCode = result.success ? 0 : 3;
        } else if (action == QLatin1String("start") ||
                   action == QLatin1String("restart")) {
            if (failStarts == subsystem) {
                result.success = false;
                result.exitCode = 1;
                result.error = QStringLiteral("start failed");
                return result;
            }
            states[subsystem] = QStringLiteral("active");
        } else if (action == QLatin1String("stop")) {
            states[subsystem] = QStringLiteral("inactive");
        }
        return result;
    }

    QMap<QString, QString> states;
    QString failStarts;
    QString unavailable;
};

class WorkoutFixture
{
public:
    explicit WorkoutFixture(
        const QString &configDir, bool loadSaved = false,
        bool asyncTransactions = false)
        : profiles(configDir)
        , store(configDir + QStringLiteral("/health.db"))
        , leases(&sensors)
        , health(&store, &sensors, &leases, configDir)
        , subsystems(&runner, asyncTransactions)
        , workout(&profiles, &subsystems, &sensors, &leases, &health, &store)
    {
        if (loadSaved)
            profiles.loadProfiles();
        else
            profiles.loadDefaultProfiles();
        sensors.available << QStringLiteral("step_count")
                          << QStringLiteral("heart_rate")
                          << QStringLiteral("barometer")
                          << QStringLiteral("gps");
        leases.setSubsystemController(&subsystems);
        QObject::connect(
            &profiles, &ProfileManager::activeProfileChanged,
            [this](const QString &id, const QString &) {
                const SensorConfig config =
                    profiles.profile(id).sensors;
                health.onProfileChanged(config);
                leases.applyProfileConfig(config);
            });
    }

    ProfileManager profiles;
    HealthStore store;
    FakeSensorController sensors;
    SensorLeaseManager leases;
    HealthMonitor health;
    WorkoutSubsystemRunner runner;
    SubsystemController subsystems;
    WorkoutController workout;
};

class TestWorkoutController : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase();
    void testExactHikeProfileMapping();
    void testStartAndStopRestoreProfile();
    void testHighHeartRateWorkoutRecordsContinuously();
    void testStrapReplacesTheWatchSensor();
    void testStrapIsForContinuousHeartRate();
    void testNormalWorkoutKeepsEverydayHeartRate();
    void testProfileChoicesDescribeTheirSensors();
    void testRequestsAreAcceptedDuringATransition();
    void testStopEndsTheWorkoutBeforeTheSensorsAreOff();
    void testContinuousHeartRateHoldsWakeLock();
    void testRejectedStartRollsBackAllLeases();
    void testPendingRequiredLeaseRejectsStart();
    void testPauseReleasesHighPowerAndResumeReacquires();
    void testStopRetriesPriorProfileRestore();
    void testStopNeverHangs();
    void testRecentRecoveryReopensSession();
    void testStopBeforeRecoveryKeepsTheWorkout();
    void testRestartBeforeRecoveryKeepsTheSensors();
    void testUnsavedStopBeforeRecoveryIsRefused();
    void testRecoveryWithAnUnreadableDatabaseIsNotStuck();
    void testLateRecoveryKeepsTheEndOfAStoppedWorkout();
    void testStaleSessionFinalizesWithoutActivation();
    void testUnavailableSensorAndGnssFaults();
    void testAsyncStartWaitsForVerifiedRequirementsAndLeases();
    void testAsyncStartVerificationTimeoutRollsBack();
    void testStartLeaseRenewalDoesNotRecurse();
    void testPermanentSubsystemFailureFailsStartImmediately();
    void testMissingGnssProviderFailsGpsWorkoutButNotProfile();
    void testWorkoutPersistsGpsAndBarometerSamples();
    void testGpsFixesAddUpToDistance();
    void testHikeFollowsItsProfile();
    void testUnavailableReadbackNeverClaimsVerification();
    void testDbusXmlContract();
};

void TestWorkoutController::initTestCase()
{
    qputenv("POWERD_DEFAULT_PROFILES",
            QByteArray(CMAKE_SOURCE_DIR "/data/default-profiles.json"));
}

void TestWorkoutController::testExactHikeProfileMapping()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    WorkoutFixture fixture(dir.path());
    QCOMPARE(fixture.profiles.workoutProfileId(QStringLiteral("hike")),
             QStringLiteral("hike_balanced"));
    QVERIFY(fixture.profiles.workoutProfileId(
        QStringLiteral("hiking")).isEmpty());

    const PowerProfile hike =
        fixture.profiles.profile(QStringLiteral("hike_balanced"));
    QVERIFY(hike.isValid());
    QCOMPARE(hike.radios.ble.state, RadioState::Off);
    QCOMPARE(hike.radios.wifi.state, RadioState::Off);
    QCOMPARE(hike.system.background_sync, BackgroundSyncMode::Off);
    QVERIFY(!hike.system.always_on_display);
    QCOMPARE(hike.sensors.heart_rate, SensorMode::Off);
    QCOMPARE(hike.sensors.gps, GpsMode::Off);
    QCOMPARE(hike.sensors.barometer, BaroMode::Off);
}

void TestWorkoutController::testHighHeartRateWorkoutRecordsContinuously()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    WorkoutFixture fixture(dir.path());

    QVERIFY(fixture.workout.startWorkout(QStringLiteral("outdoor_run")));
    QCOMPARE(fixture.profiles.activeProfile().sensors.heart_rate,
             SensorMode::High);
    QCOMPARE(fixture.leases.effectiveInterval(
        QStringLiteral("heart_rate")), 1000);

    // Every reading is kept, not only the one a heartbeat happens to see.
    QTRY_VERIFY(fixture.workout.state().value(
        QStringLiteral("active")).toBool());
    SensorController::SensorReading hr;
    hr.valid = true;
    hr.fresh = true;
    hr.quality = 0;
    hr.source = QStringLiteral("sensorfw");
    hr.backendGeneration = 1;
    hr.sessionMarker = 1;
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    for (int i = 1; i <= 3; ++i) {
        hr.sequence = i;
        hr.value = 100 + i;
        hr.sourceTimestampMs = nowMs + i;
        fixture.sensors.heartRateReadingAvailable(hr);
    }
    QVERIFY(fixture.workout.flushSamples());
    QVERIFY(fixture.store.open());
    QCOMPARE(fixture.store.querySamples(
        QStringLiteral("hr"), 0, nowMs + 60000).size(), 3);
}

void TestWorkoutController::testStrapReplacesTheWatchSensor()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    WorkoutFixture fixture(dir.path());
    using Use = WorkoutController::HeartRateUse;
    QCOMPARE(fixture.workout.continuousHeartRate(), Use::None);
    fixture.workout.addStrapHeartRate(
        90, QDateTime::currentMSecsSinceEpoch());

    QVERIFY(fixture.workout.startWorkout(QStringLiteral("yoga")));
    QTRY_COMPARE(fixture.workout.continuousHeartRate(), Use::Running);
    const auto shown = [&] {
        return fixture.workout.state().value(QStringLiteral("metrics"))
            .toObject().value(QStringLiteral("heart_rate")).toInt();
    };
    const auto source = [&] {
        return QJsonDocument::fromJson(fixture.workout.stateJson().toUtf8())
            .object().value(QStringLiteral("heart_rate_source")).toString();
    };
    SensorController::SensorReading hr;
    hr.valid = true;
    hr.fresh = true;
    hr.source = QStringLiteral("sensorfw");
    hr.backendGeneration = 1;
    hr.sessionMarker = 1;
    const auto watchReads = [&](int bpm) {
        ++hr.sequence;
        hr.value = bpm;
        hr.sourceTimestampMs = QDateTime::currentMSecsSinceEpoch();
        fixture.sensors.heartRateReadingAvailable(hr);
    };

    watchReads(101);
    QCOMPARE(shown(), 101);
    QCOMPARE(source(), QStringLiteral("watch"));
    // The watch takes over once the strap has been silent for a while.
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    fixture.workout.addStrapHeartRate(119, nowMs - 11000);
    QCOMPARE(source(), QStringLiteral("watch"));
    watchReads(102);
    QCOMPARE(shown(), 102);

    fixture.workout.addStrapHeartRate(120, nowMs);
    QCOMPARE(source(), QStringLiteral("strap"));
    watchReads(103);
    QCOMPARE(shown(), 120);

    QVERIFY(fixture.workout.flushSamples());
    QVERIFY(fixture.store.open());
    QStringList saved;
    for (const QJsonValue &value : fixture.store.querySamples(
             QStringLiteral("hr"), 0, nowMs + 60000)) {
        const QJsonObject sample = value.toObject();
        saved << QStringLiteral("%1 %2")
                     .arg(sample.value(QStringLiteral("source")).toString())
                     .arg(sample.value(QStringLiteral("value")).toInt());
    }
    saved.sort();
    QCOMPARE(saved, (QStringList{
        QStringLiteral("sensorfw 101"), QStringLiteral("sensorfw 102"),
        QStringLiteral("strap 119"), QStringLiteral("strap 120")}));

    QVERIFY(fixture.workout.pauseWorkout());
    QCOMPARE(fixture.workout.continuousHeartRate(), Use::Paused);
    fixture.workout.addStrapHeartRate(130, nowMs + 1000);
    QCOMPARE(shown(), 120);
    QVERIFY(fixture.workout.resumeWorkout());
    QTRY_COMPARE(fixture.workout.continuousHeartRate(), Use::Running);
    QCOMPARE(source(), QStringLiteral("watch"));

    QVERIFY(fixture.workout.stopWorkout());
    QTRY_COMPARE(fixture.workout.continuousHeartRate(), Use::None);
    QVERIFY(source().isEmpty());
}

// Profiles that measure now and then do it to save the battery.
void TestWorkoutController::testStrapIsForContinuousHeartRate()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    WorkoutFixture fixture(dir.path());
    QVERIFY(fixture.workout.startWorkout(QStringLiteral("hike")));
    QTRY_COMPARE(fixture.workout.state().value(
        QStringLiteral("status")).toString(), QStringLiteral("active"));
    QCOMPARE(fixture.workout.continuousHeartRate(),
             WorkoutController::HeartRateUse::None);
    QVERIFY(fixture.workout.stopWorkout());

    QVERIFY(fixture.profiles.setWorkoutProfile(
        QStringLiteral("other"), QStringLiteral("week")));
    QVERIFY(fixture.workout.startWorkout(QStringLiteral("other")));
    QTRY_COMPARE(fixture.workout.state().value(
        QStringLiteral("status")).toString(), QStringLiteral("active"));
    QCOMPARE(fixture.workout.continuousHeartRate(),
             WorkoutController::HeartRateUse::None);
}

void TestWorkoutController::testNormalWorkoutKeepsEverydayHeartRate()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    WorkoutFixture fixture(dir.path());
    QVERIFY(fixture.profiles.setWorkoutProfile(
        QStringLiteral("other"), QStringLiteral("week")));

    QVERIFY(fixture.workout.startWorkout(QStringLiteral("other")));
    QTRY_VERIFY(fixture.workout.state().value(
        QStringLiteral("active")).toBool());
    QVERIFY(!fixture.health.m_workoutActive);
    QVERIFY(fixture.workout.stopWorkout());

    QVERIFY(fixture.workout.startWorkout(QStringLiteral("yoga")));
    QVERIFY(fixture.health.m_workoutActive);
    QVERIFY(fixture.workout.stopWorkout());
    QVERIFY(!fixture.health.m_workoutActive);
}

void TestWorkoutController::testProfileChoicesDescribeTheirSensors()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    WorkoutFixture fixture(dir.path());
    PowerProfile custom =
        fixture.profiles.profile(QStringLiteral("health_outdoor"));
    custom.id = QStringLiteral("mine");
    custom.name = QStringLiteral("Mine");
    custom.builtin = false;
    custom.sensors.gps = GpsMode::Off;
    QVERIFY(fixture.profiles.addProfile(custom));
    QVERIFY(fixture.profiles.setWorkoutProfile(
        QStringLiteral("other"), QStringLiteral("steps_only")));

    QStringList ids;
    QMap<QString, QJsonObject> choices;
    for (const QJsonValue &value : fixture.workout.profileChoices()) {
        const QJsonObject choice = value.toObject();
        ids << choice.value(QStringLiteral("id")).toString();
        choices[ids.last()] = choice;
    }
    QCOMPARE(ids, (QStringList{
        QStringLiteral("week"), QStringLiteral("health_indoor"),
        QStringLiteral("health_outdoor"), QStringLiteral("hike_balanced"),
        QStringLiteral("ultra_saver_outdoor"),
        QStringLiteral("performance_outdoor"),
        QStringLiteral("steps_only"), QStringLiteral("mine")}));
    const auto ms = [&](const char *id, const char *sensor) {
        return choices.value(QLatin1String(id))
            .value(QLatin1String(sensor)).toInt(-1);
    };
    QCOMPARE(ms("week", "heart_rate_ms"), 0);
    QCOMPARE(ms("week", "gps_ms"), 0);
    QCOMPARE(ms("health_indoor", "heart_rate_ms"), 1000);
    QCOMPARE(ms("health_indoor", "gps_ms"), 0);
    QCOMPARE(ms("health_outdoor", "gps_ms"), 1000);
    QCOMPARE(ms("hike_balanced", "heart_rate_ms"), 15000);
    QCOMPARE(ms("hike_balanced", "gps_ms"), 60000);
    QCOMPARE(ms("mine", "gps_ms"), 0);
}

// A tap must not fail because some subsystem happens to be starting.
void TestWorkoutController::testRequestsAreAcceptedDuringATransition()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    WorkoutFixture fixture(dir.path(), false, true);
    DBusInterface dbus(
        &fixture.profiles, nullptr, &fixture.health, &fixture.store,
        &fixture.leases, &fixture.subsystems, &fixture.workout);
    const auto startTransition = [&](const char *subsystem) {
        QVERIFY(fixture.subsystems.requestRequirements(
            QStringLiteral("test"), {QString::fromLatin1(subsystem)},
            QStringLiteral("test")));
        QTRY_VERIFY(fixture.subsystems.isTransitioning());
    };

    startTransition("wifi");
    QVERIFY(dbus.SetActiveProfile(QStringLiteral("steps_only")));
    QCOMPARE(dbus.GetActiveProfile(), QStringLiteral("steps_only"));
    QTRY_VERIFY(!fixture.subsystems.isTransitioning());

    startTransition("audio");
    QVERIFY(dbus.StartWorkout(QStringLiteral("yoga")));
    QTRY_VERIFY(fixture.workout.state().value(
        QStringLiteral("active")).toBool());
}

void TestWorkoutController::testStopEndsTheWorkoutBeforeTheSensorsAreOff()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const auto reset = [&dir](const char *name) {
        QFile file(dir.filePath(QLatin1String(name)));
        QVERIFY(file.open(QIODevice::WriteOnly));
    };
    const auto size = [&dir](const char *name) {
        return QFileInfo(dir.filePath(QLatin1String(name))).size();
    };
    reset("wake_lock");
    reset("wake_unlock");
    WorkoutFixture fixture(dir.path(), false, true);
    fixture.workout.setWakeLockDirectory(dir.path());
    DBusInterface dbus(
        &fixture.profiles, nullptr, &fixture.health, &fixture.store,
        &fixture.leases, &fixture.subsystems, &fixture.workout);
    const auto status = [&] {
        return fixture.workout.state().value(
            QStringLiteral("status")).toString();
    };
    fixture.profiles.setActiveProfile(QStringLiteral("smartwatch_indoor"));

    // A hike only needs the wake lock while it starts and stops.
    QVERIFY(dbus.StartWorkout(QStringLiteral("hike")));
    QCOMPARE(status(), QStringLiteral("starting"));
    QVERIFY(size("wake_lock") > 0);
    QTRY_COMPARE(status(), QStringLiteral("active"));
    QVERIFY(size("wake_unlock") > 0);

    reset("wake_lock");
    reset("wake_unlock");
    QVERIFY(dbus.StopWorkout());
    QCOMPARE(status(), QStringLiteral("stopping"));
    QVERIFY(size("wake_lock") > 0);
    const QJsonValue elapsed =
        fixture.workout.state().value(QStringLiteral("elapsed_ms"));
    const QJsonValue ended =
        fixture.workout.m_state.value(QStringLiteral("end_timestamp_ms"));
    QTRY_COMPARE(status(), QStringLiteral("completed"));
    QVERIFY(size("wake_unlock") > 0);
    QCOMPARE(fixture.workout.state().value(
        QStringLiteral("elapsed_ms")), elapsed);
    QCOMPARE(fixture.workout.m_state.value(
        QStringLiteral("end_timestamp_ms")), ended);
    QCOMPARE(fixture.profiles.activeProfileId(),
             QStringLiteral("smartwatch_indoor"));

    // Stop also works before the sensors have come up.
    QVERIFY(dbus.StartWorkout(QStringLiteral("hike")));
    QCOMPARE(status(), QStringLiteral("starting"));
    QVERIFY(dbus.StopWorkout());
    QVERIFY(!fixture.workout.active());
    QTRY_VERIFY(!fixture.subsystems.isTransitioning());
    QCOMPARE(status(), QStringLiteral("failed"));
    QCOMPARE(fixture.profiles.activeProfileId(),
             QStringLiteral("smartwatch_indoor"));
}

void TestWorkoutController::testContinuousHeartRateHoldsWakeLock()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const auto reset = [&dir](const char *name) {
        QFile file(dir.filePath(QLatin1String(name)));
        QVERIFY(file.open(QIODevice::WriteOnly));
    };
    const auto read = [&dir](const char *name) {
        QFile file(dir.filePath(QLatin1String(name)));
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
    };
    reset("wake_lock");
    reset("wake_unlock");
    WorkoutFixture fixture(dir.path());
    fixture.workout.setWakeLockDirectory(dir.path());

    QVERIFY(fixture.workout.startWorkout(QStringLiteral("outdoor_run")));
    QVERIFY(read("wake_lock").startsWith("bolide-workout "));

    QVERIFY(fixture.workout.pauseWorkout());
    QCOMPARE(read("wake_unlock"), QByteArray("bolide-workout"));

    reset("wake_lock");
    reset("wake_unlock");
    QVERIFY(fixture.workout.resumeWorkout());
    QVERIFY(read("wake_lock").startsWith("bolide-workout "));
    QVERIFY(fixture.workout.stopWorkout());
    QCOMPARE(read("wake_unlock"), QByteArray("bolide-workout"));

    // A hike samples slowly on purpose, so the watch may sleep between beats.
    reset("wake_lock");
    QVERIFY(fixture.workout.startWorkout(QStringLiteral("hike")));
    fixture.workout.onHeartbeat();
    QVERIFY(read("wake_lock").isEmpty());
    QVERIFY(fixture.workout.stopWorkout());
}

void TestWorkoutController::testStartAndStopRestoreProfile()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    WorkoutFixture fixture(dir.path());

    QVERIFY(fixture.workout.startWorkout(QStringLiteral("hike")));
    QCOMPARE(fixture.profiles.activeProfileId(),
             QStringLiteral("hike_balanced"));
    QCOMPARE(fixture.leases.leaseCount(QStringLiteral("step_count")), 1);
    QCOMPARE(fixture.leases.leaseCount(QStringLiteral("heart_rate")), 1);
    QCOMPARE(fixture.leases.leaseCount(QStringLiteral("gps")), 1);
    QCOMPARE(fixture.leases.leaseCount(QStringLiteral("barometer")), 1);

    fixture.sensors.stepCount.valid = true;
    fixture.sensors.stepCount.fresh = true;
    fixture.sensors.stepCount.value = 100;
    fixture.sensors.stepCount.sequence = 1;
    fixture.sensors.stepCount.source =
        QStringLiteral("sensorfw");
    fixture.sensors.stepCount.sourceTimestampMs =
        QDateTime::currentMSecsSinceEpoch();
    fixture.sensors.heartRate.valid = true;
    fixture.sensors.heartRate.fresh = true;
    fixture.sensors.heartRate.value = 112;
    fixture.sensors.heartRate.quality = 0;
    fixture.sensors.heartRate.sequence = 1;
    fixture.sensors.heartRate.source =
        QStringLiteral("sensorfw");
    fixture.sensors.heartRate.sourceTimestampMs =
        fixture.sensors.stepCount.sourceTimestampMs;
    fixture.workout.onHeartbeat();
    fixture.sensors.stepCount.value = 110;
    fixture.sensors.stepCount.sequence = 2;
    fixture.sensors.heartRate.value = 114;
    fixture.sensors.heartRate.sequence = 2;
    fixture.sensors.heartRate.sourceTimestampMs += 10000;
    fixture.workout.onHeartbeat();
    fixture.workout.onHeartbeat();
    QCOMPARE(fixture.leases.effectiveInterval(
        QStringLiteral("heart_rate")), 15000);
    QCOMPARE(fixture.leases.effectiveInterval(
        QStringLiteral("gps")), 60000);
    QVERIFY(fixture.workout.flushSamples());

    const QJsonObject active = fixture.workout.state();
    QVERIFY(active.value(QStringLiteral("active")).toBool());
    QCOMPARE(active.value(QStringLiteral("status")).toString(),
             QStringLiteral("active"));
    QCOMPARE(active.value(QStringLiteral("workout_type")).toString(),
             QStringLiteral("hike"));
    QVERIFY(active.value(QStringLiteral("persistence_authoritative")).toBool());
    QVERIFY(active.value(QStringLiteral("sampling_policy")).isObject());
    QVERIFY(active.value(QStringLiteral("applied")).isObject());
    QVERIFY(!active.value(QStringLiteral("session_id")).toString().isEmpty());
    QCOMPARE(active.value(QStringLiteral("metrics")).toObject()
                 .value(QStringLiteral("steps")).toInt(), 10);
    QCOMPARE(active.value(QStringLiteral("metrics")).toObject()
                 .value(QStringLiteral("heart_rate")).toInt(), 114);
    QCOMPARE(active.value(QStringLiteral("metrics")).toObject()
                 .value(QStringLiteral("avg_hr")).toDouble(), 113.0);
    QCOMPARE(active.value(QStringLiteral("metrics")).toObject()
                 .value(QStringLiteral("max_hr")).toDouble(), 114.0);
    QCOMPARE(active.value(QStringLiteral("hr_history")).toArray().size(), 2);
    QVERIFY(active.value(QStringLiteral("samples")).toObject()
                .value(QStringLiteral("steps")).isArray());

    QSignalSpy published(
        &fixture.workout, &WorkoutController::workoutStateChanged);
    const auto lastPublished = [&published]() {
        return QJsonDocument::fromJson(
            published.last().first().toString().toUtf8()).object();
    };
    fixture.workout.m_lastPublishedMs = 0;
    fixture.workout.onHeartbeat();
    QCOMPARE(published.count(), 1);
    QVERIFY(lastPublished().contains(QStringLiteral("hr_history")));
    QVERIFY(!lastPublished().contains(QStringLiteral("samples")));
    QVERIFY(!lastPublished().contains(QStringLiteral("recent_workouts")));
    QVERIFY(fixture.workout.pauseWorkout());
    QVERIFY(lastPublished().contains(QStringLiteral("samples")));

    QVERIFY(fixture.workout.stopWorkout());
    QCOMPARE(fixture.profiles.activeProfileId(), QStringLiteral("week"));
    QCOMPARE(fixture.leases.leaseCount(), 0);
    QVERIFY(!fixture.workout.active());
    QVERIFY(!fixture.workout.state()
                 .value(QStringLiteral("active")).toBool());
    QCOMPARE(fixture.workout.state()
                 .value(QStringLiteral("recent_workouts")).toArray().size(), 1);
}

void TestWorkoutController::testRejectedStartRollsBackAllLeases()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    WorkoutFixture fixture(dir.path());
    fixture.sensors.available.remove(QStringLiteral("gps"));

    QVERIFY(!fixture.workout.startWorkout(QStringLiteral("hike")));
    QCOMPARE(fixture.profiles.activeProfileId(), QStringLiteral("week"));
    QCOMPARE(fixture.leases.leaseCount(), 0);
    const QJsonObject state = fixture.workout.state();
    QVERIFY(!state.value(QStringLiteral("active")).toBool());
    QCOMPARE(state.value(QStringLiteral("faults")).toObject()
                 .value(QStringLiteral("gps")).toString(),
             QStringLiteral("lease_unavailable"));
    QVERIFY(!fixture.subsystems.isActive(QStringLiteral("gnss")));
}

void TestWorkoutController::testPendingRequiredLeaseRejectsStart()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    WorkoutFixture fixture(dir.path());
    fixture.sensors.failNextIntervalApply = true;

    QVERIFY(!fixture.workout.startWorkout(QStringLiteral("hike")));
    QVERIFY(!fixture.workout.active());
    QCOMPARE(fixture.workout.state().value(
        QStringLiteral("faults")).toObject()
        .value(QStringLiteral("step_count")).toString(),
        QStringLiteral("sensor_apply_pending"));
    QCOMPARE(fixture.leases.leaseCount(), 0);
}

void TestWorkoutController::testPauseReleasesHighPowerAndResumeReacquires()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    WorkoutFixture fixture(dir.path());
    fixture.workout.m_pauseGraceMs = 0;
    QVERIFY(fixture.workout.startWorkout(QStringLiteral("hike")));

    QVERIFY(fixture.workout.pauseWorkout());
    QCOMPARE(fixture.leases.leaseCount(QStringLiteral("step_count")), 1);
    QCOMPARE(fixture.leases.leaseCount(QStringLiteral("heart_rate")), 0);
    QCOMPARE(fixture.leases.leaseCount(QStringLiteral("gps")), 0);
    QCOMPARE(fixture.leases.leaseCount(QStringLiteral("barometer")), 0);
    QVERIFY(fixture.workout.state()
                .value(QStringLiteral("paused")).toBool());

    QVERIFY(fixture.workout.resumeWorkout());
    QCOMPARE(fixture.leases.leaseCount(QStringLiteral("heart_rate")), 1);
    QCOMPARE(fixture.leases.leaseCount(QStringLiteral("gps")), 1);
    QCOMPARE(fixture.leases.leaseCount(QStringLiteral("barometer")), 1);
    QVERIFY(!fixture.workout.state()
                 .value(QStringLiteral("paused")).toBool());
    QVERIFY(fixture.workout.stopWorkout());
}

void TestWorkoutController::testStopRetriesPriorProfileRestore()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    WorkoutFixture fixture(dir.path());
    const PowerProfile prior =
        fixture.profiles.profile(QStringLiteral("smartwatch_indoor"));
    QVERIFY(fixture.profiles.setActiveProfile(prior.id));
    QVERIFY(fixture.subsystems.setRequirements(
        QStringLiteral("profile"),
        profileSubsystemRequirements(prior),
        QStringLiteral("test previous profile")));
    QVERIFY(fixture.workout.startWorkout(QStringLiteral("hike")));

    fixture.runner.failStarts = QStringLiteral("audio");
    QVERIFY(!fixture.workout.stopWorkout());
    QVERIFY(fixture.workout.active());
    QCOMPARE(fixture.workout.state()
                 .value(QStringLiteral("status")).toString(),
             QStringLiteral("stopping"));
    QCOMPARE(fixture.workout.state()
                 .value(QStringLiteral("faults")).toObject()
                 .value(QStringLiteral("profile")).toString(),
             QStringLiteral("restore_failed"));

    fixture.runner.failStarts.clear();
    QTRY_VERIFY_WITH_TIMEOUT(!fixture.workout.active(), 7000);
    QVERIFY(!fixture.workout.active());
    QVERIFY(!fixture.workout.state()
                 .value(QStringLiteral("faults")).toObject()
                 .contains(QStringLiteral("profile")));
    QCOMPARE(fixture.profiles.activeProfileId(), prior.id);
    QCOMPARE(fixture.leases.leaseCount(), 0);
}

void TestWorkoutController::testStopNeverHangs()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    WorkoutFixture fixture(dir.path());

    // The sensor backend went away: nothing is left to switch off.
    QVERIFY(fixture.workout.startWorkout(QStringLiteral("yoga")));
    fixture.sensors.ready = false;
    const QString steps = fixture.leases.acquireLease(
        QStringLiteral("health"), QStringLiteral("daily"),
        QStringLiteral("step_count"), 600000, 600000);
    fixture.leases.applyProfileConfig(SensorConfig());
    QVERIFY(fixture.workout.stopWorkout());
    QVERIFY(!fixture.workout.active());
    fixture.sensors.ready = true;
    fixture.leases.releaseLease(steps);

    // A subsystem that never settles only delays the stop.
    QVERIFY(fixture.profiles.setActiveProfile(
        QStringLiteral("smartwatch_indoor")));
    QVERIFY(fixture.workout.startWorkout(QStringLiteral("hike")));
    fixture.runner.failStarts = QStringLiteral("audio");
    QVERIFY(!fixture.workout.stopWorkout());
    QVERIFY(fixture.workout.active());
    const double endMs =
        static_cast<double>(QDateTime::currentMSecsSinceEpoch() - 61000);
    fixture.workout.m_state[QStringLiteral("end_timestamp_ms")] = endMs + 30000;
    QVERIFY(!fixture.workout.stopWorkout());
    QCOMPARE(fixture.workout.m_state
                 .value(QStringLiteral("end_timestamp_ms")).toDouble(),
             endMs + 30000);
    fixture.workout.m_state[QStringLiteral("end_timestamp_ms")] = endMs;
    fixture.workout.onHeartbeat();
    QVERIFY(!fixture.workout.active());
    QCOMPARE(fixture.workout.state()
                 .value(QStringLiteral("status")).toString(),
             QStringLiteral("completed"));
    QCOMPARE(fixture.profiles.activeProfileId(),
             QStringLiteral("smartwatch_indoor"));
}

void TestWorkoutController::testRecentRecoveryReopensSession()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    const auto setFix = [](WorkoutFixture &fixture, double latitude,
                           qint64 timestampMs) {
        auto &gps = fixture.sensors.gps;
        gps.valid = true;
        gps.fresh = true;
        gps.latitude = latitude;
        gps.longitude = 7.0;
        gps.accuracy = 5.0;
        gps.sequence = 1;
        gps.backendGeneration = 1;
        gps.sessionMarker = 1;
        gps.source = QStringLiteral("gnss_hal");
        gps.sourceTimestampMs = timestampMs;
        gps.observedAtMs = timestampMs;
    };
    QString sessionId;
    {
        WorkoutFixture first(dir.path());
        setFix(first, 46.0, nowMs - 10000);
        QVERIFY(first.workout.startWorkout(QStringLiteral("cycling")));
        first.workout.onHeartbeat();
        QVERIFY(first.workout.persistState());
        sessionId = first.workout.state()
            .value(QStringLiteral("session_id")).toString();
    }

    WorkoutFixture second(dir.path(), true);
    // About 222 m in 10 s: too fast for a runner, not for a bike.
    setFix(second, 46.002, nowMs);
    QVERIFY(second.workout.recover(
        QDateTime::currentMSecsSinceEpoch()));
    QCOMPARE(second.workout.state()
                 .value(QStringLiteral("session_id")).toString(), sessionId);
    QVERIFY(second.workout.active());
    QCOMPARE(second.leases.leaseCount(QStringLiteral("step_count")), 1);
    QCOMPARE(second.leases.leaseCount(QStringLiteral("gps")), 1);
    second.workout.onHeartbeat();
    const double distance = second.workout.state()
        .value(QStringLiteral("metrics")).toObject()
        .value(QStringLiteral("distance_m")).toDouble();
    QVERIFY2(qAbs(distance - 222) < 5, qPrintable(QString::number(distance)));
    QVERIFY(second.workout.stopWorkout());
}

void TestWorkoutController::testStopBeforeRecoveryKeepsTheWorkout()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QJsonObject persisted;
    {
        WorkoutFixture first(dir.path());
        QVERIFY(first.workout.startWorkout(QStringLiteral("cycling")));
        persisted = first.workout.state();
    }
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    persisted[QStringLiteral("elapsed_ms")] = 60000.0;
    persisted[QStringLiteral("last_heartbeat")] =
        static_cast<double>(nowMs - 10000);
    HealthStore store(dir.path() + QStringLiteral("/health.db"));
    QVERIFY(store.open());
    QVERIFY(store.saveWorkoutState(persisted));
    store.close();

    WorkoutFixture second(dir.path(), true);
    second.workout.expectRecovery();
    QCOMPARE(second.workout.state()
                 .value(QStringLiteral("status")).toString(),
             QStringLiteral("resuming"));
    QCOMPARE(second.workout.state()
                 .value(QStringLiteral("session_id")).toString(),
             persisted.value(QStringLiteral("session_id")).toString());
    QVERIFY(!second.workout.startWorkout(QStringLiteral("yoga")));

    QVERIFY(!second.workout.stopWorkout());
    QCOMPARE(second.workout.state()
                 .value(QStringLiteral("status")).toString(),
             QStringLiteral("stopping"));
    QVERIFY(second.workout.recover());
    QVERIFY(!second.workout.active());
    const QJsonObject done = second.workout.state();
    QCOMPARE(done.value(QStringLiteral("status")).toString(),
             QStringLiteral("completed"));
    QCOMPARE(done.value(QStringLiteral("session_id")).toString(),
             persisted.value(QStringLiteral("session_id")).toString());
    const double elapsed =
        done.value(QStringLiteral("elapsed_ms")).toDouble();
    QVERIFY2(elapsed >= 70000 && elapsed < 75000,
             qPrintable(QString::number(elapsed)));
    QVERIFY(second.workout.startWorkout(QStringLiteral("yoga")));
    QVERIFY(second.workout.stopWorkout());
}

void TestWorkoutController::testRestartBeforeRecoveryKeepsTheSensors()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    {
        WorkoutFixture first(dir.path());
        QVERIFY(first.workout.startWorkout(QStringLiteral("cycling")));
    }
    {
        WorkoutFixture second(dir.path(), true);
        second.workout.expectRecovery();
    }
    WorkoutFixture third(dir.path(), true);
    third.workout.expectRecovery();
    QVERIFY(third.workout.recover());
    QVERIFY(third.workout.active());
    QCOMPARE(third.leases.leaseCount(QStringLiteral("gps")), 1);
    QCOMPARE(third.leases.leaseCount(QStringLiteral("heart_rate")), 1);
    QVERIFY(third.workout.stopWorkout());
}

void TestWorkoutController::testUnsavedStopBeforeRecoveryIsRefused()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString database = dir.path() + QStringLiteral("/health.db");
    {
        WorkoutFixture first(dir.path());
        QVERIFY(first.workout.startWorkout(QStringLiteral("yoga")));
    }
    WorkoutFixture second(dir.path(), true);
    second.workout.expectRecovery();
    const auto status = [&second]() {
        return second.workout.state()
            .value(QStringLiteral("status")).toString();
    };
    second.store.close();
    const QFileDevice::Permissions mode = QFile::permissions(database);
    QVERIFY(QFile::setPermissions(database, QFileDevice::Permissions()));
    QVERIFY(!second.workout.stopWorkout());
    QCOMPARE(status(), QStringLiteral("resuming"));
    QVERIFY(QFile::setPermissions(database, mode));
    QVERIFY(!second.workout.stopWorkout());
    QCOMPARE(status(), QStringLiteral("stopping"));
    QVERIFY(second.workout.recover());
    QCOMPARE(status(), QStringLiteral("completed"));
}

void TestWorkoutController::testRecoveryWithAnUnreadableDatabaseIsNotStuck()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString database = dir.path() + QStringLiteral("/health.db");
    {
        WorkoutFixture first(dir.path());
        QVERIFY(first.workout.startWorkout(QStringLiteral("yoga")));
    }
    WorkoutFixture second(dir.path(), true);
    second.workout.expectRecovery();
    second.store.close();
    const QFileDevice::Permissions mode = QFile::permissions(database);
    QVERIFY(QFile::setPermissions(database, QFileDevice::Permissions()));
    second.workout.recover();
    QVERIFY(QFile::setPermissions(database, mode));
    if (second.workout.active())
        QVERIFY(second.workout.stopWorkout());
    QVERIFY2(second.workout.startWorkout(QStringLiteral("yoga")),
             qPrintable(second.workout.stateJson()));
    QVERIFY(second.workout.stopWorkout());
}

void TestWorkoutController::testLateRecoveryKeepsTheEndOfAStoppedWorkout()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QJsonObject persisted;
    {
        WorkoutFixture first(dir.path());
        QVERIFY(first.workout.startWorkout(QStringLiteral("yoga")));
        persisted = first.workout.state();
    }
    const double end =
        QDateTime::currentMSecsSinceEpoch() - 3 * 60 * 60 * 1000;
    persisted[QStringLiteral("status")] = QStringLiteral("stopping");
    persisted[QStringLiteral("pending_final_status")] =
        QStringLiteral("completed");
    persisted[QStringLiteral("end_timestamp_ms")] = end;
    persisted[QStringLiteral("last_heartbeat")] = end;
    HealthStore store(dir.path() + QStringLiteral("/health.db"));
    QVERIFY(store.open());
    QVERIFY(store.saveWorkoutState(persisted));
    store.close();

    WorkoutFixture second(dir.path(), true);
    second.workout.expectRecovery();
    QVERIFY(second.workout.recover());
    const QJsonObject done = second.workout.state();
    QCOMPARE(done.value(QStringLiteral("status")).toString(),
             QStringLiteral("completed"));
    QCOMPARE(done.value(QStringLiteral("end_timestamp_ms")).toDouble(), end);
}

void TestWorkoutController::testStaleSessionFinalizesWithoutActivation()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QJsonObject persisted;
    {
        WorkoutFixture first(dir.path());
        const PowerProfile prior =
            first.profiles.profile(QStringLiteral("smartwatch_indoor"));
        QVERIFY(first.profiles.setActiveProfile(prior.id));
        QVERIFY(first.subsystems.setRequirements(
            QStringLiteral("profile"),
            profileSubsystemRequirements(prior),
            QStringLiteral("test previous profile")));
        QVERIFY(first.workout.startWorkout(QStringLiteral("hike")));
        persisted = first.workout.state();
    }
    const double heartbeat =
        QDateTime::currentMSecsSinceEpoch() - 2 * 60 * 60 * 1000;
    persisted[QStringLiteral("last_heartbeat")] = heartbeat;
    HealthStore store(dir.path() + QStringLiteral("/health.db"));
    QVERIFY(store.open());
    QVERIFY(store.saveWorkoutState(persisted));
    store.close();

    WorkoutFixture second(dir.path(), true);
    second.runner.failStarts = QStringLiteral("audio");
    QVERIFY(!second.workout.recover(
        QDateTime::currentMSecsSinceEpoch()));
    QVERIFY(!second.workout.active());
    QCOMPARE(second.workout.state()
                 .value(QStringLiteral("status")).toString(),
             QStringLiteral("stopping"));
    second.runner.failStarts.clear();
    QTRY_VERIFY_WITH_TIMEOUT(
        second.workout.state().value(
            QStringLiteral("status")).toString() ==
                QLatin1String("stale_finalized"), 7000);
    QCOMPARE(second.workout.state()
                 .value(QStringLiteral("status")).toString(),
             QStringLiteral("stale_finalized"));
    QCOMPARE(second.workout.state()
                 .value(QStringLiteral("end_timestamp_ms")).toDouble(),
             heartbeat);
    QCOMPARE(second.profiles.activeProfileId(),
             QStringLiteral("smartwatch_indoor"));
    QCOMPARE(second.leases.leaseCount(), 0);
}

void TestWorkoutController::testUnavailableSensorAndGnssFaults()
{
    QTemporaryDir sensorDir;
    QVERIFY(sensorDir.isValid());
    {
        WorkoutFixture fixture(sensorDir.path());
        fixture.sensors.ready = false;
        QVERIFY(!fixture.workout.startWorkout(QStringLiteral("hike")));
        QCOMPARE(fixture.workout.state().value(
            QStringLiteral("faults")).toObject()
            .value(QStringLiteral("step_count")).toString(),
            QStringLiteral("lease_unavailable"));
        QVERIFY(!fixture.workout.state()
                     .value(QStringLiteral("applied")).toObject()
                     .value(QStringLiteral("backend_ready")).toBool());
        QCOMPARE(fixture.leases.leaseCount(), 0);
        QVERIFY(!fixture.workout.active());
    }

    QTemporaryDir subsystemDir;
    QVERIFY(subsystemDir.isValid());
    WorkoutFixture fixture(subsystemDir.path());
    fixture.runner.failStarts = QStringLiteral("sensors");
    QVERIFY(!fixture.workout.startWorkout(QStringLiteral("hike")));
    QCOMPARE(fixture.workout.state().value(
        QStringLiteral("faults")).toObject()
        .value(QStringLiteral("step_count")).toString(),
        QStringLiteral("lease_unavailable"));
    QVERIFY(!fixture.subsystems.isActive(QStringLiteral("sensors")));
    QCOMPARE(fixture.leases.leaseCount(), 0);
}

void TestWorkoutController::
    testAsyncStartWaitsForVerifiedRequirementsAndLeases()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    WorkoutFixture fixture(dir.path(), false, true);
    int profileApplications = 0;
    int leaseApplications = 0;
    QObject::connect(
        &fixture.subsystems,
        &SubsystemController::requirementsApplied,
        &fixture.workout,
        [&](const QString &owner) {
            if (owner == QLatin1String("profile"))
                ++profileApplications;
            else if (owner.startsWith(
                         QLatin1String("sensor-lease:")))
                ++leaseApplications;
        });

    QVERIFY(fixture.subsystems.requestRequirements(
        QStringLiteral("profile"),
        QSet<QString>{QStringLiteral("sensors")},
        QStringLiteral("prior profile")));
    QTRY_VERIFY_WITH_TIMEOUT(
        fixture.subsystems.isRequirementsApplied(
            QStringLiteral("profile"),
            QSet<QString>{QStringLiteral("sensors")}),
        5000);
    const int callbacksBeforeStart = profileApplications;
    QVERIFY(callbacksBeforeStart > 0);

    QVERIFY(fixture.workout.startWorkout(QStringLiteral("hike")));
    const QJsonObject pending = fixture.workout.state();
    QCOMPARE(pending.value(QStringLiteral("status")).toString(),
             QStringLiteral("starting"));
    QVERIFY(!pending.value(QStringLiteral("active")).toBool());
    QVERIFY(fixture.subsystems.isTransitioning() ||
            fixture.subsystems.hasPendingRequirements(
                QStringLiteral("profile")));
    QCOMPARE(fixture.profiles.activeProfileId(), QStringLiteral("week"));
    QVERIFY(!pending.value(QStringLiteral("faults")).toObject()
                 .contains(QStringLiteral("start")));

    QTRY_VERIFY_WITH_TIMEOUT(fixture.workout.active(), 10000);
    QVERIFY(profileApplications > callbacksBeforeStart);
    QTRY_VERIFY_WITH_TIMEOUT(leaseApplications >= 4, 10000);
    QVERIFY(fixture.subsystems.isRequirementsApplied(
        QStringLiteral("profile"), QSet<QString>()));
    QCOMPARE(fixture.workout.state()
                 .value(QStringLiteral("status")).toString(),
             QStringLiteral("active"));
    for (const QString &sensor : {
             QStringLiteral("step_count"),
             QStringLiteral("heart_rate"),
             QStringLiteral("gps"),
             QStringLiteral("barometer")}) {
        QCOMPARE(fixture.leases.leaseCount(sensor), 1);
        QVERIFY(fixture.leases.leaseStateVerified(
            fixture.workout.m_leaseIds.value(sensor)));
    }
    QVERIFY(!fixture.workout.state()
                 .value(QStringLiteral("faults")).toObject()
                 .contains(QStringLiteral("start")));
    QVERIFY(fixture.workout.stopWorkout());
}

void TestWorkoutController::testPermanentSubsystemFailureFailsStartImmediately()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    WorkoutFixture fixture(dir.path(), false, true);
    fixture.workout.m_startVerificationTimeoutMs = 60000;

    QVERIFY(fixture.workout.startWorkout(QStringLiteral("outdoor_run")));
    QCOMPARE(fixture.workout.state()
                 .value(QStringLiteral("status")).toString(),
             QStringLiteral("starting"));

    emit fixture.subsystems.transitionFailed(
        QStringLiteral("sensors"), QStringLiteral("start-submission-failed"));
    QCOMPARE(fixture.workout.state()
                 .value(QStringLiteral("status")).toString(),
             QStringLiteral("starting"));

    emit fixture.subsystems.transitionFailed(
        QStringLiteral("gnss"),
        QStringLiteral("gnss-provider-not-installed"));
    QCOMPARE(fixture.workout.state()
                 .value(QStringLiteral("status")).toString(),
             QStringLiteral("failed"));
    QVERIFY(!fixture.workout.active());
    const QJsonObject faults = fixture.workout.state()
        .value(QStringLiteral("faults")).toObject();
    QCOMPARE(faults.value(QStringLiteral("start")).toString(),
             QStringLiteral("subsystem_unavailable"));
    QCOMPARE(faults.value(QStringLiteral("gnss")).toString(),
             QStringLiteral("gnss-provider-not-installed"));
    QCOMPARE(fixture.leases.leaseCount(), 0);
}

void TestWorkoutController::
    testMissingGnssProviderFailsGpsWorkoutButNotProfile()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    WorkoutFixture fixture(dir.path(), false, true);
    fixture.runner.unavailable = QStringLiteral("gnss");

    const QSet<QString> requirements = profileSubsystemRequirements(
        fixture.profiles.profile(
            fixture.profiles.workoutProfileId(
                QStringLiteral("outdoor_run"))));
    QVERIFY(requirements.contains(QStringLiteral("gnss")));

    // Selecting a GPS profile settles even though no GNSS provider exists,
    // so the next profile switch is not rejected as "transitioning".
    QVERIFY(fixture.subsystems.requestRequirements(
        QStringLiteral("profile"), requirements,
        QStringLiteral("profile switch")));
    QTRY_VERIFY_WITH_TIMEOUT(
        !fixture.subsystems.isTransitioning(), 5000);
    QVERIFY(fixture.subsystems.isRequirementsApplied(
        QStringLiteral("profile"), requirements));
    QVERIFY(!fixture.subsystems.isActive(QStringLiteral("gnss")));

    // A GPS workout must still refuse to start without the provider.
    QVERIFY(!fixture.workout.startWorkout(QStringLiteral("outdoor_run")));
    QVERIFY(!fixture.workout.active());
    const QJsonObject faults = fixture.workout.state()
        .value(QStringLiteral("faults")).toObject();
    QCOMPARE(faults.value(QStringLiteral("start")).toString(),
             QStringLiteral("subsystem_unavailable"));
    QCOMPARE(faults.value(QStringLiteral("gnss")).toString(),
             QStringLiteral("gnss-provider-not-installed"));
    QCOMPARE(fixture.leases.leaseCount(), 0);

    QVERIFY(fixture.subsystems.requestRequirements(
        QStringLiteral("profile"), QSet<QString>(),
        QStringLiteral("normal")));
}

void TestWorkoutController::
    testAsyncStartVerificationTimeoutRollsBack()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    WorkoutFixture fixture(dir.path(), false, true);
    fixture.workout.m_startVerificationTimeoutMs = 500;
    fixture.sensors.failNextIntervalApply = true;

    QVERIFY(fixture.workout.startWorkout(QStringLiteral("hike")));
    QCOMPARE(fixture.workout.state()
                 .value(QStringLiteral("status")).toString(),
             QStringLiteral("starting"));
    QTRY_VERIFY_WITH_TIMEOUT(
        fixture.workout.state()
            .value(QStringLiteral("status")).toString() ==
                QLatin1String("failed"),
        3000);
    QVERIFY(!fixture.workout.active());
    QCOMPARE(fixture.leases.leaseCount(), 0);
    QCOMPARE(fixture.workout.state()
                 .value(QStringLiteral("faults")).toObject()
                 .value(QStringLiteral("start")).toString(),
             QStringLiteral("verification_timeout"));
}

void TestWorkoutController::testStartLeaseRenewalDoesNotRecurse()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    WorkoutFixture fixture(dir.path(), false, true);
    fixture.workout.m_startVerificationTimeoutMs = 60000;
    fixture.sensors.failNextIntervalApply = true;

    QVERIFY(fixture.workout.startWorkout(QStringLiteral("hike")));
    QTRY_VERIFY_WITH_TIMEOUT(
        fixture.workout.m_startPhase ==
            WorkoutController::StartPhase::LeaseVerificationPending,
        5000);

    // A start still waiting for a heart rate after 30 s renews its leases.
    // Each renewal emits leasesChanged, which used to re-enter the renewal
    // until the stack overflowed and powerd crashed.
    int renewals = 0;
    QObject::connect(&fixture.leases, &SensorLeaseManager::leasesChanged,
                     &fixture.workout, [&]() { ++renewals; });
    fixture.workout.m_lastStartLeaseRenewalMs = 1;
    QVERIFY(fixture.workout.advanceStartTransition());
    QVERIFY(renewals <= fixture.workout.m_leaseIds.size());
    QVERIFY(fixture.workout.m_lastStartLeaseRenewalMs > 1);
    QCOMPARE(fixture.workout.state()
                 .value(QStringLiteral("status")).toString(),
             QStringLiteral("starting"));
}

void TestWorkoutController::testWorkoutPersistsGpsAndBarometerSamples()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    WorkoutFixture fixture(dir.path());
    const qint64 observedAtMs = QDateTime::currentMSecsSinceEpoch();

    fixture.sensors.gps.valid = true;
    fixture.sensors.gps.fresh = true;
    fixture.sensors.gps.latitude = 46.8523;
    fixture.sensors.gps.longitude = -121.7603;
    fixture.sensors.gps.altitude = 1024.5;
    fixture.sensors.gps.accuracy = 6.0;
    fixture.sensors.gps.quality = 0;
    fixture.sensors.gps.sequence = 1;
    fixture.sensors.gps.backendGeneration = 2;
    fixture.sensors.gps.sessionMarker = 3;
    fixture.sensors.gps.source = QStringLiteral("gnss_hal");
    fixture.sensors.gps.sourceTimestampMs = observedAtMs - 250;
    fixture.sensors.gps.observedAtMs = observedAtMs;
    fixture.sensors.gps.timestampOrigin =
        QStringLiteral("gnss_fix_received");

    fixture.sensors.barometer.valid = true;
    fixture.sensors.barometer.fresh = true;
    fixture.sensors.barometer.value = 89950.0;
    fixture.sensors.barometer.quality = 0;
    fixture.sensors.barometer.sequence = 1;
    fixture.sensors.barometer.backendGeneration = 2;
    fixture.sensors.barometer.sessionMarker = 4;
    fixture.sensors.barometer.source = QStringLiteral("sensorfw");
    fixture.sensors.barometer.sourceTimestampMs = 7654321;
    fixture.sensors.barometer.observedAtMs = observedAtMs;
    fixture.sensors.barometer.timestampOrigin =
        QStringLiteral("sensorfw_monotonic");

    QVERIFY(fixture.workout.startWorkout(QStringLiteral("hike")));
    fixture.workout.onHeartbeat();
    fixture.workout.onHeartbeat();
    QVERIFY(fixture.workout.flushSamples());

    const QString sessionId =
        fixture.workout.state().value(
            QStringLiteral("session_id")).toString();
    QVERIFY(fixture.store.open());
    const QJsonArray gps =
        fixture.store.queryWorkoutSamples(
            sessionId, QStringLiteral("gps"), 20);
    const QJsonArray barometer =
        fixture.store.queryWorkoutSamples(
            sessionId, QStringLiteral("barometer"), 20);
    fixture.store.close();
    QCOMPARE(gps.size(), 1);
    QCOMPARE(barometer.size(), 1);

    const QJsonObject gpsSample = gps.first().toObject();
    QCOMPARE(gpsSample.value(
                 QStringLiteral("source")).toString(),
             QStringLiteral("gnss_hal"));
    QCOMPARE(gpsSample.value(
                 QStringLiteral("source_ts")).toVariant().toLongLong(),
             observedAtMs - 250);
    const QJsonObject gpsMetadata =
        gpsSample.value(QStringLiteral("metadata")).toObject();
    QCOMPARE(gpsMetadata.value(
                 QStringLiteral("latitude")).toDouble(), 46.8523);
    QCOMPARE(gpsMetadata.value(
                 QStringLiteral("longitude")).toDouble(), -121.7603);
    QCOMPARE(gpsMetadata.value(
                 QStringLiteral("sequence")).toInt(), 1);
    QCOMPARE(gpsMetadata.value(
                 QStringLiteral("session_marker")).toInt(), 3);

    const QJsonObject barometerSample =
        barometer.first().toObject();
    QCOMPARE(barometerSample.value(
                 QStringLiteral("value")).toDouble(), 89950.0);
    QCOMPARE(barometerSample.value(
                 QStringLiteral("source")).toString(),
             QStringLiteral("sensorfw"));
    QCOMPARE(barometerSample.value(
                 QStringLiteral("metadata")).toObject()
                 .value(QStringLiteral("timestamp_origin")).toString(),
             QStringLiteral("sensorfw_monotonic"));

    const QJsonObject state = fixture.workout.state();
    const QJsonObject metrics =
        state.value(QStringLiteral("metrics")).toObject();
    QCOMPARE(metrics.value(
                 QStringLiteral("latitude")).toDouble(), 46.8523);
    QCOMPARE(metrics.value(
                 QStringLiteral("longitude")).toDouble(), -121.7603);
    QCOMPARE(metrics.value(
                 QStringLiteral("pressure_pa")).toDouble(), 89950.0);
    const QJsonObject provenance =
        state.value(QStringLiteral("applied")).toObject()
            .value(QStringLiteral("provenance")).toObject();
    QVERIFY(provenance.value(
        QStringLiteral("gps_position_exposed")).toBool());
    QVERIFY(provenance.value(
        QStringLiteral("gps_verified")).toBool());
    QVERIFY(provenance.value(
        QStringLiteral("barometer_verified")).toBool());
    QCOMPARE(state.value(QStringLiteral("samples")).toObject()
                 .value(QStringLiteral("gps")).toArray().size(), 1);
    QVERIFY(fixture.workout.stopWorkout());
}

void TestWorkoutController::testGpsFixesAddUpToDistance()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    WorkoutFixture fixture(dir.path());
    SensorController::SensorReading fix;
    fix.valid = true;
    fix.fresh = true;
    fix.longitude = 7.0;
    fix.accuracy = 5.0;
    fix.quality = 0;
    fix.sourceTimestampMs = QDateTime::currentMSecsSinceEpoch();
    // Ten metres north every ten seconds.
    int metres = 0;
    const auto move = [&]() {
        metres += 10;
        fix.latitude = 46.0 + metres / 111195.0;
        fix.sourceTimestampMs += 10000;
        fix.observedAtMs = fix.sourceTimestampMs;
        ++fix.sequence;
        fixture.sensors.notifyGps(fix);
    };
    const auto metric = [&](const char *name) {
        return fixture.workout.m_metrics.value(
            QString::fromLatin1(name)).toDouble();
    };

    QVERIFY(fixture.workout.startWorkout(QStringLiteral("outdoor_run")));
    for (int i = 0; i < 11; ++i)
        move();
    QVERIFY(qAbs(metric("distance_m") - 100) < 1);
    QVERIFY(qAbs(metric("current_pace") - 1000) < 10);
    int samples = 0;
    for (const HealthStore::Sample &sample : fixture.workout.m_pendingSamples)
        samples += sample.metric == QLatin1String("gps");
    QCOMPARE(samples, 11);

    // The way walked during a pause is not part of the workout.
    QVERIFY(fixture.workout.pauseWorkout());
    QCOMPARE(metric("current_pace"), 0.0);
    for (int i = 0; i < 5; ++i)
        move();
    QVERIFY(fixture.workout.resumeWorkout());
    move();
    QVERIFY(qAbs(metric("distance_m") - 100) < 1);
    move();
    QVERIFY(qAbs(metric("distance_m") - 110) < 1);
    QVERIFY(fixture.workout.stopWorkout());
}

void TestWorkoutController::testHikeFollowsItsProfile()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    WorkoutFixture fixture(dir.path());
    const auto policy = [&](const char *profile) {
        return fixture.workout.samplingPolicy(
            QStringLiteral("hike"),
            fixture.profiles.profile(QString::fromLatin1(profile)));
    };
    QCOMPARE(policy("hike_balanced").gpsMovingMs, 60000);
    QVERIFY(policy("health_outdoor").gpsRequired);
    QCOMPARE(policy("health_outdoor").gpsMovingMs, 1000);
    QVERIFY(!policy("health_indoor").gpsRequired);
    QVERIFY(policy("health_indoor").heartRateRequired);
}

void TestWorkoutController::
    testUnavailableReadbackNeverClaimsVerification()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    WorkoutFixture fixture(dir.path());
    fixture.sensors.gps.fault = QStringLiteral("no_fix");
    fixture.sensors.barometer.fault =
        QStringLiteral("pressure_unavailable");

    QVERIFY(fixture.workout.startWorkout(QStringLiteral("hike")));
    const QJsonObject state = fixture.workout.state();
    const QJsonObject faults =
        state.value(QStringLiteral("faults")).toObject();
    QCOMPARE(faults.value(QStringLiteral("gps")).toString(),
             QStringLiteral("no_fix"));
    QCOMPARE(faults.value(QStringLiteral("barometer")).toString(),
             QStringLiteral("pressure_unavailable"));
    const QJsonObject provenance =
        state.value(QStringLiteral("applied")).toObject()
            .value(QStringLiteral("provenance")).toObject();
    QVERIFY(!provenance.value(
        QStringLiteral("gps_position_exposed")).toBool());
    QVERIFY(!provenance.value(
        QStringLiteral("gps_verified")).toBool());
    QVERIFY(!provenance.value(
        QStringLiteral("barometer_verified")).toBool());
    QCOMPARE(provenance.value(QStringLiteral("gps")).toString(),
             QStringLiteral("gnss_readback_unavailable"));
    QCOMPARE(provenance.value(QStringLiteral("barometer")).toString(),
             QStringLiteral("sensorfw_readback_unavailable"));

    fixture.sensors.gps.valid = true;
    fixture.sensors.gps.fresh = true;
    fixture.sensors.gps.sequence =
        std::numeric_limits<quint64>::max();
    fixture.sensors.gps.latitude = 48.8566;
    fixture.sensors.gps.longitude = 2.3522;
    fixture.sensors.gps.altitude = 35.0;
    fixture.sensors.gps.accuracy = 5.0;
    fixture.sensors.gps.sourceTimestampMs =
        QDateTime::currentMSecsSinceEpoch();
    fixture.sensors.gps.observedAtMs =
        fixture.sensors.gps.sourceTimestampMs;
    fixture.workout.onHeartbeat();
    const QJsonObject boundedState = fixture.workout.state();
    QVERIFY(!boundedState.value(QStringLiteral("applied")).toObject()
                 .value(QStringLiteral("provenance")).toObject()
                 .value(QStringLiteral("gps_verified")).toBool());
    QCOMPARE(boundedState.value(QStringLiteral("faults")).toObject()
                 .value(QStringLiteral("gps")).toString(),
             QStringLiteral("source_sequence_unavailable"));
    QVERIFY(fixture.workout.stopWorkout());
}

void TestWorkoutController::testDbusXmlContract()
{
    QFile xml(QStringLiteral(CMAKE_SOURCE_DIR
                             "/src/org.bolideos.powerd.xml"));
    QVERIFY(xml.open(QIODevice::ReadOnly));
    const QString source = QString::fromUtf8(xml.readAll());
    QVERIFY(source.contains(QStringLiteral("name=\"PauseWorkout\"")));
    QVERIFY(source.contains(QStringLiteral("name=\"ResumeWorkout\"")));
    QVERIFY(source.contains(QStringLiteral("name=\"GetWorkoutState\"")));
    QVERIFY(source.contains(QStringLiteral(
        "name=\"GetRecentWorkouts\"")));
    QVERIFY(source.contains(QStringLiteral(
        "<arg name=\"limit\" type=\"i\" direction=\"in\"/>")));
    QVERIFY(source.contains(QStringLiteral(
        "name=\"GetWorkout\"")));
    QVERIFY(source.contains(QStringLiteral(
        "<arg name=\"sessionId\" type=\"s\" direction=\"in\"/>")));
    QVERIFY(source.contains(QStringLiteral("name=\"ImportWorkout\"")));
    QVERIFY(source.contains(QStringLiteral("name=\"WorkoutStateChanged\"")));
}

QTEST_MAIN(TestWorkoutController)
#include "tst_workoutcontroller.moc"
