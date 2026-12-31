#include <QtTest/QtTest>
#include "profilemanager.h"
#include <QTemporaryDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QSet>

#include <sys/stat.h>

class TestProfileManager : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase();
    void init();
    void cleanup();
    
    // Default profiles tests
    void testLoadDefaultProfiles();
    void testDefaultProfileCount();
    void testDefaultProfileIds();
    void testPowerModeProfiles();
    void testSavedWeekNameAndDescriptionMigrate();
    void testNewStateFileIsNotWritableByOthers();
    void testDefaultActiveProfile();
    void testDefaultWorkoutProfiles();
    
    // CRUD operations
    void testAddProfile();
    void testAddProfileAutoGenerateId();
    void testAddProfileDuplicateId();
    void testAddInvalidProfile();
    void testUpdateProfile();
    void testUpdateNonExistentProfile();
    void testDeleteProfile();
    void testDeleteNonExistentProfile();
    void testDeleteActiveProfile();
    void testHasProfile();
    void testGetProfile();
    void testGetProfiles();
    
    // Active profile management
    void testSetActiveProfile();
    void testSetActiveProfileNonExistent();
    void testSetActiveProfileSignal();
    void testActiveProfileCaseInsensitive();
    
    // Workout profile management
    void testSetWorkoutProfile();
    void testSetWorkoutProfileNonExistent();
    void testGetWorkoutProfile();
    void testClearWorkoutProfile();
    
    // Persistence tests
    void testSaveAndLoadProfiles();
    void testSavePreservesActiveProfile();
    void testSavePreservesWorkoutProfiles();
    void testLegacyDefaultActiveMigratesToWeek();
    void testModifiedLegacyActiveIsPreserved();
    void testMissingBuiltinsMergeWithoutDuplicates();
    void testMissingWeekIsMerged();
    void testLegacyWeekSamplingContractIsMerged();
    void testLoadFromNonExistentFile();
    void testLoadInvalidJson();
    void testLoadWithMissingActiveProfile();
    void testSaveCreatesDirectory();
    
    // Builtin profile tests
    void testBuiltinProfileFlag();
    void testDeleteBuiltinProfile();
    void testBuiltinProfileJsonRoundTrip();
    
    // Signal tests
    void testActiveProfileChangedSignal();
    void testProfilesChangedSignalOnAdd();
    void testProfilesChangedSignalOnUpdate();
    void testProfilesChangedSignalOnDelete();

private:
    QTemporaryDir *m_tempDir;
    ProfileManager *m_manager;
    
    PowerProfile createTestProfile(const QString &id, const QString &name);
};

void TestProfileManager::initTestCase()
{
    qRegisterMetaType<QString>("QString");
    // Point to the source-tree default profiles for testing
    qputenv("POWERD_DEFAULT_PROFILES",
            QByteArray(CMAKE_SOURCE_DIR "/data/default-profiles.json"));
}

void TestProfileManager::init()
{
    m_tempDir = new QTemporaryDir();
    QVERIFY(m_tempDir->isValid());
    m_manager = new ProfileManager(m_tempDir->path(), this);
}

void TestProfileManager::cleanup()
{
    delete m_manager;
    m_manager = nullptr;
    delete m_tempDir;
    m_tempDir = nullptr;
}

PowerProfile TestProfileManager::createTestProfile(const QString &id, const QString &name)
{
    PowerProfile p;
    p.id = id;
    p.name = name;
    p.icon = QStringLiteral("ios-heart");
    p.color = QStringLiteral("#FF0000");
    p.sensors.heart_rate = SensorMode::Medium;
    return p;
}

// ─── Default Profiles Tests ─────────────────────────────────────────────────

void TestProfileManager::testLoadDefaultProfiles()
{
    m_manager->loadDefaultProfiles();
    QVERIFY(!m_manager->profiles().isEmpty());
}

void TestProfileManager::testDefaultProfileCount()
{
    m_manager->loadDefaultProfiles();
    QCOMPARE(m_manager->profiles().size(), 13);
}

void TestProfileManager::testDefaultProfileIds()
{
    m_manager->loadDefaultProfiles();
    
    QStringList expectedIds = {
        QStringLiteral("week"),
        QStringLiteral("steps_only"),
        QStringLiteral("time_only"),
        QStringLiteral("workout"),
        QStringLiteral("hike_balanced"),
        QStringLiteral("max_battery"),
        QStringLiteral("ultra_saver_indoor"),
        QStringLiteral("ultra_saver_outdoor"),
        QStringLiteral("health_indoor"),
        QStringLiteral("health_outdoor"),
        QStringLiteral("smartwatch_indoor"),
        QStringLiteral("smartwatch_outdoor"),
        QStringLiteral("performance_outdoor")
    };
    
    for (const QString &id : expectedIds) {
        QVERIFY2(m_manager->hasProfile(id), qPrintable(QString("Missing profile: %1").arg(id)));
        PowerProfile p = m_manager->profile(id);
        QVERIFY(p.isValid());
        QVERIFY(!p.name.isEmpty());
        QVERIFY2(!p.description.isEmpty(),
                 qPrintable(QStringLiteral("No description: ") + id));
    }
}

