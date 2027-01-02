#include <QtTest/QtTest>
#include <QTemporaryFile>
#include <QTemporaryDir>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QXmlStreamReader>
#include <QFile>
#include <QSaveFile>
#include <QCryptographicHash>
#include <QDBusConnection>
#include <QDBusPendingReply>
#include <QDBusServer>
#include <array>
#include <linux/input.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include "dbusinterface.h"
#include "displaycontroller.h"
#include "profilemanager.h"
#include "batterymonitor.h"
#include "powersupplyobserver.h"
#include "common.h"
#include "fakesensorcontroller.h"
#include "workoutcontroller.h"
#include "audioleasemanager.h"
#include "wakeleasemanager.h"
#include "bandcontroller.h"
#include "buttonactions.h"
#include "heartratestrap.h"
#include "subsystemcontroller.h"

namespace {
// Reports every subsystem as active after start and inactive after stop.
class AudioStubRunner : public SubsystemCommandRunner
{
public:
    Result run(const QString &program, const QStringList &arguments,
               int) override
    {
        Result result;
        result.success = true;
        result.exitCode = 0;
        QString verb = arguments.value(0);
        QString name = arguments.value(1);
        if (program == QLatin1String("/bin/systemctl") &&
            !arguments.isEmpty()) {
            verb = arguments.contains(QStringLiteral("start")) ||
                    arguments.contains(QStringLiteral("restart"))
                ? QStringLiteral("start")
                : arguments.contains(QStringLiteral("stop"))
                    ? QStringLiteral("stop") : QStringLiteral("is-active");
            name = arguments.last();
            name.remove(QStringLiteral("bolide-subsystem@"));
            name.remove(QStringLiteral(".service"));
            if (verb == QLatin1String("is-active")) {
                result.success = m_active.contains(name);
                result.exitCode = result.success ? 0 : 3;
                return result;
            }
        } else if (program != QLatin1String("/usr/libexec/bolide-subsystemctl")) {
            return result;
        }
        if (verb == QLatin1String("start") ||
            verb == QLatin1String("hardware-start"))
            m_active.insert(name);
        else if (verb == QLatin1String("stop") ||
                 verb == QLatin1String("hardware-stop"))
            m_active.remove(name);
        else if (verb == QLatin1String("status")) {
            const bool on = m_active.contains(name);
            const bool touch = name == QLatin1String("touch");
            const QString state = on ? QStringLiteral("active")
                                     : QStringLiteral("inactive");
            QString reason = on ? QStringLiteral("ready")
                                : QStringLiteral("not-active");
            QString hardwareReason = reason;
            if (touch) {
                reason = on ? QStringLiteral("easy-wake-ready")
                            : QStringLiteral(
                                  "consumers-stopped-hardware-stopped");
                hardwareReason = on ? QStringLiteral("easy-wake-enabled")
                                    : QStringLiteral("stopped");
            }
            result.output = name + QLatin1Char(' ') + state +
                QLatin1Char(' ') + reason + QStringLiteral("\nhardware-") +
                name + QLatin1Char(' ') + state + QLatin1Char(' ') +
                hardwareReason;
        }
        return result;
    }

private:
    QSet<QString> m_active;
};
}

class TestDBusInterface : public QObject
{
    Q_OBJECT

private slots:
    void init();
    void cleanup();

    // GetProfiles caching
    void testGetProfilesReturnsJson();
    void testGetProfilesCacheHit();
    void testGetProfilesCacheInvalidation();
    void testGetProfilesCacheAfterAdd();
    void testGetProfilesCacheAfterDelete();

    // Profile CRUD methods
    void testGetActiveProfile();
    void testSetActiveProfile();
    void testSetActiveProfileInvalid();
    void testGetProfile();
    void testGetProfileNotFound();
    void testAddProfile();
    void testAddProfileInvalid();
    void testUpdateProfile();
    void testDeleteProfile();
    void testDeleteBuiltinProfile();

    // Battery telemetry
    void testGetBatteryHistory();
    void testGetBatteryPrediction();
    void testGetCurrentState();
    void testChargerObservation_data();
    void testChargerObservation();
    void testBatteryObservationRefreshesCanonicalState();
    void testChargerObserverFallback();
    void testDisplayDbusContract();

    // Workout methods
    void testStartStopWorkout();
    void testWorkoutStatePauseResume();
    void testWorkoutImportIsIdempotentAndPreservesActive();
    void testWorkoutImportRejectsSchemaFault();
    void testGetRecentWorkoutsClampsLimit();
    void testGetWorkoutReturnsNativeSession();
    void testGetWorkoutBoundsAndTruncatesSamples();
    void testGetWorkoutReportsMissingAndStorageErrors();
    void testGetWorkoutSummary();
    void testGetWorkoutProfiles();
    void testSetWorkoutProfile();
    void testSensorAccessLeaseIntegration();
    void testExplicitSensorLeaseApi();
    void testAudioLeaseApi();
    void testWakeLeaseApi();
    void testHeartRateStrapApi();
    void testButtonApi();
    void testBandApi();
    void testGetHealthSummary();
    void testHealthSettingsDbusAndFileShareValidationAndSignal();
    void testWorkoutProfileKeepsHighRateHeartRate();
    void testLegacyHealthBatchPersistsAndReadsAllKinds();
    void testLegacyHealthBatchValidationAndConflict();
    void testLegacyHealthBatchRollsBackPartialFailure();
    void testLegacyHealthReadBoundsAndXmlContract();
    void testChunkedWorkoutMigrationPreservesCompleteAuthority();
    void testChunkedWorkoutConflictAndReadbackRollback();
    void testV2AttachesPriorSchema1Authority();

    // Signals
    void testActiveProfileChangedSignal();
    void testProfilesChangedSignal();

private:
    QTemporaryDir *m_tempDir;
    ProfileManager *m_profileManager;
    BatteryMonitor *m_batteryMonitor;
    FakeSensorController *m_sensorController;
    SensorLeaseManager *m_sensorLeases;
    HealthStore *m_healthStore;
    HealthMonitor *m_healthMonitor;
    WorkoutController *m_workoutController;
    DBusInterface *m_interface;

    PowerProfile createTestProfile(const QString &id, const QString &name);
};

namespace {

QJsonObject legacyRow(
    const QString &kind, const QString &sourceId,
    const QJsonObject &payload)
{
    QJsonObject row;
    row[QStringLiteral("kind")] = kind;
    row[QStringLiteral("source_id")] = sourceId;
    row[QStringLiteral("source_hash")] =
        QString::fromLatin1(QCryptographicHash::hash(
            QJsonDocument(payload).toJson(QJsonDocument::Compact),
            QCryptographicHash::Sha256).toHex());
    row[QStringLiteral("payload")] = payload;
    return row;
}

QJsonObject legacyBatch(
    const QString &kind, const QJsonArray &rows,
    int offset = 0, int limit = 100)
{
    QJsonObject batch;
    const QString sourceHash = QString(64, QLatin1Char('a'));
    batch[QStringLiteral("migration_version")] = 1;
    batch[QStringLiteral("kind")] = kind;
    batch[QStringLiteral("offset")] = offset;
    batch[QStringLiteral("limit")] = limit;
    batch[QStringLiteral("source_path")] =
        QStringLiteral("/home/ceres/.local/share/bolide-fitness/fitness.db");
    batch[QStringLiteral("source_sha256")] = sourceHash;
    batch[QStringLiteral("source_sha256_after")] = sourceHash;
    batch[QStringLiteral("rows")] = rows;
    batch[QStringLiteral("row_count")] = rows.size();
    batch[QStringLiteral("state")] =
        QStringLiteral("prepared_no_transport");
    batch[QStringLiteral("contract_available")] = true;
    const QByteArray canonical =
        QJsonDocument(batch).toJson(QJsonDocument::Compact);
    batch[QStringLiteral("batch_sha256")] =
        QString::fromLatin1(QCryptographicHash::hash(
            canonical,
            QCryptographicHash::Sha256).toHex());
    return batch;
}

QString legacyBatchJson(
    const QString &kind, const QJsonArray &rows,
    int offset = 0, int limit = 100)
{
    return QString::fromUtf8(
        QJsonDocument(legacyBatch(kind, rows, offset, limit))
            .toJson(QJsonDocument::Compact));
}

struct WorkoutChunkFixture {
    QJsonObject manifest;
    QVector<QJsonArray> chunks;
    QJsonObject completePayload;
};

WorkoutChunkFixture workoutChunks(
    const QString &key, const QString &sourceId,
    const QString &sourceHash, const QJsonObject &workout,
    const QJsonArray &metrics, const QJsonArray &samples,
    int chunkSize)
{
    WorkoutChunkFixture fixture;
    QJsonObject manifest;
    manifest[QStringLiteral("schema_version")] = 2;
    manifest[QStringLiteral("operation")] =
        QStringLiteral("manifest");
    manifest[QStringLiteral("idempotency_key")] = key;
    manifest[QStringLiteral("migration_id")] = key;
    manifest[QStringLiteral("legacy_source_id")] = sourceId;
    manifest[QStringLiteral("source_id")] = sourceId;
    manifest[QStringLiteral("source_hash")] = sourceHash;
    manifest[QStringLiteral("workout")] = workout;
    manifest[QStringLiteral("workout_metrics")] = metrics;
    manifest[QStringLiteral("sample_count")] = samples.size();
    QJsonArray chunkHashes;
    for (int offset = 0; offset < samples.size();
         offset += chunkSize) {
        QJsonArray chunk;
        const int end = qMin(offset + chunkSize, samples.size());
        for (int i = offset; i < end; ++i)
            chunk.append(samples.at(i));
        fixture.chunks.append(chunk);
        chunkHashes.append(QString::fromLatin1(
            QCryptographicHash::hash(
                QJsonDocument(chunk).toJson(
                    QJsonDocument::Compact),
                QCryptographicHash::Sha256).toHex()));
    }
    if (fixture.chunks.isEmpty()) {
        fixture.chunks.append(QJsonArray());
        chunkHashes.append(QString::fromLatin1(
            QCryptographicHash::hash(
                QJsonDocument(QJsonArray()).toJson(
                    QJsonDocument::Compact),
                QCryptographicHash::Sha256).toHex()));
    }
    manifest[QStringLiteral("chunk_count")] =
        fixture.chunks.size();
    manifest[QStringLiteral("chunk_sha256")] = chunkHashes;
    QJsonObject complete;
    complete[QStringLiteral("workout")] = workout;
    complete[QStringLiteral("workout_metrics")] = metrics;
    complete[QStringLiteral("samples")] = samples;
    fixture.completePayload = complete;
    manifest[QStringLiteral("total_payload_sha256")] =
        QString::fromLatin1(QCryptographicHash::hash(
            QJsonDocument(complete).toJson(
                QJsonDocument::Compact),
            QCryptographicHash::Sha256).toHex());
    const QByteArray manifestBytes =
        QJsonDocument(manifest).toJson(QJsonDocument::Compact);
    manifest[QStringLiteral("manifest_sha256")] =
        QString::fromLatin1(QCryptographicHash::hash(
            manifestBytes, QCryptographicHash::Sha256).toHex());
    fixture.manifest = manifest;
    return fixture;
}

QJsonObject workoutAppend(
    const QJsonObject &manifest, int index,
    const QJsonArray &samples)
{
    QJsonObject append;
    append[QStringLiteral("schema_version")] = 2;
    append[QStringLiteral("operation")] =
        QStringLiteral("append");
    append[QStringLiteral("idempotency_key")] =
        manifest.value(QStringLiteral("idempotency_key"));
    append[QStringLiteral("migration_id")] =
        manifest.value(QStringLiteral("migration_id"));
    append[QStringLiteral("legacy_source_id")] =
        manifest.value(QStringLiteral("legacy_source_id"));
    append[QStringLiteral("source_id")] =
        manifest.value(QStringLiteral("source_id"));
    append[QStringLiteral("source_hash")] =
        manifest.value(QStringLiteral("source_hash"));
    append[QStringLiteral("manifest_sha256")] =
        manifest.value(QStringLiteral("manifest_sha256"));
    append[QStringLiteral("total_payload_sha256")] =
        manifest.value(QStringLiteral("total_payload_sha256"));
    append[QStringLiteral("chunk_count")] =
        manifest.value(QStringLiteral("chunk_count"));
    append[QStringLiteral("chunk_index")] = index;
    append[QStringLiteral("chunk_sample_count")] =
        samples.size();
    append[QStringLiteral("chunk_sha256")] =
        manifest.value(
            QStringLiteral("chunk_sha256")).toArray().at(index);
    append[QStringLiteral("samples")] = samples;
    return append;
}

} // namespace

void TestDBusInterface::init()
{
    // Point to the source-tree default profiles for testing
    qputenv("POWERD_DEFAULT_PROFILES",
            QByteArray(CMAKE_SOURCE_DIR "/data/default-profiles.json"));

    m_tempDir = new QTemporaryDir();
    QVERIFY(m_tempDir->isValid());

    m_profileManager = new ProfileManager(m_tempDir->path());
    m_batteryMonitor = new BatteryMonitor(m_tempDir->path());
    m_sensorController = new FakeSensorController();
    m_sensorController->available << QStringLiteral("heart_rate")
                                  << QStringLiteral("step_count")
                                  << QStringLiteral("gps")
                                  << QStringLiteral("barometer");
    m_sensorLeases = new SensorLeaseManager(m_sensorController);
    m_healthStore = new HealthStore(
        m_tempDir->path() + QStringLiteral("/health.db"));
    m_healthMonitor = new HealthMonitor(
        m_healthStore, m_sensorController, m_sensorLeases, m_tempDir->path());
    QObject::connect(m_profileManager,
                     &ProfileManager::activeProfileChanged,
                     [this](const QString &id, const QString &) {
        m_healthMonitor->onProfileChanged(
            m_profileManager->profile(id).sensors);
    });
    QObject::connect(m_healthMonitor,
                     &HealthMonitor::effectiveSensorConfigChanged,
                     [this](const SensorConfig &config) {
        m_sensorLeases->applyProfileConfig(config);
    });
    m_profileManager->loadDefaultProfiles();
    m_workoutController = new WorkoutController(
        m_profileManager, nullptr, m_sensorController, m_sensorLeases,
        m_healthMonitor, m_healthStore);

    // DBusInterface is a QDBusAbstractAdaptor — it needs a parent QObject
    // ProfileManager serves as parent via the constructor
    m_interface = new DBusInterface(m_profileManager, m_batteryMonitor,
                                    m_healthMonitor, m_healthStore,
                                    m_sensorLeases, nullptr,
                                    m_workoutController);
}

void TestDBusInterface::cleanup()
{
    // DBusInterface is parented to m_profileManager, so deleting PM deletes it
    delete m_batteryMonitor;
    m_batteryMonitor = nullptr;
    delete m_profileManager;
    m_profileManager = nullptr;
    delete m_workoutController;
    m_workoutController = nullptr;
    delete m_healthMonitor;
    m_healthMonitor = nullptr;
    delete m_healthStore;
    m_healthStore = nullptr;
    delete m_sensorLeases;
    m_sensorLeases = nullptr;
    delete m_sensorController;
    m_sensorController = nullptr;
    delete m_tempDir;
    m_tempDir = nullptr;
    m_interface = nullptr;
}

PowerProfile TestDBusInterface::createTestProfile(const QString &id, const QString &name)
{
    PowerProfile p;
    p.id = id;
    p.name = name;
    p.icon = QStringLiteral("ios-heart");
    p.color = QStringLiteral("#FF0000");
    return p;
}

static QJsonObject completedWorkoutState(
    const QString &sessionId, qint64 startMs,
    const QString &source = QStringLiteral("powerd"))
{
    QJsonObject state;
    state[QStringLiteral("active")] = false;
    state[QStringLiteral("paused")] = false;
    state[QStringLiteral("status")] = QStringLiteral("completed");
    state[QStringLiteral("session_id")] = sessionId;
    state[QStringLiteral("workout_type")] =
        QStringLiteral("outdoor_run");
    state[QStringLiteral("profile_id")] =
        QStringLiteral("health_outdoor");
    state[QStringLiteral("previous_profile_id")] =
        QStringLiteral("week");
    state[QStringLiteral("start_timestamp_ms")] =
        static_cast<double>(startMs);
    state[QStringLiteral("end_timestamp_ms")] =
        static_cast<double>(startMs + 60000);
    state[QStringLiteral("elapsed_ms")] =
        static_cast<double>(60000);
    state[QStringLiteral("elapsed_seconds")] =
        static_cast<double>(60);
    state[QStringLiteral("last_heartbeat")] =
        static_cast<double>(startMs + 60000);
    state[QStringLiteral("updated_at_ms")] =
        static_cast<double>(startMs + 60000);
    state[QStringLiteral("source")] = source;
    state[QStringLiteral("persistence_authoritative")] = true;
    state[QStringLiteral("metrics")] = QJsonObject();
    state[QStringLiteral("faults")] = QJsonObject();
    return state;
}

// ─── GetProfiles Caching ────────────────────────────────────────────────────

void TestDBusInterface::testGetProfilesReturnsJson()
{
    QString json = m_interface->GetProfiles();
    QVERIFY(!json.isEmpty());

    QJsonDocument doc = QJsonDocument::fromJson(json.toUtf8());
    QVERIFY(doc.isArray());
    QCOMPARE(doc.array().size(), 13); // 13 default profiles
    QJsonObject week;
    for (const QJsonValue &value : doc.array()) {
        if (value.toObject().value(QStringLiteral("id")).toString() ==
            QLatin1String("week")) {
            week = value.toObject();
            break;
        }
    }
    QVERIFY(!week.isEmpty());
    const QJsonObject sampling =
        week.value(QStringLiteral("sampling")).toObject();
    QCOMPARE(sampling.value(QStringLiteral("heart_rate"))
                 .toObject()
                 .value(QStringLiteral("mode")).toString(),
             QStringLiteral("ten_minute_burst"));
    QCOMPARE(sampling.value(QStringLiteral("heart_rate"))
                 .toObject()
                 .value(QStringLiteral("interval_minutes")).toInt(),
             10);
    QCOMPARE(sampling.value(QStringLiteral("step_counter"))
                 .toObject()
                 .value(QStringLiteral("interval_minutes")).toInt(),
             10);
    QVERIFY(week.value(QStringLiteral("features"))
                .toObject()
                .value(QStringLiteral("dedicated_step_counter"))
                .toBool());
}

void TestDBusInterface::testGetProfilesCacheHit()
{
    // First call populates cache
    QString first = m_interface->GetProfiles();

    // Second call should return exact same string (from cache)
    QString second = m_interface->GetProfiles();

    QCOMPARE(first, second);
    // Both should be the same pointer-level data if caching works,
    // but we can only compare content
    QVERIFY(!first.isEmpty());
}

void TestDBusInterface::testGetProfilesCacheInvalidation()
{
    QString before = m_interface->GetProfiles();

    // Add a new profile — triggers profilesChanged → cache invalidation
    PowerProfile p = createTestProfile(QStringLiteral("new_one"), QStringLiteral("New Profile"));
    m_profileManager->addProfile(p);

    QString after = m_interface->GetProfiles();

    // After should contain the new profile
    QVERIFY(after.contains(QStringLiteral("new_one")));
    QVERIFY(before != after);
}

void TestDBusInterface::testGetProfilesCacheAfterAdd()
{
    m_interface->GetProfiles(); // warm cache

    QJsonObject pJson;
    pJson["id"] = QStringLiteral("added_via_dbus");
    pJson["name"] = QStringLiteral("Added Via DBus");
    pJson["icon"] = QStringLiteral("ios-add");
    pJson["color"] = QStringLiteral("#00FF00");

    QString result = m_interface->AddProfile(QString::fromUtf8(QJsonDocument(pJson).toJson(QJsonDocument::Compact)));
    QVERIFY(!result.isEmpty());

    // Cache should be invalidated
    QString profiles = m_interface->GetProfiles();
    QVERIFY(profiles.contains(QStringLiteral("added_via_dbus")));
}

void TestDBusInterface::testGetProfilesCacheAfterDelete()
{
    PowerProfile p = createTestProfile(QStringLiteral("deleteme"), QStringLiteral("Delete Me"));
    m_profileManager->addProfile(p);

    m_interface->GetProfiles(); // warm cache

    // Make sure it's not the active profile
    m_profileManager->setActiveProfile(QStringLiteral("smartwatch_indoor"));

    bool ok = m_interface->DeleteProfile(QStringLiteral("deleteme"));
    QVERIFY(ok);

    // Cache should be invalidated
    QString profiles = m_interface->GetProfiles();
    QVERIFY(!profiles.contains(QStringLiteral("deleteme")));
}

// ─── Profile CRUD ───────────────────────────────────────────────────────────

void TestDBusInterface::testGetActiveProfile()
{
    QString active = m_interface->GetActiveProfile();
    QCOMPARE(active, QStringLiteral("week"));
}

void TestDBusInterface::testSetActiveProfile()
{
    bool ok = m_interface->SetActiveProfile(QStringLiteral("health_indoor"));
    QVERIFY(ok);
    QCOMPARE(m_interface->GetActiveProfile(), QStringLiteral("health_indoor"));
}

void TestDBusInterface::testSetActiveProfileInvalid()
{
    bool ok = m_interface->SetActiveProfile(QStringLiteral("nonexistent"));
    QVERIFY(!ok);

    ok = m_interface->SetActiveProfile(QString());
    QVERIFY(!ok);
}

void TestDBusInterface::testGetProfile()
{
    QString json = m_interface->GetProfile(QStringLiteral("smartwatch_indoor"));
    QVERIFY(!json.isEmpty());

    QJsonDocument doc = QJsonDocument::fromJson(json.toUtf8());
    QVERIFY(doc.isObject());
    QCOMPARE(doc.object()["id"].toString(), QStringLiteral("smartwatch_indoor"));
}

void TestDBusInterface::testGetProfileNotFound()
{
    QString json = m_interface->GetProfile(QStringLiteral("nonexistent"));
    QVERIFY(json.isEmpty());

    json = m_interface->GetProfile(QString());
    QVERIFY(json.isEmpty());
}

void TestDBusInterface::testAddProfile()
{
    QJsonObject pJson;
    pJson["id"] = QStringLiteral("dbus_added");
    pJson["name"] = QStringLiteral("DBus Added");
    pJson["icon"] = QStringLiteral("ios-star");
    pJson["color"] = QStringLiteral("#FFFFFF");

    QString result = m_interface->AddProfile(QString::fromUtf8(QJsonDocument(pJson).toJson(QJsonDocument::Compact)));
    QVERIFY(!result.isEmpty());
    QVERIFY(m_profileManager->hasProfile(QStringLiteral("dbus_added")));
}

void TestDBusInterface::testAddProfileInvalid()
{
    // Invalid JSON
    QString result = m_interface->AddProfile(QStringLiteral("not json"));
    QVERIFY(result.isEmpty());

    // Missing required fields
    QJsonObject empty;
    result = m_interface->AddProfile(QString::fromUtf8(QJsonDocument(empty).toJson(QJsonDocument::Compact)));
    QVERIFY(result.isEmpty());
}

void TestDBusInterface::testUpdateProfile()
{
    PowerProfile p = m_profileManager->profile(QStringLiteral("smartwatch_indoor"));
    p.name = QStringLiteral("Smartwatch Indoor Updated");
    p.sampling.heart_rate.mode =
        ProfileSamplingMode::TenMinuteBurst;
    p.sampling.heart_rate.interval_minutes = 10;
    p.sampling.step_counter.interval_minutes = 5;
    p.features.dedicated_step_counter = true;

    bool ok = m_interface->UpdateProfile(QString::fromUtf8(QJsonDocument(p.toJson()).toJson(QJsonDocument::Compact)));
    QVERIFY(ok);

    PowerProfile updated = m_profileManager->profile(QStringLiteral("smartwatch_indoor"));
    QCOMPARE(updated.name, QStringLiteral("Smartwatch Indoor Updated"));
    QCOMPARE(updated.sampling.heart_rate.mode,
             ProfileSamplingMode::TenMinuteBurst);
    QCOMPARE(updated.sampling.heart_rate.interval_minutes, 10);
    QCOMPARE(updated.sampling.step_counter.interval_minutes, 5);
    QVERIFY(updated.features.dedicated_step_counter);
}

void TestDBusInterface::testDeleteProfile()
{
    PowerProfile p = createTestProfile(QStringLiteral("to_delete"), QStringLiteral("To Delete"));
    m_profileManager->addProfile(p);
    m_profileManager->setActiveProfile(QStringLiteral("smartwatch_indoor"));

    bool ok = m_interface->DeleteProfile(QStringLiteral("to_delete"));
    QVERIFY(ok);
    QVERIFY(!m_profileManager->hasProfile(QStringLiteral("to_delete")));
}

void TestDBusInterface::testDeleteBuiltinProfile()
{
    // Builtin profiles cannot be deleted
    bool ok = m_interface->DeleteProfile(QStringLiteral("smartwatch_indoor"));
    QVERIFY(!ok);
    QVERIFY(m_profileManager->hasProfile(QStringLiteral("smartwatch_indoor")));
}

// ─── Battery Telemetry ──────────────────────────────────────────────────────

void TestDBusInterface::testGetBatteryHistory()
{
    // A no-drop detached run still has exact disconnect/interaction/reconnect
    // observations, including connection truth.
    qint64 now = QDateTime::currentSecsSinceEpoch();
    BatteryMonitor::BatteryEntry e1(
        now - 3600, 100, false, "week", false, false, false);
    BatteryMonitor::BatteryEntry e2(
        now - 1800, 100, false, "week", true, false, false);
    BatteryMonitor::BatteryEntry e3(
        now, 100, true, "week", true, false, true);
    m_batteryMonitor->m_history.clear();
    m_batteryMonitor->m_history.append(e1);
    m_batteryMonitor->m_history.append(e2);
    m_batteryMonitor->m_history.append(e3);

    QString json = m_interface->GetBatteryHistory(2);
    QVERIFY(!json.isEmpty());

    QJsonDocument doc = QJsonDocument::fromJson(json.toUtf8());
    QVERIFY(doc.isArray());
    const QJsonArray entries = doc.array();
    QCOMPARE(entries.size(), 3);
    QCOMPARE(entries[0].toObject().value("level").toInt(), 100);
    QCOMPARE(entries[0].toObject().value("charging").toBool(), false);
    QCOMPARE(entries[0].toObject().value("charger_connected").toBool(), false);
    QCOMPARE(entries[1].toObject().value("level").toInt(), 100);
    QCOMPARE(entries[1].toObject().value("charging").toBool(), false);
    QCOMPARE(entries[1].toObject().value("charger_connected").toBool(), false);
    QCOMPARE(entries[1].toObject().value("screen_on").toBool(), true);
    QCOMPARE(entries[1].toObject().value("workout_active").toBool(), false);
    QCOMPARE(entries[2].toObject().value("level").toInt(), 100);
    QCOMPARE(entries[2].toObject().value("charging").toBool(), true);
    QCOMPARE(entries[2].toObject().value("charger_connected").toBool(), true);
    QCOMPARE(entries[2].toObject().value("screen_on").toBool(), true);
    QCOMPARE(entries[2].toObject().value("workout_active").toBool(), false);
}

void TestDBusInterface::testGetBatteryPrediction()
{
    // Add drain data
    qint64 now = QDateTime::currentSecsSinceEpoch();
    m_batteryMonitor->m_level = 50;
    m_batteryMonitor->m_charging = false;
    
    BatteryMonitor::BatteryEntry e1(now - 7200, 70, false, "p", false, false);
    BatteryMonitor::BatteryEntry e2(now - 3600, 60, false, "p", false, false);
    BatteryMonitor::BatteryEntry e3(now, 50, false, "p", false, false);
    m_batteryMonitor->m_history.append(e1);
    m_batteryMonitor->m_history.append(e2);
    m_batteryMonitor->m_history.append(e3);

    QString json = m_interface->GetBatteryPrediction();
    QVERIFY(!json.isEmpty());

    QJsonDocument doc = QJsonDocument::fromJson(json.toUtf8());
    QVERIFY(doc.isObject());
    QVERIFY(doc.object().contains("hours_remaining"));
}

void TestDBusInterface::testGetCurrentState()
{
    QString json = m_interface->GetCurrentState();
    QVERIFY(!json.isEmpty());

    QJsonDocument doc = QJsonDocument::fromJson(json.toUtf8());
    QVERIFY(doc.isObject());

    QJsonObject obj = doc.object();
    // Should contain battery info and active profile
    QVERIFY(obj.contains("battery") || obj.contains("active_profile"));
    QVERIFY(obj.contains("workout_active"));
    QVERIFY(obj.contains("workout_type"));
    QVERIFY(obj.contains("workout"));
}

void TestDBusInterface::testChargerObservation_data()
{
    QTest::addColumn<QString>("name");
    QTest::addColumn<QByteArray>("type");
    QTest::addColumn<bool>("hasPresent");
    QTest::newRow("beluga-usb-present-while-offline")
        << QStringLiteral("usb") << QByteArray("USB") << true;
    QTest::newRow("mains-online-only")
        << QStringLiteral("ac-adapter") << QByteArray("Mains") << false;
}

void TestDBusInterface::testChargerObservation()
{
    QFETCH(QString, name);
    QFETCH(QByteArray, type);
    QFETCH(bool, hasPresent);
    QTemporaryDir fixture;
    QVERIFY(fixture.isValid());
    const QString devPath = QStringLiteral("/devices/platform/test/power_supply/") + name;
    const QString node = fixture.path() + devPath;
    const QString classRoot = fixture.filePath(QStringLiteral("class/power_supply"));
    QVERIFY(QDir().mkpath(node));
    QVERIFY(QDir().mkpath(classRoot));
    QVERIFY(QFile::link(node, classRoot + QLatin1Char('/') + name));
    auto write = [&node](const QString &attr, const QByteArray &value) {
        QFile file(node + QLatin1Char('/') + attr);
        return file.open(QIODevice::WriteOnly) && file.write(value) == value.size();
    };
    QVERIFY(write(QStringLiteral("type"), type));
    QVERIFY(write(QStringLiteral("online"), "0\n"));
    if (hasPresent)
        QVERIFY(write(QStringLiteral("present"), "0\n"));

    BatteryMonitor battery(fixture.path(), classRoot);
    battery.readBatteryLevel();
    DisplayController display(nullptr, nullptr, &battery);
    ProfileManager profiles(fixture.path());
    DBusInterface api(&profiles, &battery, nullptr, nullptr, nullptr,
                      nullptr, nullptr, nullptr, &display);
    const QString legacyDisplay = api.GetDisplayState();
    auto batteryState = [&api]() {
        return QJsonDocument::fromJson(api.GetCurrentState().toUtf8())
            .object().value(QStringLiteral("battery")).toObject();
    };
    const QJsonObject legacyBattery = batteryState();
    QVERIFY(!legacyBattery.contains(QStringLiteral("charger_observer")));
    QVERIFY(!legacyBattery.value(QStringLiteral("charger_connected")).toBool());
    QSignalSpy chargerChanges(&battery, &BatteryMonitor::chargerConnectedChanged);
    QSignalSpy displayChanges(&api, &DBusInterface::DisplayStateChanged);

    std::array<int, 2> sockets;
    QVERIFY(::socketpair(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC,
                         0, sockets.data()) == 0);
    QFile sender;
    QVERIFY(sender.open(sockets[1], QIODevice::WriteOnly, QFileDevice::AutoCloseHandle));
    battery.m_chargerObserver = new PowerSupplyObserver(&battery);
    battery.m_chargerObserver->start(battery.m_chargerPaths, fixture.path(), sockets[0]);
    auto observation = [&batteryState]() {
        return batteryState().value(QStringLiteral("charger_observer")).toObject();
    };
    auto supply = [&]() {
        return observation().value(QStringLiteral("supplies")).toObject().value(name).toObject();
    };
    auto send = [&sender](const QByteArray &message) {
        return ::send(sender.handle(), message.constData(), message.size(), 0) == message.size();
    };
    QCOMPARE(observation().value(QStringLiteral("state")).toString(), QStringLiteral("listening"));
    QCOMPARE(supply().value(QStringLiteral("state")).toString(), QStringLiteral("awaiting_event"));
    QVERIFY(!supply().contains(QStringLiteral("charger_connected")));

    const QByteArray header = QByteArrayLiteral("change@") + devPath.toUtf8();
    const QByteArray fields = QByteArrayLiteral("\0SUBSYSTEM=power_supply\0POWER_SUPPLY_ONLINE=");
    QVERIFY(send(header + QByteArrayLiteral("-other") + fields + '1' + '\0'));
    pollfd receiver = {sockets[0], POLLIN, 0};
    QCOMPARE(::poll(&receiver, 1, 0), 0); // The actual socket filter dropped it.

    QByteArray attached = header + fields + (hasPresent ? '0' : '1') + '\0';
    if (hasPresent)
        attached += QByteArrayLiteral("POWER_SUPPLY_PRESENT=1\0");
    QVERIFY(send(attached));
    QTRY_COMPARE(supply().value(QStringLiteral("events")).toInt(), 1);
    QCOMPARE(supply().value(QStringLiteral("state")).toString(), QStringLiteral("observed"));
    QCOMPARE(supply().value(QStringLiteral("charger_connected")), QJsonValue(true));
    QVERIFY(supply().value(QStringLiteral("observed_boottime_ms")).toDouble(-1) >= 0);

    QVERIFY(send(header + fields + QByteArrayLiteral("bad\0")));
    QTRY_COMPARE(supply().value(QStringLiteral("state")).toString(), QStringLiteral("invalid_event"));
    QVERIFY(!supply().contains(QStringLiteral("charger_connected")));

    QByteArray detached = header + fields + '0' + '\0';
    if (hasPresent)
        detached += QByteArrayLiteral("POWER_SUPPLY_PRESENT=0\0");
    detached += QByteArrayLiteral("POWER_SUPPLY_STATUS=Charging\0");
    QVERIFY(send(detached));
    QTRY_COMPARE(supply().value(QStringLiteral("charger_connected")), QJsonValue(false));

    QVERIFY(send(QByteArrayLiteral("remove@") + devPath.toUtf8() + '\0'));
    QTRY_COMPARE(observation().value(QStringLiteral("state")).toString(), QStringLiteral("fault"));
    QCOMPARE(observation().value(QStringLiteral("reason")).toString(),
             QStringLiteral("observed-supply-removed"));
    QVERIFY(!observation().contains(QStringLiteral("supplies")));
    QCOMPARE(chargerChanges.count(), 0);
    QCOMPARE(displayChanges.count(), 0);
    QCOMPARE(api.GetDisplayState(), legacyDisplay);
    QJsonObject finalBattery = batteryState();
    finalBattery.remove(QStringLiteral("charger_observer"));
    QCOMPARE(finalBattery, legacyBattery);

    // The existing telemetry still drives the display payload after observer loss.
    QVERIFY(write(QStringLiteral("online"), "1\n"));
    battery.pollBattery();
    QCOMPARE(chargerChanges.count(), 1);
    QCOMPARE(displayChanges.count(), 1);
    QVERIFY(batteryState().value(QStringLiteral("charger_connected")).toBool());
    QVERIFY(QJsonDocument::fromJson(api.GetDisplayState().toUtf8()).object()
                .value(QStringLiteral("charger_connected")).toBool());
}