void TestProfileManager::testPowerModeProfiles()
{
    m_manager->loadDefaultProfiles();

    const PowerProfile normal =
        m_manager->profile(QStringLiteral("week"));
    QCOMPARE(normal.name, QStringLiteral("Normal"));
    QVERIFY(normal.sampling.heart_rate.mode !=
            ProfileSamplingMode::Off);
    QVERIFY(normal.sampling.step_counter.mode !=
            ProfileSamplingMode::Off);

    const PowerProfile steps =
        m_manager->profile(QStringLiteral("steps_only"));
    QCOMPARE(steps.sampling.heart_rate.mode,
             ProfileSamplingMode::Off);
    QVERIFY(steps.sampling.step_counter.mode !=
            ProfileSamplingMode::Off);
    QVERIFY(steps.features.dedicated_step_counter);
    QCOMPARE(steps.sensors.heart_rate, SensorMode::Off);
    QCOMPARE(steps.sensors.gps, GpsMode::Off);

    const PowerProfile time =
        m_manager->profile(QStringLiteral("time_only"));
    QCOMPARE(time.sampling.heart_rate.mode, ProfileSamplingMode::Off);
    QCOMPARE(time.sampling.step_counter.mode,
             ProfileSamplingMode::Off);
    QCOMPARE(time.sensors.accelerometer, SensorMode::Off);
    QCOMPARE(time.sensors.heart_rate, SensorMode::Off);
    QCOMPARE(time.sensors.gps, GpsMode::Off);
    QCOMPARE(time.radios.ble.state, RadioState::Off);
    QVERIFY(!time.system.tilt_to_wake);

    const PowerProfile workout =
        m_manager->profile(QStringLiteral("workout"));
    QCOMPARE(workout.sensors.gps, GpsMode::Continuous);
    QCOMPARE(workout.sensors.barometer, BaroMode::High);
    QCOMPARE(workout.sensors.heart_rate, SensorMode::High);
    QVERIFY(workout.sampling.heart_rate.mode !=
            ProfileSamplingMode::Off);
}

void TestProfileManager::testNewStateFileIsNotWritableByOthers()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("profiles.json"));
    ProfileManager defaults(dir.path());
    defaults.loadDefaultProfiles();

    // The watch's kernel ignores the umask for QSaveFile's temporary files.
    const mode_t mask = umask(0);
    const bool saved = defaults.saveProfiles();
    umask(mask);
    QVERIFY(saved);

    struct stat info;
    QCOMPARE(stat(QFile::encodeName(path).constData(), &info), 0);
    QCOMPARE(int(info.st_mode & 0777), 0644);

    QVERIFY(QFile::setPermissions(
        path, QFileDevice::ReadOwner | QFileDevice::WriteOwner));
    QVERIFY(defaults.saveProfiles());
    QCOMPARE(stat(QFile::encodeName(path).constData(), &info), 0);
    QCOMPARE(int(info.st_mode & 0777), 0600);
}

void TestProfileManager::testSavedWeekNameAndDescriptionMigrate()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    ProfileManager defaults(dir.path());
    defaults.loadDefaultProfiles();
    QVERIFY(defaults.saveProfiles());

    QFile file(dir.filePath(QStringLiteral("profiles.json")));
    QVERIFY(file.open(QIODevice::ReadOnly));
    QJsonObject root =
        QJsonDocument::fromJson(file.readAll()).object();
    file.close();
    QJsonArray profiles;
    for (const QJsonValue &value :
         root.value(QStringLiteral("profiles")).toArray()) {
        QJsonObject profile = value.toObject();
        const QString id =
            profile.value(QStringLiteral("id")).toString();
        if (id == QLatin1String("week")) {
            profile[QStringLiteral("name")] = QStringLiteral("Week");
            profile.remove(QStringLiteral("description"));
        } else if (id == QLatin1String("health_indoor")) {
            profile[QStringLiteral("name")] =
                QStringLiteral("My Indoor");
            profile.remove(QStringLiteral("description"));
        }
        profiles.append(profile);
    }
    root[QStringLiteral("profiles")] = profiles;
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    file.write(QJsonDocument(root).toJson(QJsonDocument::Compact));
    file.close();

    ProfileManager reopened(dir.path());
    QVERIFY(reopened.loadProfiles());
    const PowerProfile week =
        reopened.profile(QStringLiteral("week"));
    QCOMPARE(week.name, QStringLiteral("Normal"));
    QVERIFY(!week.description.isEmpty());
    const PowerProfile indoor =
        reopened.profile(QStringLiteral("health_indoor"));
    QCOMPARE(indoor.name, QStringLiteral("My Indoor"));
    QVERIFY(!indoor.description.isEmpty());
    QVERIFY(reopened.hasProfile(QStringLiteral("steps_only")));
    QVERIFY(reopened.hasProfile(QStringLiteral("time_only")));
    QVERIFY(reopened.hasProfile(QStringLiteral("workout")));
}