void TestDBusInterface::testBatteryObservationRefreshesCanonicalState()
{
    QTemporaryDir fixture;
    QVERIFY(fixture.isValid());
    const QString name = QStringLiteral("battery");
    const QString devPath =
        QStringLiteral("/devices/platform/test/power_supply/") + name;
    const QString node = fixture.path() + devPath;
    const QString classRoot =
        fixture.filePath(QStringLiteral("class/power_supply"));
    QVERIFY(QDir().mkpath(node));
    QVERIFY(QDir().mkpath(classRoot));
    QVERIFY(QFile::link(node, classRoot + QLatin1Char('/') + name));
    auto write = [&node](const QString &attribute,
                         const QByteArray &value) {
        QFile file(node + QLatin1Char('/') + attribute);
        return file.open(QIODevice::WriteOnly | QIODevice::Truncate) &&
            file.write(value) == value.size();
    };
    QVERIFY(write(QStringLiteral("type"), "Battery\n"));
    QVERIFY(write(QStringLiteral("capacity"), "40\n"));
    QVERIFY(write(QStringLiteral("status"), "Discharging\n"));

    BatteryMonitor battery(fixture.path(), classRoot);
    battery.readBatteryLevel();
    QCOMPARE(battery.level(), 40);
    QSignalSpy levels(&battery, &BatteryMonitor::levelChanged);

    std::array<int, 2> sockets;
    QVERIFY(::socketpair(
        AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC,
        0, sockets.data()) == 0);
    QFile sender;
    QVERIFY(sender.open(
        sockets[1], QIODevice::WriteOnly,
        QFileDevice::AutoCloseHandle));
    PowerSupplyObserver observer(&battery);
    connect(
        &observer, &PowerSupplyObserver::supplyChanged,
        &battery, &BatteryMonitor::pollBattery);
    observer.start(
        {}, battery.m_powerSupplyPath, fixture.path(), sockets[0]);
    QCOMPARE(observer.diagnostics().value(QStringLiteral("state")).toString(),
             QStringLiteral("listening"));

    QVERIFY(write(QStringLiteral("capacity"), "39\n"));
    const QByteArray message =
        QByteArrayLiteral("change@") + devPath.toUtf8() +
        QByteArrayLiteral(
            "\0SUBSYSTEM=power_supply\0"
            "POWER_SUPPLY_CAPACITY=39\0"
            "POWER_SUPPLY_STATUS=Discharging\0");
    QVERIFY(::send(
        sender.handle(), message.constData(), message.size(), 0) ==
        message.size());
    QTRY_COMPARE(levels.count(), 1);
    QCOMPARE(battery.level(), 39);
    const QJsonObject supply =
        observer.diagnostics().value(QStringLiteral("supplies"))
            .toObject().value(name).toObject();
    QCOMPARE(supply.value(QStringLiteral("type")).toString(),
             QStringLiteral("battery"));
    QCOMPARE(supply.value(QStringLiteral("state")).toString(),
             QStringLiteral("observed"));
}

void TestDBusInterface::testChargerObserverFallback()
{
    QTemporaryDir fixture;
    QVERIFY(fixture.isValid());
    const QString node = fixture.filePath(QStringLiteral("devices/test/power_supply/ac"));
    QVERIFY(QDir().mkpath(node));
    auto batteryState = [this]() {
        return QJsonDocument::fromJson(m_interface->GetCurrentState().toUtf8())
            .object().value(QStringLiteral("battery")).toObject();
    };
    const QJsonObject legacyBattery = batteryState();
    auto *unsupported = new PowerSupplyObserver(m_batteryMonitor);
    m_batteryMonitor->m_chargerObserver = unsupported;
    unsupported->start({node}, fixture.path(), -1);
    QJsonObject state = batteryState().take(QStringLiteral("charger_observer")).toObject();
    QCOMPARE(state.value(QStringLiteral("state")).toString(), QStringLiteral("unsupported"));
    QCOMPARE(state.value(QStringLiteral("reason")).toString(),
             QStringLiteral("no-online-or-present-supply"));
    QCOMPARE(state.value(QStringLiteral("unobservable_supplies")).toArray(),
             QJsonArray{QStringLiteral("ac")});

    QFile online(node + QStringLiteral("/online"));
    QVERIFY(online.open(QIODevice::WriteOnly));
    online.close();
    QTemporaryFile notASocket;
    QVERIFY(notASocket.open());
    const int fd = ::dup(notASocket.handle());
    QVERIFY(fd >= 0);
    delete unsupported;
    auto *faulted = new PowerSupplyObserver(m_batteryMonitor);
    m_batteryMonitor->m_chargerObserver = faulted;
    faulted->start({node}, fixture.path(), fd);
    QJsonObject finalBattery = batteryState();
    state = finalBattery.take(QStringLiteral("charger_observer")).toObject();
    QCOMPARE(state.value(QStringLiteral("state")).toString(), QStringLiteral("fault"));
    QVERIFY(state.value(QStringLiteral("reason")).toString().startsWith(QLatin1String("uevent-filter:")));
    QCOMPARE(finalBattery, legacyBattery);
}

void TestDBusInterface::testDisplayDbusContract()
{
    QFile xml(QStringLiteral(
        CMAKE_SOURCE_DIR "/src/org.bolideos.powerd.xml"));
    QVERIFY(xml.open(QIODevice::ReadOnly));
    struct Signature {
        QString inputs;
        QString outputs;
    };
    QMap<QString, Signature> methods;
    QMap<QString, QString> signalSignatures;
    QString current;
    bool inMethod = false;
    bool inSignal = false;
    QXmlStreamReader reader(&xml);
    while (!reader.atEnd()) {
        reader.readNext();
        if (reader.isStartElement()) {
            if (reader.name() == QLatin1String("method")) {
                current = reader.attributes().value(
                    QStringLiteral("name")).toString();
                inMethod = true;
                methods[current] = Signature();
            } else if (reader.name() == QLatin1String("signal")) {
                current = reader.attributes().value(
                    QStringLiteral("name")).toString();
                inSignal = true;
                signalSignatures[current].clear();
            } else if (reader.name() == QLatin1String("arg")) {
                const QString direction =
                    reader.attributes().value(
                        QStringLiteral("direction")).toString();
                const QString type =
                    reader.attributes().value(
                        QStringLiteral("type")).toString();
                if (inMethod && direction != QLatin1String("out"))
                    methods[current].inputs += type;
                else if (inMethod)
                    methods[current].outputs += type;
                else if (inSignal)
                    signalSignatures[current] += type;
            }
        } else if (reader.isEndElement()) {
            if (reader.name() == QLatin1String("method"))
                inMethod = false;
            else if (reader.name() == QLatin1String("signal"))
                inSignal = false;
        }
    }
    QVERIFY(!reader.hasError());
    const QMap<QString, QString> expected = {
        {QStringLiteral("GetDisplayState"),
         QStringLiteral("->s")},
        {QStringLiteral("SetDisplayPolicy"),
         QStringLiteral("s->s")},
        {QStringLiteral("RequestDisplayState"),
         QStringLiteral("b->s")},
        {QStringLiteral("AcquireDisplayInputLease"),
         QStringLiteral("si->s")},
        {QStringLiteral("RenewDisplayInputLease"),
         QStringLiteral("si->s")},
        {QStringLiteral("ReleaseDisplayInputLease"),
         QStringLiteral("s->s")},
        {QStringLiteral("AcquireAudioLease"),
         QStringLiteral("si->s")},
        {QStringLiteral("AcquireDetachedAudioLease"),
         QStringLiteral("si->s")},
        {QStringLiteral("RenewAudioLease"),
         QStringLiteral("si->s")},
        {QStringLiteral("ReleaseAudioLease"),
         QStringLiteral("s->s")},
        {QStringLiteral("GetAudioLeaseState"),
         QStringLiteral("->s")},
        {QStringLiteral("AcquireWakeLease"),
         QStringLiteral("si->s")},
        {QStringLiteral("RenewWakeLease"),
         QStringLiteral("si->s")},
        {QStringLiteral("ReleaseWakeLease"),
         QStringLiteral("s->s")},
        {QStringLiteral("GetWakeLeaseState"),
         QStringLiteral("->s")},
        {QStringLiteral("RequestInteractionBoost"),
         QStringLiteral("i->b")},
        {QStringLiteral("ImportLegacyHealthBatch"),
         QStringLiteral("s->s")},
        {QStringLiteral("GetImportedHealthRecord"),
         QStringLiteral("s->s")},
        {QStringLiteral("GetImportedHealthRecords"),
         QStringLiteral("sii->s")},
        {QStringLiteral("GetHealthSummary"),
         QStringLiteral("->s")},
        {QStringLiteral("GetWorkoutSamples"),
         QStringLiteral("sii->s")},
        {QStringLiteral("GetWorkoutSummary"),
         QStringLiteral("s->s")},
        {QStringLiteral("GetBandSchedule"),
         QStringLiteral("->s")},
        {QStringLiteral("SetBandSchedule"),
         QStringLiteral("s->b")},
        {QStringLiteral("EnterBand"),
         QStringLiteral("s->s")},
        {QStringLiteral("CancelBand"),
         QStringLiteral("->b")},
        {QStringLiteral("GetButtons"),
         QStringLiteral("->s")},
        {QStringLiteral("SetButtonAction"),
         QStringLiteral("is->b")},
        {QStringLiteral("GetHeartRateStrap"),
         QStringLiteral("->s")},
        {QStringLiteral("SetHeartRateStrap"),
         QStringLiteral("ss->b")},
        {QStringLiteral("CheckHeartRateStrap"),
         QStringLiteral("->b")}};
    for (auto it = expected.constBegin();
         it != expected.constEnd(); ++it) {
        QVERIFY(methods.contains(it.key()));
        QCOMPARE(methods.value(it.key()).inputs +
                     QStringLiteral("->") +
                     methods.value(it.key()).outputs,
                 it.value());
    }
    QCOMPARE(signalSignatures.value(
        QStringLiteral("DisplayStateChanged")),
        QStringLiteral("s"));
    QVERIFY(signalSignatures.contains(
        QStringLiteral("BandScheduleChanged")));
    QCOMPARE(signalSignatures.value(
        QStringLiteral("BandScheduleChanged")),
        QString());
    QVERIFY(signalSignatures.contains(
        QStringLiteral("HeartRateStrapChanged")));
    QCOMPARE(signalSignatures.value(
        QStringLiteral("ButtonPressed")),
        QStringLiteral("isb"));
}

void TestDBusInterface::testGetHealthSummary()
{
    QVERIFY(m_healthStore->open());
    const qint64 now =
        QDateTime::currentMSecsSinceEpoch();
    QVector<HealthStore::Sample> samples;

    HealthStore::Sample yesterday;
    yesterday.ts = now - 25 * 60 * 60 * 1000LL;
    yesterday.metric = QStringLiteral("steps");
    yesterday.value = 999;
    yesterday.quality = 0;
    yesterday.source = QStringLiteral("sensorfw");
    samples.append(yesterday);

    HealthStore::Sample steps;
    steps.ts = now - 5 * 60 * 1000LL;
    steps.metric = QStringLiteral("steps");
    steps.value = 420;
    steps.quality = 0;
    steps.source = QStringLiteral("sensorfw");
    steps.sourceTs = steps.ts;
    samples.append(steps);

    HealthStore::Sample latestSteps = steps;
    latestSteps.ts = now - 60000;
    latestSteps.value = 37;
    latestSteps.sourceTs = latestSteps.ts;
    samples.append(latestSteps);

    HealthStore::Sample hr;
    hr.ts = now - 2 * 60 * 1000LL;
    hr.metric = QStringLiteral("hr");
    hr.value = 71;
    hr.quality = 0;
    hr.source = QStringLiteral("sensorfw");
    hr.sourceTs = hr.ts;
    samples.append(hr);

    HealthStore::Sample staleHr = hr;
    staleHr.ts = now - 60 * 60 * 1000LL;
    staleHr.value = 63;
    staleHr.sourceTs = staleHr.ts;
    samples.append(staleHr);
    QVERIFY(m_healthStore->writeSamples(samples));

    const QJsonObject sleepPayload{
        {QStringLiteral("duration_minutes"), 458},
        {QStringLiteral("deep_minutes"), 88},
        {QStringLiteral("light_minutes"), 244},
        {QStringLiteral("rem_minutes"), 104},
        {QStringLiteral("awake_minutes"), 22},
        {QStringLiteral("quality_score"), 82.5},
        {QStringLiteral("start_time"), (now / 1000) - 8 * 3600},
        {QStringLiteral("end_time"), now / 1000}};
    const QJsonObject sleepReply =
        QJsonDocument::fromJson(
            m_interface->ImportLegacyHealthBatch(
                legacyBatchJson(
                    QStringLiteral("sleep_session"),
                    QJsonArray{
                        legacyRow(
                            QStringLiteral("sleep_session"),
                            QStringLiteral("summary-sleep"),
                            sleepPayload)}))
                .toUtf8()).object();
    QVERIFY(sleepReply.value(
        QStringLiteral("accepted")).toBool());

    m_healthStore->close();
    const QJsonObject summary =
        QJsonDocument::fromJson(
            m_interface->GetHealthSummary().toUtf8())
            .object();
    QCOMPARE(summary.value(
        QStringLiteral("version")).toInt(), 1);
    const QJsonObject stepsSummary =
        summary.value(
            QStringLiteral("steps")).toObject();
    QVERIFY(stepsSummary.value(
        QStringLiteral("available")).toBool());
    QCOMPARE(stepsSummary.value(
        QStringLiteral("total")).toInt(), 457);
    QCOMPARE(stepsSummary.value(
        QStringLiteral("sample_count")).toInt(), 2);
    const QJsonObject hrSummary =
        summary.value(
            QStringLiteral("heart_rate")).toObject();
    QVERIFY(hrSummary.value(
        QStringLiteral("available")).toBool());
    QCOMPARE(hrSummary.value(
        QStringLiteral("bpm")).toInt(), 71);
    const QJsonObject activitySummary =
        summary.value(
            QStringLiteral("activity")).toObject();
    QVERIFY(activitySummary.value(
        QStringLiteral("available")).toBool());
    QCOMPARE(activitySummary.value(
        QStringLiteral("recent_steps")).toInt(), 457);
    const QJsonObject sleepSummary =
        summary.value(
            QStringLiteral("sleep")).toObject();
    QVERIFY(sleepSummary.value(
        QStringLiteral("available")).toBool());
    QCOMPARE(sleepSummary.value(
        QStringLiteral("duration_minutes")).toInt(), 458);
    QCOMPARE(sleepSummary.value(
        QStringLiteral("deep_minutes")).toInt(), 88);
    QCOMPARE(sleepSummary.value(
        QStringLiteral("rem_minutes")).toInt(), 104);
}