void TestProfileManager::testDefaultActiveProfile()
{
    m_manager->loadDefaultProfiles();
    QCOMPARE(m_manager->activeProfileId(), QStringLiteral("week"));
    
    PowerProfile active = m_manager->activeProfile();
    QVERIFY(active.isValid());
    QCOMPARE(active.id, QStringLiteral("week"));

    QCOMPARE(active.sensors.accelerometer, SensorMode::Off);
    QCOMPARE(active.sensors.gyroscope, SensorMode::Off);
    QCOMPARE(active.sensors.heart_rate, SensorMode::Off);
    QCOMPARE(active.sensors.gps, GpsMode::Off);
    QCOMPARE(active.sensors.barometer, BaroMode::Off);
    QCOMPARE(active.sensors.compass, CompassMode::Off);
    QCOMPARE(active.sensors.ambient_light, AmbientLightMode::Off);
    QCOMPARE(active.sampling.heart_rate.mode,
             ProfileSamplingMode::TenMinuteBurst);
    QCOMPARE(active.sampling.heart_rate.interval_minutes, 10);
    QCOMPARE(active.sampling.heart_rate.interval_ms, 0);
    QCOMPARE(active.sampling.step_counter.interval_minutes, 10);
    QVERIFY(active.features.dedicated_step_counter);
    QCOMPARE(active.radios.ble.state, RadioState::Off);
    QCOMPARE(active.radios.wifi.state, RadioState::Off);
    QVERIFY(!active.system.always_on_display);
    QCOMPARE(active.system.background_sync, BackgroundSyncMode::Off);
    QCOMPARE(active.cpu.governor, CpuGovernor::Schedutil);
    QCOMPARE(active.cpu.max_cores, 1);
    QVERIFY(active.cpu.screen_boost);
    QVERIFY(!active.processes.audio_enabled);
    QCOMPARE(active.processes.pulseaudio, ServiceState::Stopped);
    QCOMPARE(active.processes.btsyncd, ServiceState::Stopped);
}

void TestProfileManager::testDefaultWorkoutProfiles()
{
    m_manager->loadDefaultProfiles();
    
    QMap<QString, QString> workouts = m_manager->workoutProfiles();
    QVERIFY(!workouts.isEmpty());
    
    QCOMPARE(workouts.value(QStringLiteral("treadmill")), QStringLiteral("health_indoor"));
    QCOMPARE(workouts.value(QStringLiteral("outdoor_run")), QStringLiteral("health_outdoor"));
    QCOMPARE(workouts.value(QStringLiteral("outdoor_walk")), QStringLiteral("health_indoor"));
    QCOMPARE(workouts.value(QStringLiteral("cycling")), QStringLiteral("health_outdoor"));
    QCOMPARE(workouts.value(QStringLiteral("hike")),
             QStringLiteral("hike_balanced"));
    QVERIFY(workouts.value(QStringLiteral("hiking")).isEmpty());
    QCOMPARE(workouts.value(QStringLiteral("ultra_hike")), QStringLiteral("ultra_saver_outdoor"));

    // Every workout type the fitness app offers must have a power mode.
    for (const QString &type : {QStringLiteral("indoor_run"),
                                QStringLiteral("swimming"),
                                QStringLiteral("strength"),
                                QStringLiteral("yoga"),
                                QStringLiteral("other")}) {
        QVERIFY2(m_manager->hasProfile(workouts.value(type)),
                 qPrintable(QStringLiteral("Unmapped workout: ") + type));
    }
}

// ─── CRUD Operations ────────────────────────────────────────────────────────

void TestProfileManager::testAddProfile()
{
    m_manager->loadDefaultProfiles();
    int initialCount = m_manager->profiles().size();
    
    PowerProfile p = createTestProfile(QStringLiteral("test_profile"), QStringLiteral("Test Profile"));
    QVERIFY(m_manager->addProfile(p));
    
    QCOMPARE(m_manager->profiles().size(), initialCount + 1);
    QVERIFY(m_manager->hasProfile(QStringLiteral("test_profile")));
    
    PowerProfile retrieved = m_manager->profile(QStringLiteral("test_profile"));
    QCOMPARE(retrieved.name, QStringLiteral("Test Profile"));
}

void TestProfileManager::testAddProfileAutoGenerateId()
{
    PowerProfile p = createTestProfile(QString(), QStringLiteral("No ID Profile"));
    QVERIFY(m_manager->addProfile(p));
    
    QCOMPARE(m_manager->profiles().size(), 1);
    PowerProfile retrieved = m_manager->profiles().first();
    QVERIFY(!retrieved.id.isEmpty());
    QVERIFY(retrieved.id.startsWith(QStringLiteral("custom_profile_")));
}

void TestProfileManager::testAddProfileDuplicateId()
{
    PowerProfile p1 = createTestProfile(QStringLiteral("duplicate"), QStringLiteral("First"));
    PowerProfile p2 = createTestProfile(QStringLiteral("duplicate"), QStringLiteral("Second"));
    
    QVERIFY(m_manager->addProfile(p1));
    QVERIFY(!m_manager->addProfile(p2)); // Should fail
    
    QCOMPARE(m_manager->profiles().size(), 1);
    QCOMPARE(m_manager->profile(QStringLiteral("duplicate")).name, QStringLiteral("First"));
}

void TestProfileManager::testAddInvalidProfile()
{
    PowerProfile p;
    // Invalid: missing id and name
    QVERIFY(!m_manager->addProfile(p));
    
    p.id = QStringLiteral("test");
    // Invalid: missing name
    QVERIFY(!m_manager->addProfile(p));
    
    QCOMPARE(m_manager->profiles().size(), 0);
}

void TestProfileManager::testUpdateProfile()
{
    PowerProfile p = createTestProfile(QStringLiteral("test"), QStringLiteral("Original"));
    m_manager->addProfile(p);
    
    p.name = QStringLiteral("Updated");
    p.sensors.heart_rate = SensorMode::High;
    p.sampling.heart_rate.mode =
        ProfileSamplingMode::TenMinuteBurst;
    p.sampling.heart_rate.interval_minutes = 10;
    p.sampling.step_counter.interval_minutes = 5;
    p.features.dedicated_step_counter = true;
    QVERIFY(m_manager->updateProfile(p));
    
    PowerProfile retrieved = m_manager->profile(QStringLiteral("test"));
    QCOMPARE(retrieved.name, QStringLiteral("Updated"));
    QCOMPARE(retrieved.sensors.heart_rate, SensorMode::High);
    QCOMPARE(retrieved.sampling.heart_rate.mode,
             ProfileSamplingMode::TenMinuteBurst);
    QCOMPARE(retrieved.sampling.heart_rate.interval_minutes, 10);
    QCOMPARE(retrieved.sampling.step_counter.interval_minutes, 5);
    QVERIFY(retrieved.features.dedicated_step_counter);
}

void TestProfileManager::testUpdateNonExistentProfile()
{
    PowerProfile p = createTestProfile(QStringLiteral("nonexistent"), QStringLiteral("Test"));
    QVERIFY(!m_manager->updateProfile(p));
}

void TestProfileManager::testDeleteProfile()
{
    PowerProfile p1 = createTestProfile(QStringLiteral("profile1"), QStringLiteral("Profile 1"));
    PowerProfile p2 = createTestProfile(QStringLiteral("profile2"), QStringLiteral("Profile 2"));
    
    m_manager->addProfile(p1);
    m_manager->addProfile(p2);
    m_manager->setActiveProfile(QStringLiteral("profile1"));
    
    QCOMPARE(m_manager->profiles().size(), 2);
    
    // Delete non-active profile
    QVERIFY(m_manager->deleteProfile(QStringLiteral("profile2")));
    QCOMPARE(m_manager->profiles().size(), 1);
    QVERIFY(!m_manager->hasProfile(QStringLiteral("profile2")));
}

void TestProfileManager::testDeleteNonExistentProfile()
{
    QVERIFY(!m_manager->deleteProfile(QStringLiteral("nonexistent")));
}

void TestProfileManager::testDeleteActiveProfile()
{
    PowerProfile p = createTestProfile(QStringLiteral("test"), QStringLiteral("Test"));
    m_manager->addProfile(p);
    m_manager->setActiveProfile(QStringLiteral("test"));
    
    // Cannot delete active profile
    QVERIFY(!m_manager->deleteProfile(QStringLiteral("test")));
    QVERIFY(m_manager->hasProfile(QStringLiteral("test")));
}

void TestProfileManager::testHasProfile()
{
    QVERIFY(!m_manager->hasProfile(QStringLiteral("test")));
    
    PowerProfile p = createTestProfile(QStringLiteral("test"), QStringLiteral("Test"));
    m_manager->addProfile(p);
    
    QVERIFY(m_manager->hasProfile(QStringLiteral("test")));
    QVERIFY(m_manager->hasProfile(QStringLiteral("TEST"))); // Case insensitive
}

void TestProfileManager::testGetProfile()
{
    PowerProfile p = createTestProfile(QStringLiteral("test"), QStringLiteral("Test Profile"));
    m_manager->addProfile(p);
    
    PowerProfile retrieved = m_manager->profile(QStringLiteral("test"));
    QVERIFY(retrieved.isValid());
    QCOMPARE(retrieved.id, QStringLiteral("test"));
    QCOMPARE(retrieved.name, QStringLiteral("Test Profile"));
    
    // Non-existent profile returns invalid profile
    PowerProfile invalid = m_manager->profile(QStringLiteral("nonexistent"));
    QVERIFY(!invalid.isValid());
}

void TestProfileManager::testGetProfiles()
{
    QVERIFY(m_manager->profiles().isEmpty());
    
    m_manager->addProfile(createTestProfile(QStringLiteral("p1"), QStringLiteral("Profile 1")));
    m_manager->addProfile(createTestProfile(QStringLiteral("p2"), QStringLiteral("Profile 2")));
    
    QList<PowerProfile> profiles = m_manager->profiles();
    QCOMPARE(profiles.size(), 2);
}

// ─── Active Profile Management ──────────────────────────────────────────────

void TestProfileManager::testSetActiveProfile()
{
    PowerProfile p = createTestProfile(QStringLiteral("test"), QStringLiteral("Test"));
    m_manager->addProfile(p);
    
    QVERIFY(m_manager->setActiveProfile(QStringLiteral("test")));
    QCOMPARE(m_manager->activeProfileId(), QStringLiteral("test"));
    
    PowerProfile active = m_manager->activeProfile();
    QCOMPARE(active.id, QStringLiteral("test"));
}

void TestProfileManager::testSetActiveProfileNonExistent()
{
    QVERIFY(!m_manager->setActiveProfile(QStringLiteral("nonexistent")));
}