void TestDBusInterface::
testLegacyHealthBatchPersistsAndReadsAllKinds()
{
    const QMap<QString, QJsonObject> payloads = {
        {QStringLiteral("sleep_session"), QJsonObject{
            {QStringLiteral("id"), 7},
            {QStringLiteral("duration_minutes"), 480}}},
        {QStringLiteral("daily_metric"), QJsonObject{
            {QStringLiteral("date"), QStringLiteral("2026-11-19")},
            {QStringLiteral("metric_id"), QStringLiteral("steps")},
            {QStringLiteral("value"), 12345}}},
        {QStringLiteral("user_profile"), QJsonObject{
            {QStringLiteral("key"), QStringLiteral("steps_goal")},
            {QStringLiteral("value"), QStringLiteral("10000")}}},
        {QStringLiteral("sync_import"), QJsonObject{
            {QStringLiteral("idempotency_key"),
             QStringLiteral("legacy-sync-1")},
            {QStringLiteral("payload_json"),
             QStringLiteral("{\"accepted\":true}")},
            {QStringLiteral("status"), QStringLiteral("pending")}}}};
    int index = 0;
    for (auto it = payloads.constBegin();
         it != payloads.constEnd(); ++it, ++index) {
        const QString sourceId =
            QStringLiteral("fitness-db:%1:%2").arg(it.key()).arg(index);
        const QString batchJson = legacyBatchJson(
            it.key(), QJsonArray{
                legacyRow(it.key(), sourceId, it.value())},
            index, 100);
        const QJsonObject reply = QJsonDocument::fromJson(
            m_interface->ImportLegacyHealthBatch(
                batchJson).toUtf8()).object();
        QVERIFY2(reply.value(
            QStringLiteral("accepted")).toBool(),
            QJsonDocument(reply).toJson(
                QJsonDocument::Compact).constData());
        QVERIFY(reply.value(
            QStringLiteral("persistence_authoritative")).toBool());
        QCOMPARE(reply.value(
            QStringLiteral("copied_count")).toInt(), 1);
        QCOMPARE(reply.value(
            QStringLiteral("next_offset")).toInt(), index + 1);
        const QJsonArray destinations =
            reply.value(QStringLiteral("destinations")).toArray();
        QCOMPARE(destinations.size(), 1);
        const QString destinationId =
            destinations.first().toObject()
                .value(QStringLiteral("destination_id")).toString();

        m_healthStore->close();
        const QJsonObject record = QJsonDocument::fromJson(
            m_interface->GetImportedHealthRecord(
                destinationId).toUtf8()).object();
        QVERIFY(record.value(QStringLiteral("found")).toBool());
        QCOMPARE(record.value(
            QStringLiteral("source_id")).toString(), sourceId);
        QCOMPARE(record.value(
            QStringLiteral("destination_id")).toString(),
            destinationId);
        QCOMPARE(record.value(
            QStringLiteral("payload")).toObject(), it.value());

        const QJsonObject listed = QJsonDocument::fromJson(
            m_interface->GetImportedHealthRecords(
                it.key(), 0, 100).toUtf8()).object();
        QVERIFY(listed.value(QStringLiteral("found")).toBool());
        QCOMPARE(listed.value(
            QStringLiteral("records")).toArray().size(), 1);
        QCOMPARE(listed.value(
            QStringLiteral("next_offset")).toInt(), 1);

        const QJsonObject duplicate = QJsonDocument::fromJson(
            m_interface->ImportLegacyHealthBatch(
                batchJson).toUtf8()).object();
        QVERIFY(duplicate.value(
            QStringLiteral("accepted")).toBool());
        QCOMPARE(duplicate.value(
            QStringLiteral("copied_count")).toInt(), 0);
        QCOMPARE(duplicate.value(
            QStringLiteral("skipped_count")).toInt(), 1);
        QCOMPARE(duplicate.value(
            QStringLiteral("destinations")).toArray().first()
                .toObject().value(QStringLiteral("destination_id"))
                .toString(),
            destinationId);
    }
}

void TestDBusInterface::
testLegacyHealthBatchValidationAndConflict()
{
    const QString kind = QStringLiteral("daily_metric");
    const QJsonObject payload{
        {QStringLiteral("date"), QStringLiteral("2026-11-19")},
        {QStringLiteral("metric_id"), QStringLiteral("steps")},
        {QStringLiteral("value"), 4}};
    const QJsonArray rows{
        legacyRow(
            kind, QStringLiteral("fitness-db:daily:steps:4"),
            payload)};
    QJsonObject invalidVersion = legacyBatch(kind, rows);
    invalidVersion[QStringLiteral("migration_version")] = 2;
    QJsonObject versionReply = QJsonDocument::fromJson(
        m_interface->ImportLegacyHealthBatch(
            QString::fromUtf8(QJsonDocument(invalidVersion)
                .toJson(QJsonDocument::Compact))).toUtf8()).object();
    QVERIFY(!versionReply.value(
        QStringLiteral("accepted")).toBool());
    QCOMPARE(versionReply.value(
        QStringLiteral("retryable")).toBool(), false);

    QJsonObject wrongHash = legacyBatch(kind, rows);
    wrongHash[QStringLiteral("batch_sha256")] =
        QString(64, QLatin1Char('f'));
    QJsonObject hashReply = QJsonDocument::fromJson(
        m_interface->ImportLegacyHealthBatch(
            QString::fromUtf8(QJsonDocument(wrongHash)
                .toJson(QJsonDocument::Compact))).toUtf8()).object();
    QVERIFY(!hashReply.value(
        QStringLiteral("accepted")).toBool());
    QVERIFY(hashReply.value(
        QStringLiteral("error")).toString()
            .contains(QStringLiteral("batch_sha256")));

    const QString oversize(
        1024 * 1024 + 1, QLatin1Char(' '));
    QVERIFY(!QJsonDocument::fromJson(
        m_interface->ImportLegacyHealthBatch(
            oversize).toUtf8()).object()
                .value(QStringLiteral("accepted")).toBool());

    QJsonArray tooManyRows;
    for (int i = 0; i < 101; ++i) {
        tooManyRows.append(legacyRow(
            kind, QStringLiteral("too-many-%1").arg(i),
            QJsonObject{
                {QStringLiteral("id"), i}}));
    }
    QVERIFY(!QJsonDocument::fromJson(
        m_interface->ImportLegacyHealthBatch(
            legacyBatchJson(kind, tooManyRows)).toUtf8())
            .object().value(QStringLiteral("accepted")).toBool());

    const QString originalJson = legacyBatchJson(kind, rows);
    const QJsonObject original = QJsonDocument::fromJson(
        m_interface->ImportLegacyHealthBatch(
            originalJson).toUtf8()).object();
    QVERIFY2(original.value(
        QStringLiteral("accepted")).toBool(),
        QJsonDocument(original).toJson(
            QJsonDocument::Compact).constData());
    const QString destinationId = original.value(
        QStringLiteral("destinations")).toArray().first()
            .toObject().value(
                QStringLiteral("destination_id")).toString();

    QJsonObject changedPayload = payload;
    changedPayload[QStringLiteral("value")] = 5;
    const QJsonObject changedReply = QJsonDocument::fromJson(
        m_interface->ImportLegacyHealthBatch(
            legacyBatchJson(
                kind, QJsonArray{legacyRow(
                    kind,
                    QStringLiteral("fitness-db:daily:steps:4"),
                    changedPayload)})).toUtf8()).object();
    QVERIFY(!changedReply.value(
        QStringLiteral("accepted")).toBool());
    QVERIFY(changedReply.value(
        QStringLiteral("error")).toString()
            .contains(QStringLiteral("conflict")));
    const QJsonObject unchanged =
        QJsonDocument::fromJson(
            m_interface->GetImportedHealthRecord(
                destinationId).toUtf8()).object();
    QCOMPARE(unchanged.value(
        QStringLiteral("payload")).toObject(), payload);

    const QJsonObject duplicateRowsReply = QJsonDocument::fromJson(
        m_interface->ImportLegacyHealthBatch(
            legacyBatchJson(
                kind, QJsonArray{rows.first(), rows.first()}))
            .toUtf8()).object();
    QVERIFY(!duplicateRowsReply.value(
        QStringLiteral("accepted")).toBool());
}

void TestDBusInterface::
testLegacyHealthBatchRollsBackPartialFailure()
{
    QVERIFY(m_healthStore->open());
    QVERIFY(m_healthStore->exec(
        "CREATE TRIGGER fail_legacy_second "
        "BEFORE INSERT ON legacy_health_imports "
        "WHEN NEW.source_id='fitness-db:daily:fail' "
        "BEGIN SELECT RAISE(ABORT,'injected legacy import failure'); END"));
    const QString kind = QStringLiteral("daily_metric");
    const QJsonArray rows{
        legacyRow(
            kind, QStringLiteral("fitness-db:daily:first"),
            QJsonObject{
                {QStringLiteral("id"), 1},
                {QStringLiteral("metric_id"),
                 QStringLiteral("steps")}}),
        legacyRow(
            kind, QStringLiteral("fitness-db:daily:fail"),
            QJsonObject{
                {QStringLiteral("id"), 2},
                {QStringLiteral("metric_id"),
                 QStringLiteral("distance")}})};
    const QJsonObject reply = QJsonDocument::fromJson(
        m_interface->ImportLegacyHealthBatch(
            legacyBatchJson(kind, rows)).toUtf8()).object();
    QVERIFY(!reply.value(QStringLiteral("accepted")).toBool());
    QVERIFY(reply.value(QStringLiteral("retryable")).toBool());
    QCOMPARE(reply.value(
        QStringLiteral("copied_count")).toInt(), 0);
    const QJsonObject records =
        QJsonDocument::fromJson(
            m_interface->GetImportedHealthRecords(
                kind, 0, 10).toUtf8()).object();
    QCOMPARE(records.value(
        QStringLiteral("records")).toArray().size(), 0);
    QVERIFY(m_healthStore->exec(
        "DROP TRIGGER fail_legacy_second"));

    QVERIFY(m_healthStore->exec(
        "CREATE TRIGGER corrupt_legacy_after_insert "
        "AFTER INSERT ON legacy_health_imports "
        "BEGIN UPDATE legacy_health_imports "
        "SET source_path='corrupt' "
        "WHERE destination_id=NEW.destination_id; END"));
    const QJsonObject corrupt = QJsonDocument::fromJson(
        m_interface->ImportLegacyHealthBatch(
            legacyBatchJson(
                kind, QJsonArray{legacyRow(
                    kind, QStringLiteral("fitness-db:daily:corrupt"),
                    QJsonObject{
                        {QStringLiteral("id"), 9}})}))
            .toUtf8()).object();
    QVERIFY(!corrupt.value(QStringLiteral("accepted")).toBool());
    QVERIFY(corrupt.value(
        QStringLiteral("error")).toString()
            .contains(QStringLiteral("readback")));
    QCOMPARE(QJsonDocument::fromJson(
        m_interface->GetImportedHealthRecords(
            kind, 0, 10).toUtf8()).object()
                .value(QStringLiteral("records")).toArray().size(), 0);
    QVERIFY(m_healthStore->exec(
        "DROP TRIGGER corrupt_legacy_after_insert"));
}

void TestDBusInterface::
testLegacyHealthReadBoundsAndXmlContract()
{
    const QString kind = QStringLiteral("sync_import");
    QVERIFY(QJsonDocument::fromJson(
        m_interface->ImportLegacyHealthBatch(
            legacyBatchJson(
                kind, QJsonArray{legacyRow(
                    kind, QStringLiteral("fitness-db:sync:1"),
                    QJsonObject{{QStringLiteral("id"), 1}})},
                7, 100)).toUtf8()).object()
                    .value(QStringLiteral("accepted")).toBool());
    const QJsonObject listed = QJsonDocument::fromJson(
        m_interface->GetImportedHealthRecords(
            kind, -9, 1000).toUtf8()).object();
    QVERIFY(listed.value(QStringLiteral("found")).toBool());
    QCOMPARE(listed.value(QStringLiteral("offset")).toInt(), 0);
    QCOMPARE(listed.value(QStringLiteral("limit")).toInt(), 500);
    QCOMPARE(listed.value(QStringLiteral("next_offset")).toInt(), 1);
}