void TestProfileManager::testSetActiveProfileSignal()
{
    PowerProfile p = createTestProfile(QStringLiteral("test"), QStringLiteral("Test Name"));
    m_manager->addProfile(p);
    
    QSignalSpy spy(m_manager, &ProfileManager::activeProfileChanged);
    
    m_manager->setActiveProfile(QStringLiteral("test"));
    
    QCOMPARE(spy.count(), 1);
    QList<QVariant> args = spy.takeFirst();
    QCOMPARE(args.at(0).toString(), QStringLiteral("test"));
    QCOMPARE(args.at(1).toString(), QStringLiteral("Test Name"));
}

void TestProfileManager::testActiveProfileCaseInsensitive()
{
    PowerProfile p = createTestProfile(QStringLiteral("test"), QStringLiteral("Test"));
    m_manager->addProfile(p);
    
    QVERIFY(m_manager->setActiveProfile(QStringLiteral("TEST")));
    QCOMPARE(m_manager->activeProfileId(), QStringLiteral("TEST"));
    
    PowerProfile active = m_manager->activeProfile();
    QVERIFY(active.isValid());
}

// ─── Workout Profile Management ─────────────────────────────────────────────

void TestProfileManager::testSetWorkoutProfile()
{
    PowerProfile p = createTestProfile(QStringLiteral("running_profile"), QStringLiteral("Running"));
    m_manager->addProfile(p);
    
    QVERIFY(m_manager->setWorkoutProfile(QStringLiteral("outdoor_run"), QStringLiteral("running_profile")));
    QCOMPARE(m_manager->workoutProfileId(QStringLiteral("outdoor_run")), QStringLiteral("running_profile"));
}

void TestProfileManager::testSetWorkoutProfileNonExistent()
{
    QVERIFY(!m_manager->setWorkoutProfile(QStringLiteral("outdoor_run"), QStringLiteral("nonexistent")));
}

void TestProfileManager::testGetWorkoutProfile()
{
    PowerProfile p = createTestProfile(QStringLiteral("test"), QStringLiteral("Test"));
    m_manager->addProfile(p);
    m_manager->setWorkoutProfile(QStringLiteral("cycling"), QStringLiteral("test"));
    
    QCOMPARE(m_manager->workoutProfileId(QStringLiteral("cycling")), QStringLiteral("test"));
    
    // Non-existent workout returns empty string
    QVERIFY(m_manager->workoutProfileId(QStringLiteral("swimming")).isEmpty());
}

void TestProfileManager::testClearWorkoutProfile()
{
    PowerProfile p = createTestProfile(QStringLiteral("test"), QStringLiteral("Test"));
    m_manager->addProfile(p);
    m_manager->setWorkoutProfile(QStringLiteral("running"), QStringLiteral("test"));
    
    QVERIFY(!m_manager->workoutProfileId(QStringLiteral("running")).isEmpty());
    
    // Clear by setting empty string
    QVERIFY(m_manager->setWorkoutProfile(QStringLiteral("running"), QString()));
    QVERIFY(m_manager->workoutProfileId(QStringLiteral("running")).isEmpty());
}

// ─── Persistence Tests ──────────────────────────────────────────────────────

void TestProfileManager::testSaveAndLoadProfiles()
{
    // Add some profiles
    PowerProfile p1 =
        createTestProfile(
            QStringLiteral("p1"), QStringLiteral("Profile 1"));
    p1.sampling.heart_rate.mode =
        ProfileSamplingMode::TenMinuteBurst;
    p1.sampling.heart_rate.interval_minutes = 10;
    p1.sampling.step_counter.interval_minutes = 5;
    p1.features.dedicated_step_counter = true;
    m_manager->addProfile(p1);
    m_manager->addProfile(createTestProfile(QStringLiteral("p2"), QStringLiteral("Profile 2")));
    m_manager->setActiveProfile(QStringLiteral("p2"));
    
    // Save
    QVERIFY(m_manager->saveProfiles());
    
    // Create new manager with same config dir
    ProfileManager *newManager = new ProfileManager(m_tempDir->path());
    QVERIFY(newManager->loadProfiles());
    
    // Verify loaded state
    QCOMPARE(newManager->profiles().size(), 15);
    QVERIFY(newManager->hasProfile(QStringLiteral("p1")));
    QVERIFY(newManager->hasProfile(QStringLiteral("p2")));
    QCOMPARE(newManager->activeProfileId(), QStringLiteral("p2"));
    
    PowerProfile restoredP1 = newManager->profile(QStringLiteral("p1"));
    QCOMPARE(restoredP1.name, QStringLiteral("Profile 1"));
    QCOMPARE(restoredP1.sampling.heart_rate.mode,
             ProfileSamplingMode::TenMinuteBurst);
    QCOMPARE(restoredP1.sampling.heart_rate.interval_minutes, 10);
    QCOMPARE(restoredP1.sampling.step_counter.interval_minutes, 5);
    QVERIFY(restoredP1.features.dedicated_step_counter);
    const QJsonObject serialized = restoredP1.toJson();
    QVERIFY(serialized.value(QStringLiteral("sampling"))
                .toObject().contains(QStringLiteral("heart_rate")));
    QVERIFY(serialized.value(QStringLiteral("features"))
                .toObject()
                .value(QStringLiteral("dedicated_step_counter"))
                .toBool());
    
    delete newManager;
}

void TestProfileManager::testLegacyDefaultActiveMigratesToWeek()
{
    m_manager->loadDefaultProfiles();
    QVERIFY(m_manager->setActiveProfile(
        QStringLiteral("smartwatch_indoor")));
    QVERIFY(m_manager->saveProfiles());

    ProfileManager reopened(m_tempDir->path());
    QVERIFY(reopened.loadProfiles());
    QCOMPARE(reopened.activeProfileId(), QStringLiteral("week"));
}

void TestProfileManager::testModifiedLegacyActiveIsPreserved()
{
    m_manager->loadDefaultProfiles();
    PowerProfile modified =
        m_manager->profile(QStringLiteral("smartwatch_indoor"));
    modified.name = QStringLiteral("My Deliberate Smartwatch Profile");
    QVERIFY(m_manager->updateProfile(modified));
    QVERIFY(m_manager->setActiveProfile(
        QStringLiteral("smartwatch_indoor")));
    QVERIFY(m_manager->saveProfiles());

    ProfileManager reopened(m_tempDir->path());
    QVERIFY(reopened.loadProfiles());
    QCOMPARE(reopened.activeProfileId(),
             QStringLiteral("smartwatch_indoor"));
    QCOMPARE(reopened.profile(QStringLiteral("smartwatch_indoor")).name,
             QStringLiteral("My Deliberate Smartwatch Profile"));
}

void TestProfileManager::testMissingBuiltinsMergeWithoutDuplicates()
{
    m_manager->loadDefaultProfiles();
    PowerProfile custom =
        createTestProfile(QStringLiteral("custom"), QStringLiteral("Custom"));
    QVERIFY(m_manager->addProfile(custom));
    PowerProfile replacementWeek =
        m_manager->profile(QStringLiteral("week"));
    replacementWeek.name = QStringLiteral("Customized Week");
    QVERIFY(m_manager->updateProfile(replacementWeek));
    QVERIFY(m_manager->setActiveProfile(QStringLiteral("custom")));
    QVERIFY(m_manager->saveProfiles());

    QFile file(m_tempDir->filePath(QStringLiteral("profiles.json")));
    QVERIFY(file.open(QIODevice::ReadOnly));
    QJsonDocument document = QJsonDocument::fromJson(file.readAll());
    file.close();
    QJsonObject root = document.object();
    QJsonArray filtered;
    for (const QJsonValue &value :
         root.value(QStringLiteral("profiles")).toArray()) {
        const QJsonObject profile = value.toObject();
        if (profile.value(QStringLiteral("id")).toString() !=
            QLatin1String("max_battery")) {
            filtered.append(profile);
        }
    }
    root[QStringLiteral("profiles")] = filtered;
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    file.write(QJsonDocument(root).toJson(QJsonDocument::Compact));
    file.close();

    ProfileManager reopened(m_tempDir->path());
    QVERIFY(reopened.loadProfiles());
    QCOMPARE(reopened.profiles().size(), 14);
    QCOMPARE(reopened.profile(QStringLiteral("week")).name,
             QStringLiteral("Customized Week"));
    QCOMPARE(reopened.activeProfileId(), QStringLiteral("custom"));
    QSet<QString> ids;
    for (const PowerProfile &profile : reopened.profiles()) {
        QVERIFY2(!ids.contains(profile.id),
                 qPrintable(QStringLiteral("Duplicate profile ") + profile.id));
        ids.insert(profile.id);
    }
}

void TestProfileManager::testMissingWeekIsMerged()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    ProfileManager defaults(dir.path());
    defaults.loadDefaultProfiles();
    QVERIFY(defaults.saveProfiles());

    QFile file(dir.filePath(QStringLiteral("profiles.json")));
    QVERIFY(file.open(QIODevice::ReadOnly));
    QJsonObject root =
        QJsonDocument::fromJson(file.readAll()).object();
    file.close();
    QJsonArray filtered;
    for (const QJsonValue &value :
         root.value(QStringLiteral("profiles")).toArray()) {
        if (value.toObject().value(QStringLiteral("id")).toString() !=
            QLatin1String("week")) {
            filtered.append(value);
        }
    }
    root[QStringLiteral("profiles")] = filtered;
    root[QStringLiteral("active_profile")] =
        QStringLiteral("max_battery");
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    file.write(QJsonDocument(root).toJson(QJsonDocument::Compact));
    file.close();

    ProfileManager reopened(dir.path());
    QVERIFY(reopened.loadProfiles());
    QVERIFY(reopened.hasProfile(QStringLiteral("week")));
    QCOMPARE(reopened.activeProfileId(), QStringLiteral("max_battery"));
}