void TestDBusInterface::
testChunkedWorkoutMigrationPreservesCompleteAuthority()
{
    const QString sourceId =
        QStringLiteral("fitness-db:workout:1200");
    const QString sourceHash =
        QString(64, QLatin1Char('b'));
    const QString migrationId =
        QStringLiteral("legacy-v1-") + sourceHash;
    QJsonObject workout{
        {QStringLiteral("type"), QStringLiteral("hike")},
        {QStringLiteral("startTime"), 1700000000},
        {QStringLiteral("duration"), 7200},
        {QStringLiteral("distance"), 18000.5},
        {QStringLiteral("legacy_source_id"), sourceId},
        {QStringLiteral("source_id"), sourceId},
        {QStringLiteral("source_hash"), sourceHash},
        {QStringLiteral("metadata"), QJsonObject{
            {QStringLiteral("source_note"),
             QStringLiteral("complete legacy metadata")},
            {QStringLiteral("custom"), QJsonObject{
                {QStringLiteral("weather"), QStringLiteral("rain")}}}}}};
    const QJsonArray metrics{
        QJsonObject{
            {QStringLiteral("metric_id"), QStringLiteral("hill_score")},
            {QStringLiteral("value"), 42},
            {QStringLiteral("metadata"), QJsonObject{
                {QStringLiteral("grade"), QStringLiteral("A")}}}},
        QJsonObject{
            {QStringLiteral("metric_id"), QStringLiteral("cadence")},
            {QStringLiteral("value"), 77}}};
    QJsonArray samples;
    for (int i = 0; i < 1200; ++i) {
        samples.append(QJsonObject{
            {QStringLiteral("timestamp"), 1700000000000.0 + i * 1000},
            {QStringLiteral("heartRate"), 110 + (i % 20)},
            {QStringLiteral("source_index"), i}});
    }
    samples.insert(0, QJsonObject{
        {QStringLiteral("timestamp"), 1699999999000.0},
        {QStringLiteral("sensor"), QStringLiteral("gps")},
        {QStringLiteral("blob"), QString(150 * 1024,
                                          QLatin1Char('x'))}});
    samples.insert(600, QJsonObject{
        {QStringLiteral("timestamp"), 1700000600000.0},
        {QStringLiteral("sensor"), QStringLiteral("gps")},
        {QStringLiteral("blob"), QString(150 * 1024,
                                          QLatin1Char('y'))}});
    const WorkoutChunkFixture fixture = workoutChunks(
        migrationId, sourceId, sourceHash, workout, metrics,
        samples, 300);
    QJsonObject manifestReply =
        QJsonDocument::fromJson(
            m_interface->ImportWorkout(
                QString::fromUtf8(QJsonDocument(
                    fixture.manifest).toJson(
                        QJsonDocument::Compact)))
                .toUtf8()).object();
    QVERIFY2(manifestReply.value(
        QStringLiteral("accepted")).toBool(),
        QJsonDocument(manifestReply).toJson(
            QJsonDocument::Compact).constData());
    QCOMPARE(manifestReply.value(
        QStringLiteral("persistence_authoritative")).toBool(),
        false);
    QCOMPARE(manifestReply.value(
        QStringLiteral("status")).toString(),
        QStringLiteral("manifested"));
    QCOMPARE(manifestReply.value(
        QStringLiteral("source_id")).toString(), sourceId);
    QCOMPARE(manifestReply.value(
        QStringLiteral("source_hash")).toString(), sourceHash);
    const QJsonObject duplicateManifest =
        QJsonDocument::fromJson(
            m_interface->ImportWorkout(
                QString::fromUtf8(QJsonDocument(
                    fixture.manifest).toJson(
                        QJsonDocument::Compact)))
                .toUtf8()).object();
    QCOMPARE(duplicateManifest.value(
        QStringLiteral("status")).toString(),
        QStringLiteral("duplicate_manifest"));
    QCOMPARE(duplicateManifest.value(
        QStringLiteral("manifest_sha256")).toString(),
        fixture.manifest.value(
            QStringLiteral("manifest_sha256")).toString());

    QJsonObject appendReply;
    for (int i = 0; i < fixture.chunks.size(); ++i) {
        const QString appendJson =
            QString::fromUtf8(QJsonDocument(
                workoutAppend(
                    fixture.manifest, i, fixture.chunks.at(i)))
                    .toJson(QJsonDocument::Compact));
        QVERIFY(appendJson.toUtf8().size() <= 256 * 1024);
        appendReply = QJsonDocument::fromJson(
            m_interface->ImportWorkout(
                appendJson).toUtf8()).object();
        QVERIFY2(appendReply.value(
            QStringLiteral("accepted")).toBool(),
            QJsonDocument(appendReply).toJson(
                QJsonDocument::Compact).constData());
        if (i == 0) {
            const QJsonObject duplicateChunk =
                QJsonDocument::fromJson(
                    m_interface->ImportWorkout(
                        appendJson).toUtf8()).object();
            QCOMPARE(duplicateChunk.value(
                QStringLiteral("status")).toString(),
                QStringLiteral("duplicate_chunk"));
            QCOMPARE(duplicateChunk.value(
                QStringLiteral("appended_chunk_count")).toInt(),
                1);
        }
    }
    QVERIFY(appendReply.value(
        QStringLiteral("persistence_authoritative")).toBool());
    QCOMPARE(appendReply.value(
        QStringLiteral("status")).toString(),
        QStringLiteral("committed"));
    QCOMPARE(appendReply.value(
        QStringLiteral("appended_chunk_count")).toInt(),
        fixture.chunks.size());
    QCOMPARE(appendReply.value(
        QStringLiteral("appended_sample_count")).toInt(),
        samples.size());
    const QString sessionId =
        appendReply.value(
            QStringLiteral("session_id")).toString();
    QVERIFY(!sessionId.isEmpty());
    const QJsonObject duplicateCommitted =
        QJsonDocument::fromJson(
            m_interface->ImportWorkout(
                QString::fromUtf8(QJsonDocument(
                    workoutAppend(
                        fixture.manifest,
                        fixture.chunks.size() - 1,
                        fixture.chunks.last()))
                    .toJson(QJsonDocument::Compact)))
                .toUtf8()).object();
    QCOMPARE(duplicateCommitted.value(
        QStringLiteral("status")).toString(),
        QStringLiteral("committed"));
    QVERIFY(duplicateCommitted.value(
        QStringLiteral("persistence_authoritative")).toBool());
    QCOMPARE(duplicateCommitted.value(
        QStringLiteral("session_id")).toString(), sessionId);

    const QJsonObject detail =
        QJsonDocument::fromJson(
            m_interface->GetWorkout(sessionId).toUtf8()).object();
    QVERIFY(detail.value(QStringLiteral("found")).toBool());
    QVERIFY(detail.value(QStringLiteral("truncated")).toBool());
    QJsonArray firstPage;
    for (int i = 0; i < qMin(500, samples.size()); ++i)
        firstPage.append(QJsonObject{
            {QStringLiteral("metadata"), samples.at(i).toObject()}});
    const QJsonArray detailRaw =
        detail.value(QStringLiteral("samples"))
            .toObject().value(QStringLiteral("raw")).toArray();
    QCOMPARE(detailRaw.size(), firstPage.size());
    for (int i = 0; i < detailRaw.size(); ++i) {
        QCOMPARE(detailRaw.at(i).toObject()
                     .value(QStringLiteral("metadata"))
                     .toObject(),
                 firstPage.at(i).toObject()
                     .value(QStringLiteral("metadata"))
                     .toObject());
    }
    const QJsonObject committed =
        detail.value(QStringLiteral("workout")).toObject();
    QCOMPARE(committed.value(
        QStringLiteral("legacy_source_id")).toString(), sourceId);
    QCOMPARE(committed.value(
        QStringLiteral("source_id")).toString(), sourceId);
    QCOMPARE(committed.value(
        QStringLiteral("source_hash")).toString(), sourceHash);
    QCOMPARE(committed.value(
        QStringLiteral("idempotency_key")).toString(), migrationId);
    QCOMPARE(committed.value(
        QStringLiteral("migration_id")).toString(), migrationId);
    QCOMPARE(committed.value(
        QStringLiteral("manifest_sha256")).toString(),
        fixture.manifest.value(
            QStringLiteral("manifest_sha256")).toString());
    QCOMPARE(committed.value(
        QStringLiteral("total_payload_sha256")).toString(),
        fixture.manifest.value(
            QStringLiteral("total_payload_sha256")).toString());
    QCOMPARE(committed.value(
        QStringLiteral("workout_metrics")).toArray(), metrics);
    QCOMPARE(committed.value(
        QStringLiteral("workout_payload")).toObject(),
        workout);
    QCOMPARE(committed.value(
        QStringLiteral("metadata")).toObject(),
        workout.value(QStringLiteral("metadata")).toObject());
    QCOMPARE(committed.value(
        QStringLiteral("sample_count")).toInt(), samples.size());
    QCOMPARE(committed.value(
        QStringLiteral("chunk_sha256")).toArray(),
        fixture.manifest.value(
            QStringLiteral("chunk_sha256")).toArray());

    QJsonArray pagedSamples;
    int offset = 0;
    while (true) {
        const QJsonObject page =
            QJsonDocument::fromJson(
                m_interface->GetWorkoutSamples(
                    sessionId, offset, 500).toUtf8()).object();
        QVERIFY(page.value(QStringLiteral("found")).toBool());
        QCOMPARE(page.value(
            QStringLiteral("legacy_source_id")).toString(),
            sourceId);
        QCOMPARE(page.value(
            QStringLiteral("source_id")).toString(), sourceId);
        QCOMPARE(page.value(
            QStringLiteral("source_hash")).toString(), sourceHash);
        QCOMPARE(page.value(
            QStringLiteral("manifest_sha256")).toString(),
            fixture.manifest.value(
                QStringLiteral("manifest_sha256")).toString());
        QCOMPARE(page.value(
            QStringLiteral("workout_metrics_count")).toInt(),
            metrics.size());
        const QJsonArray values =
            page.value(QStringLiteral("samples")).toArray();
        for (const QJsonValue &value : values)
            pagedSamples.append(value);
        offset = page.value(QStringLiteral("next_offset")).toInt();
        if (!page.value(QStringLiteral("truncated")).toBool())
            break;
    }
    QCOMPARE(pagedSamples, samples);
    const QJsonObject boundedPage =
        QJsonDocument::fromJson(
            m_interface->GetWorkoutSamples(
                sessionId, 0, 10000).toUtf8()).object();
    QCOMPARE(boundedPage.value(
        QStringLiteral("limit")).toInt(), 500);

    const QJsonArray recent =
        QJsonDocument::fromJson(
            m_interface->GetRecentWorkouts(20).toUtf8()).array();
    QVERIFY(recent.size() >= 1);

    QJsonObject oneShot;
    oneShot[QStringLiteral("schema_version")] = 1;
    oneShot[QStringLiteral("idempotency_key")] =
        QStringLiteral("oversized-one-shot");
    oneShot[QStringLiteral("workout")] = workout;
    oneShot[QStringLiteral("workout_metrics")] = metrics;
    oneShot[QStringLiteral("samples")] = samples;
    const QString oneShotJson =
        QString::fromUtf8(QJsonDocument(oneShot)
            .toJson(QJsonDocument::Compact));
    QVERIFY(oneShotJson.toUtf8().size() > 256 * 1024);
    QVERIFY(!QJsonDocument::fromJson(
        m_interface->ImportWorkout(
            oneShotJson).toUtf8()).object()
                .value(QStringLiteral("accepted")).toBool());
}

void TestDBusInterface::
testChunkedWorkoutConflictAndReadbackRollback()
{
    const QString sourceId =
        QStringLiteral("fitness-db:workout:rollback");
    const QString sourceHash =
        QString(64, QLatin1Char('c'));
    const QString migrationId =
        QStringLiteral("legacy-v1-") + sourceHash;
    const QJsonObject workout{
        {QStringLiteral("type"), QStringLiteral("run")},
        {QStringLiteral("startTime"), 1700001000},
        {QStringLiteral("duration"), 10},
        {QStringLiteral("legacy_source_id"), sourceId},
        {QStringLiteral("source_id"), sourceId},
        {QStringLiteral("source_hash"), sourceHash}};
    const QJsonArray metrics{
        QJsonObject{
            {QStringLiteral("metric_id"),
             QStringLiteral("training_load")},
            {QStringLiteral("value"), 9}}};
    const QJsonArray samples{
        QJsonObject{
            {QStringLiteral("timestamp"), 1700001000000.0},
            {QStringLiteral("heartRate"), 120}},
        QJsonObject{
            {QStringLiteral("timestamp"), 1700001001000.0},
            {QStringLiteral("heartRate"), 121}}};
    WorkoutChunkFixture fixture = workoutChunks(
        migrationId, sourceId, sourceHash,
        workout, metrics, samples, 1);
    QJsonObject wrongManifestHash = fixture.manifest;
    wrongManifestHash[QStringLiteral("manifest_sha256")] =
        QString(64, QLatin1Char('f'));
    QVERIFY(!QJsonDocument::fromJson(
        m_interface->ImportWorkout(
            QString::fromUtf8(QJsonDocument(wrongManifestHash)
                .toJson(QJsonDocument::Compact)))
            .toUtf8()).object()
                .value(QStringLiteral("accepted")).toBool());

    const QString wrongTotalSource =
        QStringLiteral("fitness-db:workout:wrong-total");
    const QString wrongTotalHash =
        QString(64, QLatin1Char('e'));
    QJsonObject wrongTotalWorkout = workout;
    wrongTotalWorkout[QStringLiteral("legacy_source_id")] =
        wrongTotalSource;
    wrongTotalWorkout[QStringLiteral("source_id")] =
        wrongTotalSource;
    wrongTotalWorkout[QStringLiteral("source_hash")] =
        wrongTotalHash;
    WorkoutChunkFixture wrongTotal = workoutChunks(
        QStringLiteral("legacy-v1-") + wrongTotalHash,
        wrongTotalSource, wrongTotalHash, wrongTotalWorkout, metrics,
        samples, 1);
    wrongTotal.manifest[
        QStringLiteral("total_payload_sha256")] =
            QString(64, QLatin1Char('a'));
    wrongTotal.manifest.remove(
        QStringLiteral("manifest_sha256"));
    const QByteArray wrongTotalBytes =
        QJsonDocument(wrongTotal.manifest).toJson(
            QJsonDocument::Compact);
    wrongTotal.manifest[QStringLiteral("manifest_sha256")] =
        QString::fromLatin1(QCryptographicHash::hash(
            wrongTotalBytes, QCryptographicHash::Sha256).toHex());
    QVERIFY(QJsonDocument::fromJson(
        m_interface->ImportWorkout(
            QString::fromUtf8(QJsonDocument(wrongTotal.manifest)
                .toJson(QJsonDocument::Compact)))
            .toUtf8()).object()
                .value(QStringLiteral("accepted")).toBool());
    QJsonObject wrongTotalReply;
    for (int i = 0; i < wrongTotal.chunks.size(); ++i) {
        wrongTotalReply = QJsonDocument::fromJson(
            m_interface->ImportWorkout(
                QString::fromUtf8(QJsonDocument(
                    workoutAppend(
                        wrongTotal.manifest, i,
                        wrongTotal.chunks.at(i)))
                        .toJson(QJsonDocument::Compact)))
                .toUtf8()).object();
    }
    QVERIFY(!wrongTotalReply.value(
        QStringLiteral("accepted")).toBool());
    QVERIFY(wrongTotalReply.value(
        QStringLiteral("error")).toString()
            .contains(QStringLiteral("total_payload_sha256")));

    QVERIFY(QJsonDocument::fromJson(
        m_interface->ImportWorkout(
            QString::fromUtf8(
                QJsonDocument(fixture.manifest)
                    .toJson(QJsonDocument::Compact)))
            .toUtf8()).object()
                .value(QStringLiteral("accepted")).toBool());
    const QString firstChunk =
        QString::fromUtf8(QJsonDocument(
            workoutAppend(
                fixture.manifest, 0, fixture.chunks.at(0)))
                .toJson(QJsonDocument::Compact));
    QVERIFY(QJsonDocument::fromJson(
        m_interface->ImportWorkout(firstChunk).toUtf8())
            .object().value(QStringLiteral("accepted")).toBool());

    QJsonObject changedAppend =
        workoutAppend(
            fixture.manifest, 0, fixture.chunks.at(0));
    QJsonArray changedSamples = fixture.chunks.at(0);
    QJsonObject changed = changedSamples.first().toObject();
    changed[QStringLiteral("heartRate")] = 130;
    changedSamples.replace(0, changed);
    changedAppend[QStringLiteral("samples")] = changedSamples;
    changedAppend[QStringLiteral("chunk_sha256")] =
        QString::fromLatin1(QCryptographicHash::hash(
            QJsonDocument(changedSamples).toJson(
                QJsonDocument::Compact),
            QCryptographicHash::Sha256).toHex());
    const QJsonObject conflict =
        QJsonDocument::fromJson(
            m_interface->ImportWorkout(
                QString::fromUtf8(QJsonDocument(changedAppend)
                    .toJson(QJsonDocument::Compact)))
                .toUtf8()).object();
    QVERIFY(!conflict.value(
        QStringLiteral("accepted")).toBool());
    QVERIFY(!conflict.value(
        QStringLiteral("retryable")).toBool());

    QVERIFY(m_healthStore->open());
    QVERIFY(m_healthStore->exec(
        "CREATE TRIGGER fail_chunked_workout_sample "
        "BEFORE INSERT ON health_samples "
        "WHEN NEW.metric='workout_import_sample' "
        "BEGIN SELECT RAISE(ABORT,"
        "'injected workout sample failure'); END"));
    const QJsonObject failedCommit =
        QJsonDocument::fromJson(
            m_interface->ImportWorkout(
                QString::fromUtf8(QJsonDocument(
                    workoutAppend(
                        fixture.manifest, 1,
                        fixture.chunks.at(1)))
                        .toJson(QJsonDocument::Compact)))
                .toUtf8()).object();
    QVERIFY(!failedCommit.value(
        QStringLiteral("accepted")).toBool());
    QVERIFY(failedCommit.value(
        QStringLiteral("retryable")).toBool());
    QVERIFY(m_interface->GetRecentWorkouts(10).isEmpty() ||
            QJsonDocument::fromJson(
                m_interface->GetRecentWorkouts(10).toUtf8())
                .array().isEmpty());
    QVERIFY(m_healthStore->exec(
        "DROP TRIGGER fail_chunked_workout_sample"));

    QVERIFY(m_healthStore->exec(
        "CREATE TRIGGER fail_chunked_manifest_commit "
        "BEFORE UPDATE ON workout_import_manifests "
        "WHEN NEW.status='committed' "
        "BEGIN SELECT RAISE(ABORT,"
        "'injected manifest commit failure'); END"));
    const QJsonObject failedManifestCommit =
        QJsonDocument::fromJson(
            m_interface->ImportWorkout(
                QString::fromUtf8(QJsonDocument(
                    workoutAppend(
                        fixture.manifest, 1,
                        fixture.chunks.at(1)))
                        .toJson(QJsonDocument::Compact)))
                .toUtf8()).object();
    QVERIFY(!failedManifestCommit.value(
        QStringLiteral("accepted")).toBool());
    QVERIFY(failedManifestCommit.value(
        QStringLiteral("retryable")).toBool());
    QVERIFY(QJsonDocument::fromJson(
        m_interface->GetRecentWorkouts(10).toUtf8())
            .array().isEmpty());
    QVERIFY(m_healthStore->exec(
        "DROP TRIGGER fail_chunked_manifest_commit"));

    const QJsonObject committed =
        QJsonDocument::fromJson(
            m_interface->ImportWorkout(
                QString::fromUtf8(QJsonDocument(
                    workoutAppend(
                        fixture.manifest, 1,
                        fixture.chunks.at(1)))
                        .toJson(QJsonDocument::Compact)))
                .toUtf8()).object();
    QVERIFY(committed.value(
        QStringLiteral("accepted")).toBool());
    QCOMPARE(committed.value(
        QStringLiteral("status")).toString(),
        QStringLiteral("committed"));
    QCOMPARE(committed.value(
        QStringLiteral("source_id")).toString(), sourceId);
    const QString session =
        committed.value(QStringLiteral("session_id")).toString();
    const QJsonObject page = QJsonDocument::fromJson(
        m_interface->GetWorkoutSamples(
            session, 0, 500).toUtf8()).object();
    QCOMPARE(page.value(QStringLiteral("samples")).toArray(),
             samples);

    QJsonObject parallelCopy;
    parallelCopy[QStringLiteral("schema_version")] = 1;
    parallelCopy[QStringLiteral("idempotency_key")] =
        QStringLiteral("companion-copy");
    parallelCopy[QStringLiteral("legacy_source_id")] = sourceId;
    parallelCopy[QStringLiteral("source_id")] = sourceId;
    parallelCopy[QStringLiteral("source_hash")] = sourceHash;
    parallelCopy[QStringLiteral("workout")] = workout;
    parallelCopy[QStringLiteral("workout_metrics")] = metrics;
    parallelCopy[QStringLiteral("samples")] = samples;
    const QJsonObject deduplicated =
        QJsonDocument::fromJson(
            m_interface->ImportWorkout(
                QString::fromUtf8(QJsonDocument(parallelCopy)
                    .toJson(QJsonDocument::Compact)))
                .toUtf8()).object();
    QVERIFY(deduplicated.value(
        QStringLiteral("accepted")).toBool());
    QCOMPARE(deduplicated.value(
        QStringLiteral("status")).toString(),
        QStringLiteral("duplicate_source"));
    QCOMPARE(deduplicated.value(
        QStringLiteral("session_id")).toString(), session);
    int matchingIdentity = 0;
    for (const QJsonValue &value :
         QJsonDocument::fromJson(
             m_interface->GetRecentWorkouts(20).toUtf8()).array()) {
        if (value.toObject().value(
                QStringLiteral("legacy_source_id")).toString() ==
            sourceId)
            ++matchingIdentity;
    }
    QCOMPARE(matchingIdentity, 1);

    const QString anotherKey =
        QStringLiteral("legacy-v1-other-source-hash");
    QJsonObject duplicateSourceManifest =
        fixture.manifest;
    duplicateSourceManifest[QStringLiteral("idempotency_key")] =
        anotherKey;
    duplicateSourceManifest[QStringLiteral("migration_id")] =
        anotherKey;
    duplicateSourceManifest.remove(
        QStringLiteral("manifest_sha256"));
    const QByteArray duplicateManifestBytes =
        QJsonDocument(duplicateSourceManifest).toJson(
            QJsonDocument::Compact);
    duplicateSourceManifest[QStringLiteral("manifest_sha256")] =
        QString::fromLatin1(QCryptographicHash::hash(
            duplicateManifestBytes,
            QCryptographicHash::Sha256).toHex());
    const QJsonObject sourceConflict =
        QJsonDocument::fromJson(
            m_interface->ImportWorkout(
                QString::fromUtf8(QJsonDocument(
                    duplicateSourceManifest)
                    .toJson(QJsonDocument::Compact)))
                .toUtf8()).object();
    QVERIFY(!sourceConflict.value(
        QStringLiteral("accepted")).toBool());

    QVERIFY(m_healthStore->open());
    sqlite3_stmt *dropState = nullptr;
    QVERIFY(sqlite3_prepare_v2(
        m_healthStore->m_db,
        "DELETE FROM workout_state WHERE session_id=?",
        -1, &dropState, nullptr) == SQLITE_OK);
    const QByteArray sessionBytes = session.toUtf8();
    sqlite3_bind_text(
        dropState, 1, sessionBytes.constData(),
        -1, SQLITE_TRANSIENT);
    QVERIFY(sqlite3_step(dropState) == SQLITE_DONE);
    sqlite3_finalize(dropState);
    const QJsonObject missingAuthority =
        QJsonDocument::fromJson(
            m_interface->ImportWorkout(
                QString::fromUtf8(QJsonDocument(
                    workoutAppend(
                        fixture.manifest, 1,
                        fixture.chunks.at(1)))
                        .toJson(QJsonDocument::Compact)))
                .toUtf8()).object();
    QVERIFY(!missingAuthority.value(
        QStringLiteral("persistence_authoritative")).toBool());
    QVERIFY(!missingAuthority.value(
        QStringLiteral("accepted")).toBool());
}