void TestProfileManager::testLegacyWeekSamplingContractIsMerged()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    ProfileManager defaults(dir.path());
    defaults.loadDefaultProfiles();
    QVERIFY(defaults.saveProfiles());

    QFile file(dir.filePath(QStringLiteral("profiles.json")));
    QVERIFY(file.open(QIODevice::ReadOnly));
    QJsonObject root =
        QJsonDocument::fromJson(file.readAll()).object();
    file.close();
    QJsonArray profiles;
    for (const QJsonValue &value :
         root.value(QStringLiteral("profiles")).toArray()) {
        QJsonObject profile = value.toObject();
        if (profile.value(QStringLiteral("id")).toString() ==
            QLatin1String("week")) {
            profile.remove(QStringLiteral("sampling"));
            profile.remove(QStringLiteral("features"));
        }
        profiles.append(profile);
    }
    root[QStringLiteral("profiles")] = profiles;
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    file.write(QJsonDocument(root).toJson(QJsonDocument::Compact));
    file.close();

    ProfileManager reopened(dir.path());
    QVERIFY(reopened.loadProfiles());
    const PowerProfile week =
        reopened.profile(QStringLiteral("week"));
    QCOMPARE(week.sampling.heart_rate.mode,
             ProfileSamplingMode::TenMinuteBurst);
    QCOMPARE(week.sampling.heart_rate.interval_minutes, 10);
    QCOMPARE(week.sampling.step_counter.interval_minutes, 10);
    QVERIFY(week.features.dedicated_step_counter);
    QVERIFY(reopened.saveProfiles());

    QVERIFY(file.open(QIODevice::ReadOnly));
    const QJsonObject savedRoot =
        QJsonDocument::fromJson(file.readAll()).object();
    file.close();
    for (const QJsonValue &value :
         savedRoot.value(QStringLiteral("profiles")).toArray()) {
        const QJsonObject profile = value.toObject();
        if (profile.value(QStringLiteral("id")).toString() !=
            QLatin1String("week")) {
            continue;
        }
        QVERIFY(profile.contains(QStringLiteral("sampling")));
        QVERIFY(profile.contains(QStringLiteral("features")));
        return;
    }
    QFAIL("Week profile missing after migration save");
}

void TestProfileManager::testSavePreservesActiveProfile()
{
    m_manager->loadDefaultProfiles();
    m_manager->setActiveProfile(QStringLiteral("health_outdoor"));
    
    QVERIFY(m_manager->saveProfiles());
    
    ProfileManager *newManager = new ProfileManager(m_tempDir->path());
    newManager->loadProfiles();
    
    QCOMPARE(newManager->activeProfileId(), QStringLiteral("health_outdoor"));
    
    delete newManager;
}

void TestProfileManager::testSavePreservesWorkoutProfiles()
{
    m_manager->loadDefaultProfiles();
    m_manager->setWorkoutProfile(QStringLiteral("custom_workout"), QStringLiteral("health_indoor"));
    
    QVERIFY(m_manager->saveProfiles());
    
    ProfileManager *newManager = new ProfileManager(m_tempDir->path());
    newManager->loadProfiles();
    
    QCOMPARE(newManager->workoutProfileId(QStringLiteral("custom_workout")), QStringLiteral("health_indoor"));
    
    delete newManager;
}

void TestProfileManager::testLoadFromNonExistentFile()
{
    // Loading from empty directory should fall back to defaults
    QVERIFY(m_manager->loadProfiles());
    QCOMPARE(m_manager->profiles().size(), 13); // Default profiles
    QCOMPARE(m_manager->activeProfileId(), QStringLiteral("week"));
}

void TestProfileManager::testLoadInvalidJson()
{
    // Write invalid JSON to file
    QString filePath = m_tempDir->path() + QStringLiteral("/profiles.json");
    QFile file(filePath);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write("{ invalid json");
    file.close();
    
    // Should fall back to defaults
    QVERIFY(!m_manager->loadProfiles()); // Returns false but loads defaults
    QCOMPARE(m_manager->profiles().size(), 13);
}

void TestProfileManager::testLoadWithMissingActiveProfile()
{
    // Create valid JSON but with non-existent active profile
    QJsonObject root;
    root[QStringLiteral("active_profile")] = QStringLiteral("nonexistent");
    
    QJsonArray profilesArray;
    PowerProfile p = createTestProfile(QStringLiteral("test"), QStringLiteral("Test"));
    profilesArray.append(p.toJson());
    root[QStringLiteral("profiles")] = profilesArray;
    root[QStringLiteral("workout_profiles")] = QJsonObject();
    
    QString filePath = m_tempDir->path() + QStringLiteral("/profiles.json");
    QFile file(filePath);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write(QJsonDocument(root).toJson());
    file.close();
    
    QVERIFY(m_manager->loadProfiles());
    
    // Should fall back to first profile or smartwatch_indoor
    QVERIFY(!m_manager->activeProfileId().isEmpty());
}

void TestProfileManager::testSaveCreatesDirectory()
{
    QTemporaryDir tempRoot;
    QString nestedPath = tempRoot.path() + QStringLiteral("/nested/config/dir");
    
    ProfileManager *manager = new ProfileManager(nestedPath);
    manager->loadDefaultProfiles();
    
    QVERIFY(manager->saveProfiles());
    
    // Verify directory was created
    QDir dir(nestedPath);
    QVERIFY(dir.exists());
    
    // Verify file exists
    QString filePath = nestedPath + QStringLiteral("/profiles.json");
    QVERIFY(QFile::exists(filePath));
    
    delete manager;
}

// ─── Builtin Profile Tests ──────────────────────────────────────────────────