void TestDBusInterface::testV2AttachesPriorSchema1Authority()
{
    const QString sourceId =
        QStringLiteral("fitness-db:workout:prior-v1");
    const QString sourceHash =
        QString(64, QLatin1Char('d'));
    const QJsonObject workout{
        {QStringLiteral("type"), QStringLiteral("hike")},
        {QStringLiteral("startTime"), 1700003000},
        {QStringLiteral("duration"), 300},
        {QStringLiteral("legacy_source_id"), sourceId},
        {QStringLiteral("source_id"), sourceId},
        {QStringLiteral("source_hash"), sourceHash},
        {QStringLiteral("metadata"), QJsonObject{
            {QStringLiteral("origin"),
             QStringLiteral("schema1")}}}};
    const QJsonArray metrics{
        QJsonObject{
            {QStringLiteral("metric_id"),
             QStringLiteral("training_load")},
            {QStringLiteral("value"), 23},
            {QStringLiteral("metadata"), QJsonObject{
                {QStringLiteral("algorithm"), 1}}}}};
    const QJsonArray samples{
        QJsonObject{
            {QStringLiteral("timestamp"), 1700003000000.0},
            {QStringLiteral("heartRate"), 119}},
        QJsonObject{
            {QStringLiteral("timestamp"), 1700003001000.0},
            {QStringLiteral("heartRate"), 120}}};
    QJsonObject prior;
    prior[QStringLiteral("schema_version")] = 1;
    prior[QStringLiteral("idempotency_key")] =
        QStringLiteral("prior-schema1-key");
    prior[QStringLiteral("source_id")] = sourceId;
    prior[QStringLiteral("source_hash")] = sourceHash;
    prior[QStringLiteral("legacy_source_id")] = sourceId;
    prior[QStringLiteral("workout")] = workout;
    prior[QStringLiteral("workout_metrics")] = metrics;
    prior[QStringLiteral("samples")] = samples;
    const QJsonObject priorReply =
        QJsonDocument::fromJson(
            m_interface->ImportWorkout(
                QString::fromUtf8(QJsonDocument(prior)
                    .toJson(QJsonDocument::Compact)))
                .toUtf8()).object();
    QVERIFY(priorReply.value(
        QStringLiteral("accepted")).toBool());
    const QString priorSession =
        priorReply.value(QStringLiteral("session_id")).toString();

    const QString migrationId =
        QStringLiteral("legacy-v1-") + sourceHash;
    const WorkoutChunkFixture fixture = workoutChunks(
        migrationId, sourceId, sourceHash, workout, metrics,
        samples, 1);
    QVERIFY(QJsonDocument::fromJson(
        m_interface->ImportWorkout(
            QString::fromUtf8(QJsonDocument(fixture.manifest)
                .toJson(QJsonDocument::Compact)))
            .toUtf8()).object()
                .value(QStringLiteral("accepted")).toBool());
    QJsonObject committed;
    for (int i = 0; i < fixture.chunks.size(); ++i) {
        committed = QJsonDocument::fromJson(
            m_interface->ImportWorkout(
                QString::fromUtf8(QJsonDocument(
                    workoutAppend(
                        fixture.manifest, i,
                        fixture.chunks.at(i)))
                        .toJson(QJsonDocument::Compact)))
                .toUtf8()).object();
    }
    QVERIFY2(committed.value(
        QStringLiteral("accepted")).toBool(),
        QJsonDocument(committed).toJson(
            QJsonDocument::Compact).constData());
    QCOMPARE(committed.value(
        QStringLiteral("session_id")).toString(), priorSession);
    const QJsonObject readback =
        QJsonDocument::fromJson(
            m_interface->GetWorkout(
                priorSession).toUtf8()).object();
    const QJsonObject attached =
        readback.value(QStringLiteral("workout")).toObject();
    QCOMPARE(attached.value(
        QStringLiteral("migration_id")).toString(), migrationId);
    QCOMPARE(attached.value(
        QStringLiteral("manifest_sha256")).toString(),
        fixture.manifest.value(
            QStringLiteral("manifest_sha256")).toString());
    QCOMPARE(attached.value(
        QStringLiteral("workout_metrics")).toArray(), metrics);
    QCOMPARE(attached.value(
        QStringLiteral("workout_payload")).toObject(), workout);
    const QJsonObject page =
        QJsonDocument::fromJson(
            m_interface->GetWorkoutSamples(
                priorSession, 0, 500).toUtf8()).object();
    QCOMPARE(page.value(
        QStringLiteral("samples")).toArray(), samples);
}

// ─── Workout Methods ────────────────────────────────────────────────────────

void TestDBusInterface::testStartStopWorkout()
{
    QVERIFY(!m_interface->StartWorkout(QString()));
    QVERIFY(m_interface->StartWorkout(QStringLiteral("outdoor_run")));
    QVERIFY(m_interface->StopWorkout());
}

void TestDBusInterface::testWorkoutStatePauseResume()
{
    QSignalSpy stateSpy(
        m_interface, &DBusInterface::WorkoutStateChanged);
    QVERIFY(m_interface->StartWorkout(QStringLiteral("hike")));
    QJsonObject state = QJsonDocument::fromJson(
        m_interface->GetWorkoutState().toUtf8()).object();
    QVERIFY(state.value(QStringLiteral("active")).toBool());
    QCOMPARE(state.value(QStringLiteral("workout_type")).toString(),
             QStringLiteral("hike"));
    QVERIFY(state.value(QStringLiteral("persistence_authoritative")).toBool());
    const QJsonObject live = QJsonDocument::fromJson(
        m_interface->GetWorkoutLiveState().toUtf8()).object();
    QCOMPARE(live.value(QStringLiteral("session_id")),
             state.value(QStringLiteral("session_id")));
    QVERIFY(live.contains(QStringLiteral("metrics")));
    QVERIFY(state.contains(QStringLiteral("recent_workouts")));
    QVERIFY(!live.contains(QStringLiteral("recent_workouts")));
    QVERIFY(!live.contains(QStringLiteral("samples")));
    const QJsonObject readWhileActive = QJsonDocument::fromJson(
        m_interface->GetWorkout(
            state.value(QStringLiteral("session_id")).toString()).toUtf8())
        .object();
    QVERIFY(readWhileActive.value(QStringLiteral("found")).toBool());
    QVERIFY(readWhileActive.value(QStringLiteral("workout")).toObject()
                .value(QStringLiteral("active")).toBool());
    QVERIFY(m_interface->PauseWorkout());
    QVERIFY(QJsonDocument::fromJson(
        m_interface->GetWorkoutState().toUtf8()).object()
        .value(QStringLiteral("paused")).toBool());
    QVERIFY(m_interface->ResumeWorkout());
    QVERIFY(!QJsonDocument::fromJson(
        m_interface->GetWorkoutState().toUtf8()).object()
        .value(QStringLiteral("paused")).toBool());
    QVERIFY(stateSpy.count() >= 3);
    QVERIFY(m_interface->StopWorkout());
}

void TestDBusInterface::testWorkoutImportIsIdempotentAndPreservesActive()
{
    QVERIFY(m_interface->StartWorkout(QStringLiteral("hike")));
    const QString activeSession = QJsonDocument::fromJson(
        m_interface->GetWorkoutState().toUtf8()).object()
        .value(QStringLiteral("session_id")).toString();

    QJsonObject workout;
    workout[QStringLiteral("type")] = QStringLiteral("outdoor_run");
    workout[QStringLiteral("startTime")] =
        static_cast<double>(QDateTime::currentSecsSinceEpoch() - 120);
    workout[QStringLiteral("duration")] = 120;
    workout[QStringLiteral("distance")] = 250.0;
    workout[QStringLiteral("avgHR")] = 126;
    workout[QStringLiteral("legacy_source_id")] =
        QStringLiteral("fitness-db:workout:v1");
    workout[QStringLiteral("metadata")] = QJsonObject{
        {QStringLiteral("retained"), QStringLiteral("metadata")}};
    QJsonArray samples;
    samples.append(QJsonObject{
        {QStringLiteral("timestamp"), workout.value(QStringLiteral("startTime"))},
        {QStringLiteral("heartRate"), 126},
        {QStringLiteral("latitude"), 48.8},
        {QStringLiteral("longitude"), 2.3},
        {QStringLiteral("speed"), 2.1}
    });
    QJsonObject envelope;
    envelope[QStringLiteral("schema_version")] = 1;
    envelope[QStringLiteral("idempotency_key")] =
        QStringLiteral("companion-test-1");
    envelope[QStringLiteral("workout")] = workout;
    envelope[QStringLiteral("source_id")] =
        QStringLiteral("fitness-db:workout:v1");
    envelope[QStringLiteral("source_hash")] =
        QString(64, QLatin1Char('d'));
    envelope[QStringLiteral("workout_metrics")] = QJsonArray{
        QJsonObject{
            {QStringLiteral("metric_id"),
             QStringLiteral("training_load")},
            {QStringLiteral("value"), 12},
            {QStringLiteral("metadata"), QJsonObject{
                {QStringLiteral("scale"), 100}}}}};
    envelope[QStringLiteral("samples")] = samples;
    const QString payload = QString::fromUtf8(
        QJsonDocument(envelope).toJson(QJsonDocument::Compact));

    const QJsonObject first = QJsonDocument::fromJson(
        m_interface->ImportWorkout(payload).toUtf8()).object();
    QVERIFY(first.value(QStringLiteral("accepted")).toBool());
    QCOMPARE(first.value(QStringLiteral("status")).toString(),
             QStringLiteral("accepted"));
    QVERIFY(first.value(
        QStringLiteral("persistence_authoritative")).toBool());
    QVERIFY(!first.value(QStringLiteral("session_id")).toString().isEmpty());

    const QJsonObject duplicate = QJsonDocument::fromJson(
        m_interface->ImportWorkout(payload).toUtf8()).object();
    QVERIFY(duplicate.value(QStringLiteral("accepted")).toBool());
    QVERIFY(duplicate.value(QStringLiteral("duplicate")).toBool());
    QCOMPARE(duplicate.value(QStringLiteral("status")).toString(),
             QStringLiteral("duplicate"));
    QCOMPARE(duplicate.value(QStringLiteral("session_id")).toString(),
             first.value(QStringLiteral("session_id")).toString());
    workout[QStringLiteral("duration")] = 121;
    envelope[QStringLiteral("workout")] = workout;
    const QJsonObject collision = QJsonDocument::fromJson(
        m_interface->ImportWorkout(QString::fromUtf8(
            QJsonDocument(envelope).toJson(
                QJsonDocument::Compact))).toUtf8()).object();
    QVERIFY(!collision.value(QStringLiteral("accepted")).toBool());
    QVERIFY(!collision.value(QStringLiteral("retryable")).toBool());

    const QJsonObject importedRead = QJsonDocument::fromJson(
        m_interface->GetWorkout(
            first.value(QStringLiteral("session_id")).toString()).toUtf8())
        .object();
    QVERIFY(importedRead.value(QStringLiteral("found")).toBool());
    const QJsonObject importedWorkout =
        importedRead.value(QStringLiteral("workout")).toObject();
    QCOMPARE(importedWorkout.value(
        QStringLiteral("session_id")).toString(),
        first.value(QStringLiteral("session_id")).toString());
    QVERIFY(importedWorkout.value(QStringLiteral("imported")).toBool());
    QCOMPARE(importedWorkout.value(
        QStringLiteral("legacy_source_id")).toString(),
        QStringLiteral("fitness-db:workout:v1"));
    QCOMPARE(importedWorkout.value(
        QStringLiteral("metadata")).toObject(),
        workout.value(QStringLiteral("metadata")).toObject());
    QCOMPARE(importedWorkout.value(
        QStringLiteral("workout_metrics")).toArray(),
        envelope.value(QStringLiteral("workout_metrics")).toArray());
    const QJsonObject importedSamples =
        importedRead.value(QStringLiteral("samples")).toObject();
    QCOMPARE(importedSamples.value(
        QStringLiteral("heart_rate")).toArray().size(), 1);
    QCOMPARE(importedSamples.value(
        QStringLiteral("raw")).toArray().size(), 1);
    QVERIFY(importedSamples.value(QStringLiteral("raw")).toArray()
                .at(0).toObject()
                .value(QStringLiteral("metadata")).isObject());

    const QJsonObject active = QJsonDocument::fromJson(
        m_interface->GetWorkoutState().toUtf8()).object();
    QVERIFY(active.value(QStringLiteral("active")).toBool());
    QCOMPARE(active.value(QStringLiteral("session_id")).toString(),
             activeSession);
    QVERIFY(!active.value(
        QStringLiteral("recent_workouts")).toArray().isEmpty());
    QVERIFY(m_interface->StopWorkout());
}

void TestDBusInterface::testWorkoutImportRejectsSchemaFault()
{
    QJsonObject envelope;
    envelope[QStringLiteral("schema_version")] = 2;
    envelope[QStringLiteral("idempotency_key")] =
        QStringLiteral("bad-schema");
    envelope[QStringLiteral("workout")] = QJsonObject{
        {QStringLiteral("type"), QStringLiteral("hike")},
        {QStringLiteral("startTime"),
         static_cast<double>(QDateTime::currentSecsSinceEpoch())}
    };
    envelope[QStringLiteral("samples")] = QJsonArray();
    const QJsonObject reply = QJsonDocument::fromJson(
        m_interface->ImportWorkout(QString::fromUtf8(
            QJsonDocument(envelope).toJson(
                QJsonDocument::Compact))).toUtf8()).object();
    QVERIFY(!reply.value(QStringLiteral("accepted")).toBool());
    QVERIFY(!reply.value(QStringLiteral("retryable")).toBool());
    QVERIFY(!reply.value(QStringLiteral("code")).toString().isEmpty());
    QVERIFY(!reply.value(QStringLiteral("reason")).toString().isEmpty());
    QVERIFY(!reply.value(QStringLiteral("error")).toString().isEmpty());

    QJsonObject large = envelope;
    large[QStringLiteral("oversized")] =
        QString(256 * 1024, QLatin1Char('x'));
    const QJsonObject largeReply = QJsonDocument::fromJson(
        m_interface->ImportWorkout(QString::fromUtf8(
            QJsonDocument(large).toJson(
                QJsonDocument::Compact))).toUtf8()).object();
    QVERIFY(!largeReply.value(QStringLiteral("accepted")).toBool());
    QVERIFY(!largeReply.value(QStringLiteral("retryable")).toBool());

    HealthStore unavailable(
        QStringLiteral("/proc/bolide-powerd-unavailable/health.db"));
    const QJsonObject storageReply =
        unavailable.importWorkoutEnvelope(QString::fromUtf8(
            QJsonDocument(envelope).toJson(QJsonDocument::Compact)));
    QVERIFY(!storageReply.value(QStringLiteral("accepted")).toBool());
    QVERIFY(storageReply.value(QStringLiteral("retryable")).toBool());
}

void TestDBusInterface::testGetRecentWorkoutsClampsLimit()
{
    QVERIFY(m_healthStore->open());
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    for (int i = 0; i < 501; ++i) {
        QVERIFY(m_healthStore->saveWorkoutState(
            completedWorkoutState(
                QStringLiteral("recent-%1").arg(i),
                now + i * 1000)));
    }

    const QJsonDocument minimum = QJsonDocument::fromJson(
        m_interface->GetRecentWorkouts(-10).toUtf8());
    QVERIFY(minimum.isArray());
    QCOMPARE(minimum.array().size(), 1);
    const QJsonDocument maximum = QJsonDocument::fromJson(
        m_interface->GetRecentWorkouts(5000).toUtf8());
    QVERIFY(maximum.isArray());
    QCOMPARE(maximum.array().size(), 500);
    QVERIFY(!m_interface->GetRecentWorkouts(0).contains(
        QLatin1Char('\n')));
}

void TestDBusInterface::testGetWorkoutReturnsNativeSession()
{
    QVERIFY(m_interface->StartWorkout(QStringLiteral("outdoor_run")));
    const QString sessionId = QJsonDocument::fromJson(
        m_interface->GetWorkoutState().toUtf8()).object()
        .value(QStringLiteral("session_id")).toString();
    QVERIFY(m_interface->StopWorkout());

    const QJsonObject result = QJsonDocument::fromJson(
        m_interface->GetWorkout(sessionId).toUtf8()).object();
    QVERIFY(result.value(QStringLiteral("found")).toBool());
    const QJsonObject workout =
        result.value(QStringLiteral("workout")).toObject();
    QCOMPARE(workout.value(
        QStringLiteral("session_id")).toString(), sessionId);
    QCOMPARE(workout.value(
        QStringLiteral("source")).toString(),
        QStringLiteral("powerd"));
    QCOMPARE(workout.value(
        QStringLiteral("status")).toString(),
        QStringLiteral("completed"));
    QVERIFY(!workout.value(QStringLiteral("active")).toBool());
    const QJsonObject samples =
        result.value(QStringLiteral("samples")).toObject();
    QVERIFY(samples.contains(QStringLiteral("heart_rate")));
    QVERIFY(samples.contains(QStringLiteral("steps")));
    QVERIFY(samples.contains(QStringLiteral("raw")));
    QVERIFY(!result.value(QStringLiteral("truncated")).toBool());
    QCOMPARE(result.value(QStringLiteral("max_results")).toInt(),
             HealthStore::MAX_WORKOUT_READ_RESULTS);
}

void TestDBusInterface::testGetWorkoutBoundsAndTruncatesSamples()
{
    QVERIFY(m_healthStore->open());
    const QString sessionId =
        QStringLiteral("workout-bounded-samples");
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    QVERIFY(m_healthStore->saveWorkoutState(
        completedWorkoutState(sessionId, now - 100000)));
    QVector<HealthStore::Sample> samples;
    samples.reserve(
        HealthStore::MAX_WORKOUT_READ_RESULTS + 5);
    for (int i = 0;
         i < HealthStore::MAX_WORKOUT_READ_RESULTS + 5;
         ++i) {
        HealthStore::Sample sample;
        sample.ts = now - 10000 + i;
        sample.metric = i % 3 == 0
            ? QStringLiteral("hr")
            : i % 3 == 1
                ? QStringLiteral("workout_steps")
                : QStringLiteral("workout_import_sample");
        sample.value = i + 1;
        sample.quality = 0;
        sample.source = QStringLiteral("contract-test");
        sample.sourceTs = sample.ts;
        sample.workoutSessionId = sessionId;
        sample.metadata[QStringLiteral("sequence")] = i;
        samples.append(sample);
    }
    QVERIFY(m_healthStore->writeSamples(samples));

    const QJsonObject result = QJsonDocument::fromJson(
        m_interface->GetWorkout(sessionId).toUtf8()).object();
    QVERIFY(result.value(QStringLiteral("found")).toBool());
    QVERIFY(result.value(QStringLiteral("truncated")).toBool());
    QCOMPARE(result.value(QStringLiteral("max_results")).toInt(),
             HealthStore::MAX_WORKOUT_READ_RESULTS);
    const QJsonObject grouped =
        result.value(QStringLiteral("samples")).toObject();
    const int total =
        grouped.value(QStringLiteral("heart_rate")).toArray().size() +
        grouped.value(QStringLiteral("steps")).toArray().size() +
        grouped.value(QStringLiteral("raw")).toArray().size();
    QCOMPARE(total, HealthStore::MAX_WORKOUT_READ_RESULTS);
    QVERIFY(!grouped.value(
        QStringLiteral("heart_rate")).toArray().isEmpty());
    QVERIFY(!grouped.value(
        QStringLiteral("steps")).toArray().isEmpty());
    QVERIFY(!grouped.value(
        QStringLiteral("raw")).toArray().isEmpty());
}

void TestDBusInterface::testGetWorkoutReportsMissingAndStorageErrors()
{
    QVERIFY(m_healthStore->open());
    const QJsonObject missing = QJsonDocument::fromJson(
        m_interface->GetWorkout(
            QStringLiteral("missing-session")).toUtf8()).object();
    QVERIFY(!missing.value(QStringLiteral("found")).toBool());
    QCOMPARE(missing.value(QStringLiteral("error")).toString(),
             QStringLiteral("not_found"));
    QVERIFY(!missing.value(QStringLiteral("retryable")).toBool());
    QCOMPARE(missing.value(QStringLiteral("max_results")).toInt(),
             HealthStore::MAX_WORKOUT_READ_RESULTS);

    QVERIFY(m_healthStore->saveWorkoutState(
        completedWorkoutState(
            QStringLiteral("invalid-state"),
            QDateTime::currentMSecsSinceEpoch() - 1000)));
    m_healthStore->close();
    sqlite3 *raw = nullptr;
    QCOMPARE(sqlite3_open(
        (m_tempDir->path() +
         QStringLiteral("/health.db")).toUtf8().constData(),
        &raw), SQLITE_OK);
    QCOMPARE(sqlite3_exec(
        raw,
        "UPDATE workout_state SET state_json = '{broken' "
        "WHERE session_id = 'invalid-state'",
        nullptr, nullptr, nullptr), SQLITE_OK);
    sqlite3_close(raw);

    const QJsonObject invalid = QJsonDocument::fromJson(
        m_interface->GetWorkout(
            QStringLiteral("invalid-state")).toUtf8()).object();
    QVERIFY(!invalid.value(QStringLiteral("found")).toBool());
    QCOMPARE(invalid.value(QStringLiteral("error")).toString(),
             QStringLiteral("workout_state_invalid"));
    QVERIFY(invalid.value(QStringLiteral("retryable")).toBool());

    HealthStore unavailable(
        QStringLiteral("/proc/bolide-powerd-unavailable/health.db"));
    DBusInterface unavailableInterface(
        m_profileManager, nullptr, nullptr, &unavailable);
    const QJsonObject storageFailure = QJsonDocument::fromJson(
        unavailableInterface.GetWorkout(
            QStringLiteral("stored-session")).toUtf8()).object();
    QVERIFY(!storageFailure.value(QStringLiteral("found")).toBool());
    QCOMPARE(storageFailure.value(QStringLiteral("error")).toString(),
             QStringLiteral("health_store_unavailable"));
    QVERIFY(storageFailure.value(QStringLiteral("retryable")).toBool());
}

void TestDBusInterface::testGetWorkoutSummary()
{
    QJsonObject workout;
    workout[QStringLiteral("type")] = QStringLiteral("hike");
    const qint64 start = QDateTime::currentSecsSinceEpoch() - 600;
    workout[QStringLiteral("startTime")] = static_cast<double>(start);
    workout[QStringLiteral("duration")] = 120;
    workout[QStringLiteral("distance")] = 250.0;
    workout[QStringLiteral("calories")] = 40;
    QJsonArray samples;
    for (int i = 0; i <= 12; ++i) {
        samples.append(QJsonObject{
            {QStringLiteral("timestamp"), static_cast<double>(start + i * 10)},
            {QStringLiteral("heartRate"), 130},
            {QStringLiteral("latitude"), 48.8 + i * 0.0002},
            {QStringLiteral("longitude"), 2.3},
            {QStringLiteral("speed"), 2.2}});
    }
    const QJsonObject envelope{
        {QStringLiteral("schema_version"), 1},
        {QStringLiteral("idempotency_key"), QStringLiteral("summary-1")},
        {QStringLiteral("workout"), workout},
        {QStringLiteral("samples"), samples}};
    const QString sessionId = QJsonDocument::fromJson(
        m_interface->ImportWorkout(QString::fromUtf8(QJsonDocument(envelope)
            .toJson(QJsonDocument::Compact))).toUtf8()).object()
        .value(QStringLiteral("session_id")).toString();
    QVERIFY(!sessionId.isEmpty());

    const QString reply = m_interface->GetWorkoutSummary(sessionId);
    QVERIFY(reply.size() < 8000);
    const QJsonObject summary =
        QJsonDocument::fromJson(reply.toUtf8()).object();
    QVERIFY(summary.value(QStringLiteral("found")).toBool());
    QCOMPARE(summary.value("type").toString(), QStringLiteral("hike"));
    QCOMPARE(summary.value("distance_m").toInt(), 250);
    QCOMPARE(summary.value("calories").toInt(), 40);
    QCOMPARE(summary.value("avg_hr").toInt(), 130);
    QCOMPARE(summary.value("moving_s").toInt(), 120);
    QCOMPARE(summary.value("max_speed_mps").toDouble(), 2.2);
    QVERIFY(summary.value("track").toArray().size() >= 2);
    QCOMPARE(summary.value("effort").toObject().value("label").toString(),
             QStringLiteral("Easy"));

    const QJsonObject missing = QJsonDocument::fromJson(
        m_interface->GetWorkoutSummary(QStringLiteral("nope")).toUtf8())
        .object();
    QVERIFY(!missing.value(QStringLiteral("found")).toBool());
    QCOMPARE(missing.value(QStringLiteral("error")).toString(),
             QStringLiteral("not_found"));

    // Over D-Bus the summary is read on another thread.
    QDBusServer server;
    connect(&server, &QDBusServer::newConnection, this,
            [this](const QDBusConnection &peer) {
        QDBusConnection(peer).registerObject(
            QStringLiteral("/powerd"), m_profileManager,
            QDBusConnection::ExportAdaptors);
    });
    QDBusConnection client = QDBusConnection::connectToPeer(
        server.address(), QStringLiteral("workout-summary"));
    QVERIFY(client.isConnected());
    const auto ask = [&client](const QString &id) {
        QDBusMessage call = QDBusMessage::createMethodCall(
            QString(), QStringLiteral("/powerd"),
            QStringLiteral(POWERD_INTERFACE),
            QStringLiteral("GetWorkoutSummary"));
        call << id;
        return client.asyncCall(call);
    };
    QDBusPendingReply<QString> remote = ask(sessionId);
    QDBusPendingReply<QString> remoteMissing = ask(QStringLiteral("nope"));
    QTRY_VERIFY(remote.isFinished() && remoteMissing.isFinished());
    QVERIFY2(!remote.isError(), qPrintable(remote.error().message()));
    QCOMPARE(remote.value(), reply);
    QVERIFY(remoteMissing.value().contains(QStringLiteral("not_found")));
    QDBusConnection::disconnectFromPeer(QStringLiteral("workout-summary"));
}

void TestDBusInterface::testGetWorkoutProfiles()
{
    QString json = m_interface->GetWorkoutProfiles();
    QVERIFY(!json.isEmpty());

    QJsonDocument doc = QJsonDocument::fromJson(json.toUtf8());
    QVERIFY(doc.isObject());
}

void TestDBusInterface::testSetWorkoutProfile()
{
    bool ok = m_interface->SetWorkoutProfile(QStringLiteral("running"), QStringLiteral("health_outdoor"));
    QVERIFY(ok);

    QCOMPARE(m_profileManager->workoutProfileId(QStringLiteral("running")), QStringLiteral("health_outdoor"));
}

void TestDBusInterface::testSensorAccessLeaseIntegration()
{
    QVERIFY(m_interface->RequestSensorAccess(
        QStringLiteral("heart_rate"), 1000));
    QCOMPARE(m_sensorLeases->leaseCount(QStringLiteral("heart_rate")), 1);
    QCOMPARE(m_sensorController->appliedIntervalMs(QStringLiteral("heart_rate")),
             1000);
    const QJsonDocument grants = QJsonDocument::fromJson(
        m_interface->GetActiveSensorGrants().toUtf8());
    QVERIFY(grants.isObject());
    QCOMPARE(grants.object()
                 .value(QStringLiteral("heart_rate")).toObject()
                 .value(QStringLiteral("grant_count")).toInt(), 1);
    QVERIFY(m_interface->ReleaseSensorAccess(QStringLiteral("heart_rate")));
    QCOMPARE(m_sensorLeases->leaseCount(QStringLiteral("heart_rate")), 0);
    QCOMPARE(m_sensorController->appliedIntervalMs(QStringLiteral("heart_rate")),
             0);
}

void TestDBusInterface::testExplicitSensorLeaseApi()
{
    const QString leaseId = m_interface->AcquireSensorLease(
        QStringLiteral("step_count"), 300000,
        QStringLiteral("dbus-test"), 5000);
    QVERIFY(!leaseId.isEmpty());
    QVERIFY(m_interface->RenewSensorLease(leaseId, 5000));
    QVERIFY(m_interface->ReleaseSensorLease(leaseId));
    QVERIFY(!m_interface->ReleaseSensorLease(leaseId));
}

void TestDBusInterface::testAudioLeaseApi()
{
    const auto parse = [](const QString &json) {
        return QJsonDocument::fromJson(json.toUtf8()).object();
    };

    // Without a lease manager every call degrades to a clear refusal.
    const QJsonObject unavailable =
        parse(m_interface->AcquireAudioLease(QStringLiteral("alarm"), 5000));
    QVERIFY(!unavailable.value(QStringLiteral("ok")).toBool());
    QCOMPARE(unavailable.value(QStringLiteral("reason")).toString(),
             QStringLiteral("audio-lease-unavailable"));
    QVERIFY(!parse(m_interface->GetAudioLeaseState())
                 .value(QStringLiteral("active")).toBool());

    AudioStubRunner runner;
    SubsystemController subsystems(&runner);
    AudioLeaseManager audioLeases(&subsystems);
    auto *interface = new DBusInterface(
        m_profileManager, m_batteryMonitor, m_healthMonitor, m_healthStore,
        m_sensorLeases, &subsystems, m_workoutController, nullptr, nullptr,
        nullptr, &audioLeases);

    QVERIFY(!parse(interface->GetAudioLeaseState())
                 .value(QStringLiteral("active")).toBool());
    QVERIFY(!parse(interface->AcquireAudioLease(QString(), 5000))
                 .value(QStringLiteral("ok")).toBool());

    // Direct (non-bus) callers all share one identity; over the bus each
    // connection's unique name is the owner of a non-detached lease.
    const QJsonObject acquired =
        parse(interface->AcquireAudioLease(QStringLiteral("alarm"), 120000));
    QVERIFY(acquired.value(QStringLiteral("ok")).toBool());
    QCOMPARE(acquired.value(QStringLiteral("ttlMs")).toInt(), 120000);
    const QString leaseId = acquired.value(QStringLiteral("leaseId")).toString();
    QVERIFY(!leaseId.isEmpty());

    // The detached variant is clamped to 5 minutes and flagged in the state.
    const QJsonObject detached = parse(interface->AcquireDetachedAudioLease(
        QStringLiteral("shell-alarm"), 60 * 60 * 1000));
    QVERIFY(detached.value(QStringLiteral("ok")).toBool());
    QCOMPARE(detached.value(QStringLiteral("ttlMs")).toInt(), 5 * 60 * 1000);
    const QString detachedId =
        detached.value(QStringLiteral("leaseId")).toString();
    QVERIFY(!detachedId.isEmpty() && detachedId != leaseId);
    QVERIFY(!parse(interface->AcquireDetachedAudioLease(QString(), 5000))
                 .value(QStringLiteral("ok")).toBool());

    const QJsonObject state = parse(interface->GetAudioLeaseState());
    QVERIFY(state.value(QStringLiteral("active")).toBool());
    const QJsonArray leases = state.value(QStringLiteral("leases")).toArray();
    QCOMPARE(leases.size(), 2);
    int detachedLeases = 0;
    for (const QJsonValue &value : leases) {
        const QJsonObject lease = value.toObject();
        if (lease.value(QStringLiteral("detached")).toBool()) {
            ++detachedLeases;
            QCOMPARE(lease.value(QStringLiteral("id")).toString(), detachedId);
            QCOMPARE(lease.value(QStringLiteral("purpose")).toString(),
                     QStringLiteral("shell-alarm"));
        } else {
            QCOMPARE(lease.value(QStringLiteral("purpose")).toString(),
                     QStringLiteral("alarm"));
        }
    }
    QCOMPARE(detachedLeases, 1);
    QVERIFY(parse(interface->GetSensorDiagnostics())
                .value(QStringLiteral("audio_lease")).toObject()
                .value(QStringLiteral("active")).toBool());
    QVERIFY(parse(interface->GetCurrentState())
                .value(QStringLiteral("audio_lease")).toObject()
                .value(QStringLiteral("active")).toBool());

    QTRY_VERIFY_WITH_TIMEOUT(subsystems.isActive(QStringLiteral("audio")) &&
                             !subsystems.isTransitioning(), 5000);
    QVERIFY(parse(interface->RenewAudioLease(leaseId, 240000))
                .value(QStringLiteral("ok")).toBool());
    QVERIFY(parse(interface->RenewAudioLease(detachedId, 240000))
                .value(QStringLiteral("ok")).toBool());
    QVERIFY(parse(interface->ReleaseAudioLease(leaseId))
                .value(QStringLiteral("ok")).toBool());
    QVERIFY(!parse(interface->ReleaseAudioLease(leaseId))
                 .value(QStringLiteral("ok")).toBool());
    QVERIFY(parse(interface->GetAudioLeaseState())
                .value(QStringLiteral("active")).toBool());
    QVERIFY(parse(interface->ReleaseAudioLease(detachedId))
                .value(QStringLiteral("ok")).toBool());
    QVERIFY(!parse(interface->GetAudioLeaseState())
                 .value(QStringLiteral("active")).toBool());
    QTRY_VERIFY_WITH_TIMEOUT(!subsystems.isTransitioning() &&
                             !subsystems.isActive(QStringLiteral("audio")),
                             5000);
    delete interface;
}