void TestProfileManager::testBuiltinProfileFlag()
{
    m_manager->loadDefaultProfiles();
    
    // All default profiles should be marked builtin
    const QList<PowerProfile> profiles = m_manager->profiles();
    for (const PowerProfile &p : profiles) {
        QVERIFY2(p.builtin, qPrintable(QString("Profile '%1' should be builtin").arg(p.id)));
    }
    
    // User-added profiles should NOT be builtin
    PowerProfile custom = createTestProfile(QStringLiteral("custom_user"), QStringLiteral("Custom"));
    QVERIFY(!custom.builtin);
    m_manager->addProfile(custom);
    
    PowerProfile retrieved = m_manager->profile(QStringLiteral("custom_user"));
    QVERIFY(!retrieved.builtin);
}

void TestProfileManager::testDeleteBuiltinProfile()
{
    m_manager->loadDefaultProfiles();
    int initialCount = m_manager->profiles().size();
    
    // Attempt to delete a builtin profile should fail
    QVERIFY(!m_manager->deleteProfile(QStringLiteral("smartwatch_indoor")));
    QCOMPARE(m_manager->profiles().size(), initialCount);
    QVERIFY(m_manager->hasProfile(QStringLiteral("smartwatch_indoor")));
    
    // Attempt to delete another builtin
    QVERIFY(!m_manager->deleteProfile(QStringLiteral("ultra_saver_indoor")));
    QCOMPARE(m_manager->profiles().size(), initialCount);
    
    // User-added profile CAN be deleted
    PowerProfile custom = createTestProfile(QStringLiteral("custom"), QStringLiteral("Custom"));
    m_manager->addProfile(custom);
    QCOMPARE(m_manager->profiles().size(), initialCount + 1);
    
    m_manager->setActiveProfile(QStringLiteral("smartwatch_indoor")); // ensure it's not active
    QVERIFY(m_manager->deleteProfile(QStringLiteral("custom")));
    QCOMPARE(m_manager->profiles().size(), initialCount);
}

void TestProfileManager::testBuiltinProfileJsonRoundTrip()
{
    m_manager->loadDefaultProfiles();
    m_manager->saveProfiles();
    
    ProfileManager *newManager = new ProfileManager(m_tempDir->path());
    newManager->loadProfiles();
    
    // Verify builtin flag survived serialization
    const QList<PowerProfile> profiles = newManager->profiles();
    bool foundBuiltin = false;
    for (const PowerProfile &p : profiles) {
        if (p.id == QStringLiteral("smartwatch_indoor")) {
            QVERIFY(p.builtin);
            foundBuiltin = true;
        }
    }
    QVERIFY(foundBuiltin);
    
    delete newManager;
}

// ─── Signal Tests ───────────────────────────────────────────────────────────

void TestProfileManager::testActiveProfileChangedSignal()
{
    PowerProfile p1 = createTestProfile(QStringLiteral("p1"), QStringLiteral("Profile 1"));
    PowerProfile p2 = createTestProfile(QStringLiteral("p2"), QStringLiteral("Profile 2"));
    
    m_manager->addProfile(p1);
    m_manager->addProfile(p2);
    m_manager->setActiveProfile(QStringLiteral("p1"));
    
    QSignalSpy spy(m_manager, &ProfileManager::activeProfileChanged);
    
    // Change to different profile
    m_manager->setActiveProfile(QStringLiteral("p2"));
    QCOMPARE(spy.count(), 1);
    
    // Setting to same profile should not emit signal
    m_manager->setActiveProfile(QStringLiteral("p2"));
    QCOMPARE(spy.count(), 1); // Still 1
    
    // Case-insensitive comparison should not emit
    m_manager->setActiveProfile(QStringLiteral("P2"));
    QCOMPARE(spy.count(), 1); // Still 1
}

void TestProfileManager::testProfilesChangedSignalOnAdd()
{
    QSignalSpy spy(m_manager, &ProfileManager::profilesChanged);
    
    PowerProfile p = createTestProfile(QStringLiteral("test"), QStringLiteral("Test"));
    m_manager->addProfile(p);
    
    QCOMPARE(spy.count(), 1);
}

void TestProfileManager::testProfilesChangedSignalOnUpdate()
{
    PowerProfile p = createTestProfile(QStringLiteral("test"), QStringLiteral("Test"));
    m_manager->addProfile(p);
    
    QSignalSpy spy(m_manager, &ProfileManager::profilesChanged);
    
    p.name = QStringLiteral("Updated");
    m_manager->updateProfile(p);
    
    QCOMPARE(spy.count(), 1);
}

void TestProfileManager::testProfilesChangedSignalOnDelete()
{
    PowerProfile p1 = createTestProfile(QStringLiteral("p1"), QStringLiteral("Profile 1"));
    PowerProfile p2 = createTestProfile(QStringLiteral("p2"), QStringLiteral("Profile 2"));
    
    m_manager->addProfile(p1);
    m_manager->addProfile(p2);
    m_manager->setActiveProfile(QStringLiteral("p1"));
    
    QSignalSpy spy(m_manager, &ProfileManager::profilesChanged);
    
    m_manager->deleteProfile(QStringLiteral("p2"));
    
    QCOMPARE(spy.count(), 1);
}

QTEST_MAIN(TestProfileManager)
#include "tst_profilemanager.moc"