void TestDBusInterface::testHeartRateStrapApi()
{
    QCOMPARE(m_interface->GetHeartRateStrap(), QStringLiteral("{}"));
    QVERIFY(!m_interface->SetHeartRateStrap(QString(), QString()));
    QVERIFY(!m_interface->CheckHeartRateStrap());

    QTemporaryDir root;
    QVERIFY(root.isValid());
    HeartRateStrap strap(nullptr,
                         root.filePath(QStringLiteral("strap.json")),
                         QDBusConnection(QStringLiteral("not connected")));
    m_interface->setHeartRateStrap(&strap);
    QSignalSpy changed(m_interface, &DBusInterface::HeartRateStrapChanged);
    QVERIFY(!m_interface->CheckHeartRateStrap());
    QVERIFY(!m_interface->SetHeartRateStrap(QStringLiteral("strap"),
                                            QString()));
    QCOMPARE(changed.count(), 0);
    QVERIFY(m_interface->SetHeartRateStrap(
        QStringLiteral("00:22:D0:00:00:01"), QStringLiteral("HRM")));
    QVERIFY(changed.count() > 0);
    const QJsonObject state = QJsonDocument::fromJson(
        m_interface->GetHeartRateStrap().toUtf8()).object();
    QCOMPARE(state.value(QStringLiteral("name")).toString(),
             QStringLiteral("HRM"));
    QCOMPARE(state.value(QStringLiteral("bpm")).toInt(-1), 0);
    QVERIFY(m_interface->CheckHeartRateStrap());
    m_interface->setHeartRateStrap(nullptr);
}

void TestDBusInterface::testButtonApi()
{
    QCOMPARE(m_interface->GetButtons(), QStringLiteral("[]"));
    QVERIFY(!m_interface->SetButtonAction(750, QStringLiteral("today")));

    QTemporaryDir root;
    QVERIFY(root.isValid());
    const QString path = root.filePath(QStringLiteral("new/buttons.json"));
    const auto actions = [](const QString &json) {
        QMap<int, QString> result;
        for (const auto &button :
             QJsonDocument::fromJson(json.toUtf8()).array()) {
            const QJsonObject object = button.toObject();
            result.insert(object.value(QStringLiteral("code")).toInt(),
                          object.value(QStringLiteral("action")).toString());
        }
        return result;
    };
    {
        ButtonActions buttons(path);
        m_interface->setButtonActions(&buttons);
        QSignalSpy changed(m_interface, &DBusInterface::ButtonsChanged);
        QSignalSpy pressed(m_interface, &DBusInterface::ButtonPressed);
        QVERIFY(!ButtonActions::assignable(KEY_POWER));
        buttons.setAvailable({751, 750, 750});
        QCOMPARE(changed.count(), 1);
        buttons.setAvailable({750, 751});
        QCOMPARE(changed.count(), 1);

        QVERIFY(!m_interface->SetButtonAction(752, QStringLiteral("today")));
        QVERIFY(!m_interface->SetButtonAction(750, QStringLiteral("a b")));
        QCOMPARE(changed.count(), 1);
        QVERIFY(m_interface->SetButtonAction(751, QStringLiteral("workout")));
        QCOMPARE(changed.count(), 2);
        QCOMPARE(actions(m_interface->GetButtons()),
                 (QMap<int, QString>{{750, QString()},
                                     {751, QStringLiteral("workout")}}));
        buttons.press(751, true);
        QCOMPARE(pressed.count(), 1);
        QCOMPARE(pressed.first(), (QVariantList{
            751, QStringLiteral("workout"), true}));
        m_interface->setButtonActions(nullptr);
    }
    // The choice outlives the daemon, also for a button not found yet.
    ButtonActions reloaded(path);
    QCOMPARE(reloaded.toJson(), QStringLiteral("[]"));
    reloaded.setAvailable({751});
    QCOMPARE(actions(reloaded.toJson()),
             (QMap<int, QString>{{751, QStringLiteral("workout")}}));
    QVERIFY(reloaded.setAction(751, QString()));
    QCOMPARE(actions(reloaded.toJson()),
             (QMap<int, QString>{{751, QString()}}));
}

void TestDBusInterface::testBandApi()
{
    const auto parse = [](const QString &json) {
        return QJsonDocument::fromJson(json.toUtf8()).object();
    };

    // Without a controller every call degrades to a clear refusal.
    QCOMPARE(m_interface->GetBandSchedule(),
             QStringLiteral("{\"available\":false}"));
    QVERIFY(!m_interface->SetBandSchedule(QStringLiteral("{}")));
    QVERIFY(!m_interface->CancelBand());
    const QJsonObject unavailable =
        parse(m_interface->EnterBand(QStringLiteral("manual")));
    QVERIFY(!unavailable.value(QStringLiteral("ok")).toBool());
    QCOMPARE(unavailable.value(QStringLiteral("detail")).toString(),
             QStringLiteral("unavailable"));

    QTemporaryDir root;
    QVERIFY(root.isValid());
    BandController band(BandController::Paths::underRoot(
        root.path(), root.path() + QStringLiteral("/band-schedule.json")));
    bool launched = false;
    band.setLauncher([&launched] {
        launched = true;
        return true;
    });
    band.start();
    auto *interface = new DBusInterface(
        m_profileManager, m_batteryMonitor, m_healthMonitor, m_healthStore,
        m_sensorLeases, nullptr, m_workoutController, nullptr, nullptr,
        nullptr, nullptr, nullptr, nullptr, nullptr, &band);
    QSignalSpy changed(&band, &BandController::changed);

    // Nothing is installed below the temporary root.
    QJsonObject schedule = parse(interface->GetBandSchedule());
    QVERIFY(!schedule.value(QStringLiteral("available")).toBool());
    QVERIFY(schedule.value(QStringLiteral("enabled")).toBool());
    QCOMPARE(schedule.value(QStringLiteral("bedtime_minute")).toInt(), 1320);
    QCOMPARE(schedule.value(QStringLiteral("wake_minute")).toInt(), 480);

    QVERIFY(interface->SetBandSchedule(QStringLiteral(
        "{\"bedtime_minute\":1260,\"min_battery_percent\":20}")));
    QCOMPARE(changed.count(), 1);
    schedule = parse(interface->GetBandSchedule());
    QCOMPARE(schedule.value(QStringLiteral("bedtime_minute")).toInt(), 1260);
    QCOMPARE(schedule.value(QStringLiteral("wake_minute")).toInt(), 480);
    QCOMPARE(schedule.value(QStringLiteral("min_battery_percent")).toInt(),
             20);

    QVERIFY(!schedule.value(QStringLiteral("heart_rate")).toBool());
    QVERIFY(interface->SetBandSchedule(
        QStringLiteral("{\"heart_rate\":true}")));
    QCOMPARE(changed.count(), 2);
    schedule = parse(interface->GetBandSchedule());
    QVERIFY(schedule.value(QStringLiteral("heart_rate")).toBool());
    QVERIFY(interface->SetBandSchedule(
        QStringLiteral("{\"heart_rate\":false}")));
    QCOMPARE(changed.count(), 3);

    // Invalid input changes nothing.
    QVERIFY(!interface->SetBandSchedule(
        QStringLiteral("{\"bedtime_minute\":1440}")));
    QVERIFY(!interface->SetBandSchedule(QStringLiteral("{\"nope\":1}")));
    QVERIFY(!interface->SetBandSchedule(QStringLiteral("not json")));
    QCOMPARE(changed.count(), 3);
    QCOMPARE(parse(interface->GetBandSchedule())
                 .value(QStringLiteral("bedtime_minute")).toInt(), 1260);

    // A manual entry is refused here: the helper is not installed, and
    // nothing was started.
    const QJsonObject refused =
        parse(interface->EnterBand(QStringLiteral("manual:900")));
    QVERIFY(!refused.value(QStringLiteral("ok")).toBool());
    QVERIFY(!launched);
    QVERIFY(!interface->CancelBand());
    delete interface;
}

void TestDBusInterface::testWakeLeaseApi()
{
    const auto parse = [](const QString &json) {
        return QJsonDocument::fromJson(json.toUtf8()).object();
    };

    // Without a lease manager every call degrades to a clear refusal.
    const QJsonObject unavailable =
        parse(m_interface->AcquireWakeLease(QStringLiteral("upload"), 5000));
    QVERIFY(!unavailable.value(QStringLiteral("ok")).toBool());
    QCOMPARE(unavailable.value(QStringLiteral("reason")).toString(),
             QStringLiteral("wake-lease-unavailable"));
    QVERIFY(!parse(m_interface->RenewWakeLease(QStringLiteral("x"), 5000))
                 .value(QStringLiteral("ok")).toBool());
    QVERIFY(!parse(m_interface->ReleaseWakeLease(QStringLiteral("x")))
                 .value(QStringLiteral("ok")).toBool());
    QVERIFY(!parse(m_interface->GetWakeLeaseState())
                 .value(QStringLiteral("active")).toBool());

    WakeLeaseManager wakeLeases;
    auto *interface = new DBusInterface(
        m_profileManager, m_batteryMonitor, m_healthMonitor, m_healthStore,
        m_sensorLeases, nullptr, m_workoutController, nullptr, nullptr,
        nullptr, nullptr, &wakeLeases);

    QVERIFY(!parse(interface->AcquireWakeLease(QString(), 5000))
                 .value(QStringLiteral("ok")).toBool());
    const QJsonObject acquired =
        parse(interface->AcquireWakeLease(QStringLiteral("upload"), 120000));
    QVERIFY(acquired.value(QStringLiteral("ok")).toBool());
    QCOMPARE(acquired.value(QStringLiteral("ttlMs")).toInt(), 120000);
    const QString leaseId = acquired.value(QStringLiteral("leaseId")).toString();
    QVERIFY(!leaseId.isEmpty());

    const QJsonObject state = parse(interface->GetWakeLeaseState());
    QVERIFY(state.value(QStringLiteral("active")).toBool());
    QCOMPARE(state.value(QStringLiteral("leases")).toArray().size(), 1);
    QVERIFY(parse(interface->GetCurrentState())
                .value(QStringLiteral("wake_lease")).toObject()
                .value(QStringLiteral("active")).toBool());

    QVERIFY(parse(interface->RenewWakeLease(leaseId, 240000))
                .value(QStringLiteral("ok")).toBool());
    QVERIFY(parse(interface->ReleaseWakeLease(leaseId))
                .value(QStringLiteral("ok")).toBool());
    QVERIFY(!parse(interface->ReleaseWakeLease(leaseId))
                 .value(QStringLiteral("ok")).toBool());
    QVERIFY(!parse(interface->GetWakeLeaseState())
                 .value(QStringLiteral("active")).toBool());
    delete interface;
}

void TestDBusInterface::testHealthSettingsDbusAndFileShareValidationAndSignal()
{
    m_healthMonitor->start();
    QSignalSpy changed(m_interface, &DBusInterface::HealthSettingsChanged);
    const QString path = m_tempDir->filePath(QStringLiteral("health_settings.json"));
    auto settings = m_healthMonitor->settings().toJson();
    settings.insert(QStringLiteral("unregistered_sensor"), QJsonObject());
    QVERIFY(!m_interface->SetHealthSettings(
        QString::fromUtf8(QJsonDocument(settings).toJson())));
    QVERIFY(!QFile::exists(path));
    QCOMPARE(changed.count(), 0);

    settings.remove(QStringLiteral("unregistered_sensor"));
    settings[QStringLiteral("retention_days")] = 75;
    QVERIFY(m_interface->SetHealthSettings(
        QString::fromUtf8(QJsonDocument(settings).toJson())));
    QCOMPARE(changed.count(), 1);
    QCOMPARE(changed.constLast().constFirst().toString(), m_interface->GetHealthSettings());

    const auto replace = [&]() {
        QSaveFile file(path);
        const auto json = QJsonDocument(settings).toJson();
        return file.open(QIODevice::WriteOnly) && file.write(json) == json.size() &&
            file.commit();
    };
    settings[QStringLiteral("retention_days")] = 0;
    QVERIFY(replace());
    QTRY_VERIFY(!m_healthMonitor->diagnostics()
        .value(QStringLiteral("settings_reload_fault")).toString().isEmpty());
    QCOMPARE(m_healthMonitor->settings().retentionDays, 75);
    QCOMPARE(changed.count(), 1);

    settings[QStringLiteral("retention_days")] = 90;
    QVERIFY(replace());
    QTRY_COMPARE(changed.count(), 2);
    QCOMPARE(m_healthMonitor->settings().retentionDays, 90);
    QCOMPARE(changed.constLast().constFirst().toString(), m_interface->GetHealthSettings());
    m_healthMonitor->stop();
}

void TestDBusInterface::testWorkoutProfileKeepsHighRateHeartRate()
{
    HealthSettings settings;
    settings.enabled = true;
    settings.heartRate.enabled = true;
    settings.heartRate.samplingMode = QStringLiteral("ten_minute_burst");
    m_healthMonitor->setSettings(settings);
    m_healthMonitor->onProfileChanged(
        m_profileManager->activeProfile().sensors);
    QCOMPARE(m_sensorController->currentConfig().heart_rate, SensorMode::Off);

    QVERIFY(m_interface->StartWorkout(QStringLiteral("outdoor_run")));
    QCOMPARE(m_sensorController->currentConfig().heart_rate, SensorMode::High);
    QVERIFY(m_healthMonitor->diagnostics()
                .value(QStringLiteral("workout_active")).toBool());

    QVERIFY(m_interface->StopWorkout());
    QCOMPARE(m_sensorController->currentConfig().heart_rate, SensorMode::Off);

    QVERIFY(m_profileManager->setActiveProfile(
        QStringLiteral("health_outdoor")));
    m_healthMonitor->onProfileChanged(
        m_profileManager->activeProfile().sensors);
    QCOMPARE(m_sensorController->currentConfig().heart_rate, SensorMode::Off);
    QVERIFY(m_interface->StartWorkout(QStringLiteral("outdoor_run")));
    QCOMPARE(m_sensorController->currentConfig().heart_rate, SensorMode::High);
    QVERIFY(m_interface->StopWorkout());
}

// ─── Signal Tests ───────────────────────────────────────────────────────────

void TestDBusInterface::testActiveProfileChangedSignal()
{
    QSignalSpy spy(m_interface, &DBusInterface::ActiveProfileChanged);

    m_profileManager->setActiveProfile(QStringLiteral("health_indoor"));

    QCOMPARE(spy.count(), 1);
    QCOMPARE(spy.at(0).at(0).toString(), QStringLiteral("health_indoor"));
}

void TestDBusInterface::testProfilesChangedSignal()
{
    QSignalSpy spy(m_interface, &DBusInterface::ProfilesChanged);

    PowerProfile p = createTestProfile(QStringLiteral("signal_test"), QStringLiteral("Signal Test"));
    m_profileManager->addProfile(p);

    QCOMPARE(spy.count(), 1);
}

QTEST_MAIN(TestDBusInterface)
#include "tst_dbusinterface.moc"
