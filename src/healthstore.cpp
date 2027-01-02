#include "healthstore.h"
#include "sleepnights.h"
#include "workoutsummary.h"
#include <QDebug>
#include <QFileInfo>
#include <QHash>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QSet>
#include <QCryptographicHash>
#include <QtMath>
#include <climits>
#include <functional>
#include <limits>

constexpr int HealthStore::MAX_WORKOUT_READ_RESULTS;
constexpr int HealthStore::MAX_WORKOUT_SAMPLE_PAGE_RESULTS;

constexpr qint64 HealthStore::kAllSent;

namespace {

constexpr int kLegacyImportVersion = 1;
constexpr int kLegacyBatchMaxRows = 100;
constexpr int kLegacyReadMaxRows = 500;
constexpr int kLegacyMaxJsonBytes = 1024 * 1024;

// Of every row that counts in a step day.
#define FIRST_STEP \
    "SELECT MIN(ts) FROM (" \
    "SELECT MIN(ts) AS ts FROM health_samples WHERE metric='steps' " \
    "UNION ALL " \
    "SELECT MIN(ts) FROM health_samples WHERE metric='steps_superseded')"

bool legacyKindSupported(const QString &kind)
{
    static const QSet<QString> kinds = {
        QStringLiteral("sleep_session"),
        QStringLiteral("daily_metric"),
        QStringLiteral("user_profile"),
        QStringLiteral("sync_import")};
    return kinds.contains(kind);
}

bool validSha256(const QString &value)
{
    if (value.size() != 64)
        return false;
    for (const QChar character : value) {
        const ushort code = character.unicode();
        if (!((code >= '0' && code <= '9') ||
              (code >= 'a' && code <= 'f') ||
              (code >= 'A' && code <= 'F')))
            return false;
    }
    return true;
}

QByteArray compactJson(const QJsonObject &object)
{
    return QJsonDocument(object).toJson(QJsonDocument::Compact);
}

QString sha256(const QByteArray &bytes)
{
    return QString::fromLatin1(
        QCryptographicHash::hash(
            bytes, QCryptographicHash::Sha256).toHex());
}

QString legacyDestinationId(
    int version, const QString &kind, const QString &sourceId)
{
    const QByteArray key =
        QStringLiteral("%1\n%2\n%3")
            .arg(version).arg(kind, sourceId).toUtf8();
    return QStringLiteral("legacy-v1-") + sha256(key);
}

QJsonObject legacyFailure(
    const QString &error, bool retryable,
    int version, const QString &kind, int offset,
    int rowCount, const QString &batchHash,
    const QString &sourceHash,
    const QString &failedSourceId = QString())
{
    QJsonObject failure;
    failure[QStringLiteral("source_id")] =
        failedSourceId.isEmpty()
            ? QStringLiteral("batch") : failedSourceId;
    failure[QStringLiteral("error")] = error;
    failure[QStringLiteral("retryable")] = retryable;
    QJsonObject result;
    result[QStringLiteral("accepted")] = false;
    result[QStringLiteral("persistence_authoritative")] = false;
    result[QStringLiteral("migration_version")] = version;
    result[QStringLiteral("kind")] = kind;
    result[QStringLiteral("batch_sha256")] = batchHash;
    result[QStringLiteral("source_sha256")] = sourceHash;
    result[QStringLiteral("copied_count")] = 0;
    result[QStringLiteral("skipped_count")] = 0;
    result[QStringLiteral("failed_count")] = 1;
    result[QStringLiteral("row_count")] = rowCount;
    result[QStringLiteral("next_offset")] = offset;
    result[QStringLiteral("retryable")] = retryable;
    result[QStringLiteral("accepted_source_ids")] = QJsonArray();
    result[QStringLiteral("destinations")] = QJsonArray();
    result[QStringLiteral("failed")] = QJsonArray{failure};
    result[QStringLiteral("error")] = error;
    return result;
}

// ─── Local sleep-session estimation ────────────────────────────────────
//
// When no phone-imported sleep session is available, fall back to a
// conservative on-device estimate built only from the reduced per-wake
// "movement" classification (still=1 / active=2, see
// HealthMonitor::recordMovementSample) that already piggybacks on the
// periodic HR wake. There is no screen-on/off signal in health_samples
// (owned by a different subsystem), so a broad "night window" based on
// local time of day stands in for it. This never fabricates sleep stages
// (deep/light/rem are left at 0): it only reports a single still/restless
// session with a simple quality score, and refuses to report anything
// (available=false) when there isn't enough data.
constexpr int kSleepNightStartHour = 21; // 9pm local time
constexpr int kSleepNightEndHour = 11;   // 11am local time (wraps midnight)
constexpr qint64 kSleepLookbackMs = 20LL * 60 * 60 * 1000; // 20h
constexpr int kSleepMinRunMinutes = 60; // shortest span counted as sleep
constexpr double kSleepMinStillRatio = 0.6;
constexpr int kSleepMinSamples = 6; // >= ~1h of periodic-wake samples
// Longer than the slowest (hourly) health wake, so only real holes split.
constexpr qint64 kSleepMaxGapMs = 75LL * 60 * 1000;

bool withinSleepNightWindow(qint64 tsMs)
{
    const int hour =
        QDateTime::fromMSecsSinceEpoch(tsMs).time().hour();
    if (kSleepNightStartHour <= kSleepNightEndHour)
        return hour >= kSleepNightStartHour
            && hour < kSleepNightEndHour;
    return hour >= kSleepNightStartHour
        || hour < kSleepNightEndHour;
}

struct SleepMovementSlot {
    qint64 ts;
    int state; // 1 = still, 2 = active
};

} // namespace

HealthStore::HealthStore(const QString &dbPath, QObject *parent)
    : QObject(parent)
    , m_dbPath(dbPath)
    , m_db(nullptr)
{
}

HealthStore::~HealthStore()
{
    close();
}

bool HealthStore::open()
{
    if (m_db) return true;

    int rc = sqlite3_open(m_dbPath.toUtf8().constData(), &m_db);
    if (rc != SQLITE_OK) {
        qWarning() << "HealthStore: Failed to open database:" << sqlite3_errmsg(m_db);
        sqlite3_close(m_db);
        m_db = nullptr;
        return false;
    }

    // Keep each commit durable even while the WAL connection remains open.
    if (!exec("PRAGMA journal_mode=WAL") ||
        !exec("PRAGMA synchronous=FULL")) {
        close();
        return false;
    }
    // Temp store in memory
    exec("PRAGMA temp_store=MEMORY");
    // Small cache (watch has limited RAM)
    exec("PRAGMA cache_size=-512"); // 512KB

    if (!createTables()) {
        qWarning() << "HealthStore: Failed to create tables";
        close();
        return false;
    }
    // Minutes that were recorded before nights were made of them.
    if (!storeFirstSleepNights())
        qWarning() << "HealthStore: Could not store the nights slept so far";

    qInfo() << "HealthStore: Opened" << m_dbPath;
    return true;
}

void HealthStore::close()
{
    if (m_db) {
        sqlite3_close(m_db);
        m_db = nullptr;
        qDebug() << "HealthStore: Closed";
    }
}

bool HealthStore::createTables()
{
    bool ok = true;

    ok &= exec(
        "CREATE TABLE IF NOT EXISTS health_samples ("
        "  ts INTEGER NOT NULL,"
        "  metric TEXT NOT NULL,"
        "  value REAL NOT NULL,"
        "  quality INTEGER DEFAULT 0,"
        "  source TEXT NOT NULL DEFAULT 'unknown',"
        "  source_ts INTEGER NOT NULL DEFAULT 0,"
        "  metadata TEXT"
        ")");

    if (!columnExists(QStringLiteral("health_samples"), QStringLiteral("source")))
        ok &= exec("ALTER TABLE health_samples ADD COLUMN source TEXT NOT NULL DEFAULT 'unknown'");
    if (!columnExists(QStringLiteral("health_samples"), QStringLiteral("source_ts")))
        ok &= exec("ALTER TABLE health_samples ADD COLUMN source_ts INTEGER NOT NULL DEFAULT 0");
    if (!columnExists(QStringLiteral("health_samples"), QStringLiteral("metadata")))
        ok &= exec("ALTER TABLE health_samples ADD COLUMN metadata TEXT");
    if (!columnExists(
            QStringLiteral("health_samples"),
            QStringLiteral("workout_session_id"))) {
        ok &= exec(
            "ALTER TABLE health_samples ADD COLUMN workout_session_id TEXT");
    }

    ok &= exec(
        "CREATE INDEX IF NOT EXISTS idx_metric_ts "
        "ON health_samples(metric, ts)");
    ok &= exec(
        "CREATE INDEX IF NOT EXISTS idx_workout_sample "
        "ON health_samples(workout_session_id, metric, ts)");

    ok &= exec(
        "CREATE TABLE IF NOT EXISTS health_sessions ("
        "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  type TEXT NOT NULL,"
        "  start_ts INTEGER NOT NULL,"
        "  end_ts INTEGER,"
        "  metadata TEXT"
        ")");

    ok &= exec(
        "CREATE INDEX IF NOT EXISTS idx_session_type_ts "
        "ON health_sessions(type, start_ts)");

    ok &= exec(
        "CREATE TABLE IF NOT EXISTS workout_state ("
        "  session_id TEXT PRIMARY KEY,"
        "  active INTEGER NOT NULL,"
        "  paused INTEGER NOT NULL,"
        "  status TEXT NOT NULL,"
        "  workout_type TEXT NOT NULL,"
        "  profile_id TEXT NOT NULL,"
        "  previous_profile_id TEXT,"
        "  start_ts INTEGER NOT NULL,"
        "  last_heartbeat INTEGER NOT NULL,"
        "  updated_at INTEGER NOT NULL,"
        "  state_json TEXT NOT NULL"
        ")");
    ok &= exec(
        "CREATE INDEX IF NOT EXISTS idx_workout_state_recovery "
        "ON workout_state(active, updated_at)");
    ok &= exec(
        "CREATE TABLE IF NOT EXISTS workout_imports ("
        "  idempotency_key TEXT PRIMARY KEY,"
        "  key_hash TEXT,"
        "  original_key TEXT,"
        "  payload_json TEXT NOT NULL,"
        "  payload_hash TEXT,"
        "  session_id TEXT NOT NULL,"
        "  source TEXT NOT NULL DEFAULT 'companion',"
        "  status TEXT NOT NULL DEFAULT 'accepted',"
        "  created_at INTEGER NOT NULL,"
        "  completed_at INTEGER NOT NULL,"
        "  updated_at INTEGER NOT NULL"
        ")");
    const QMap<QString, QString> importColumns = {
        {QStringLiteral("key_hash"), QStringLiteral("TEXT")},
        {QStringLiteral("original_key"), QStringLiteral("TEXT")},
        {QStringLiteral("payload_hash"), QStringLiteral("TEXT")},
        {QStringLiteral("source"),
         QStringLiteral("TEXT NOT NULL DEFAULT 'companion'")},
        {QStringLiteral("status"),
         QStringLiteral("TEXT NOT NULL DEFAULT 'accepted'")},
        {QStringLiteral("source_payload_hash"), QStringLiteral("TEXT")},
        {QStringLiteral("legacy_source_id"), QStringLiteral("TEXT")},
        {QStringLiteral("legacy_source_hash"), QStringLiteral("TEXT")},
        {QStringLiteral("source_id"), QStringLiteral("TEXT")},
        {QStringLiteral("source_hash"), QStringLiteral("TEXT")},
        {QStringLiteral("migration_id"), QStringLiteral("TEXT")},
        {QStringLiteral("manifest_sha256"), QStringLiteral("TEXT")},
        {QStringLiteral("total_payload_sha256"), QStringLiteral("TEXT")},
        {QStringLiteral("updated_at"),
         QStringLiteral("INTEGER")}
    };
    for (auto it = importColumns.constBegin();
         it != importColumns.constEnd(); ++it) {
        if (!columnExists(QStringLiteral("workout_imports"), it.key())) {
            ok &= exec(
                QStringLiteral("ALTER TABLE workout_imports ADD COLUMN %1 %2")
                    .arg(it.key(), it.value()).toUtf8().constData());
        }
    }
    ok &= exec(
        "CREATE INDEX IF NOT EXISTS idx_workout_import_hash "
        "ON workout_imports(key_hash)");
    ok &= exec(
        "CREATE UNIQUE INDEX IF NOT EXISTS "
        "idx_workout_import_legacy_source "
        "ON workout_imports(legacy_source_id) "
        "WHERE legacy_source_id IS NOT NULL");

    ok &= exec(
        "CREATE TABLE IF NOT EXISTS health_replay_receipts ("
        "  journal_id TEXT PRIMARY KEY,"
        "  applied_at INTEGER NOT NULL)");

    ok &= exec(
        "CREATE TABLE IF NOT EXISTS workout_import_manifests ("
        "  migration_id TEXT PRIMARY KEY,"
        "  idempotency_key TEXT NOT NULL UNIQUE,"
        "  legacy_source_id TEXT NOT NULL UNIQUE,"
        "  source_id TEXT NOT NULL,"
        "  source_hash TEXT NOT NULL,"
        "  manifest_sha256 TEXT NOT NULL,"
        "  total_payload_sha256 TEXT NOT NULL,"
        "  sample_count INTEGER NOT NULL,"
        "  chunk_count INTEGER NOT NULL,"
        "  chunk_sha256_json TEXT NOT NULL,"
        "  workout_json TEXT NOT NULL,"
        "  workout_metrics_json TEXT NOT NULL,"
        "  manifest_json TEXT NOT NULL,"
        "  status TEXT NOT NULL,"
        "  session_id TEXT,"
        "  created_at INTEGER NOT NULL,"
        "  updated_at INTEGER NOT NULL"
        ")");
    ok &= exec(
        "CREATE TABLE IF NOT EXISTS workout_import_chunks ("
        "  migration_id TEXT NOT NULL,"
        "  chunk_index INTEGER NOT NULL,"
        "  chunk_sha256 TEXT NOT NULL,"
        "  chunk_sample_count INTEGER NOT NULL,"
        "  samples_json TEXT NOT NULL,"
        "  created_at INTEGER NOT NULL,"
        "  updated_at INTEGER NOT NULL,"
        "  PRIMARY KEY(migration_id, chunk_index)"
        ")");
    ok &= exec(
        "CREATE INDEX IF NOT EXISTS idx_workout_import_chunks_manifest "
        "ON workout_import_chunks(migration_id, chunk_index)");

    ok &= exec(
        "CREATE TABLE IF NOT EXISTS legacy_health_imports ("
        "  migration_version INTEGER NOT NULL,"
        "  kind TEXT NOT NULL,"
        "  source_id TEXT NOT NULL,"
        "  source_hash TEXT NOT NULL,"
        "  payload_hash TEXT NOT NULL,"
        "  payload_json TEXT NOT NULL,"
        "  destination_type TEXT NOT NULL,"
        "  destination_id TEXT NOT NULL UNIQUE,"
        "  status TEXT NOT NULL,"
        "  source_path TEXT NOT NULL,"
        "  source_sha256 TEXT NOT NULL,"
        "  batch_sha256 TEXT NOT NULL,"
        "  created_at INTEGER NOT NULL,"
        "  updated_at INTEGER NOT NULL,"
        "  PRIMARY KEY(migration_version, kind, source_id)"
        ")");
    ok &= exec(
        "CREATE INDEX IF NOT EXISTS idx_legacy_health_import_kind "
        "ON legacy_health_imports(kind, created_at, source_id)");

    // Sync watermark — tracks the last-acknowledged timestamp per category
    // so the phone can do incremental (delta) sync instead of re-fetching.
    ok &= exec(
        "CREATE TABLE IF NOT EXISTS sync_watermarks ("
        "  category TEXT PRIMARY KEY,"
        "  acked_ts INTEGER NOT NULL DEFAULT 0"
        ")");

    // What the phone may not have yet, see unsent(). A new table starts at 0:
    // everything that is still here goes out once. `zone` is the time zone the
    // phone's step days were counted in. Step days that begin before
    // `complete_from_ms` may have lost rows to pruning; 0 is not known yet.
    // `revision` is for versions up to b281dc9, which cannot store anything
    // without it.
    ok &= exec(
        "CREATE TABLE IF NOT EXISTS phone_unsent ("
        "  category TEXT PRIMARY KEY,"
        "  from_ms INTEGER NOT NULL DEFAULT 0,"
        "  revision INTEGER NOT NULL DEFAULT 0,"
        "  zone TEXT,"
        "  complete_from_ms INTEGER NOT NULL DEFAULT 0"
        ")");
    ok &= exec(
        "INSERT OR IGNORE INTO phone_unsent (category) "
        "VALUES ('hr'), ('steps'), ('workout_sessions')");
    const auto addColumn = [this, &ok](const char *table, const char *column,
                                       const char *type) {
        if (!columnExists(QLatin1String(table), QLatin1String(column)))
            ok &= exec(QStringLiteral("ALTER TABLE %1 ADD COLUMN %2 %3")
                           .arg(QLatin1String(table), QLatin1String(column),
                                QLatin1String(type)).toUtf8().constData());
    };
    addColumn("phone_unsent", "revision", "INTEGER NOT NULL DEFAULT 0");
    addColumn("phone_unsent", "late_ms",
              "INTEGER NOT NULL DEFAULT 9223372036854775807");
    addColumn("phone_unsent", "after_id", "TEXT NOT NULL DEFAULT ''");
    // The from_ms that after_id belongs to: older versions move only from_ms.
    addColumn("phone_unsent", "after_ms", "INTEGER NOT NULL DEFAULT 0");
    // No step row is older than this unless another version stored it.
    addColumn("phone_unsent", "first_ms",
              "INTEGER NOT NULL DEFAULT 9223372036854775807");
    // Rows another version stored do not have these. The indexes hold only
    // such rows.
    addColumn("health_samples", "noted", "INTEGER NOT NULL DEFAULT 0");
    addColumn("workout_state", "noted_at", "INTEGER");
    // Not reason enough to stop recording: the next start tries again.
    if (ok && !takeOver())
        qWarning() << "HealthStore: cannot take over from another version";
    ok = ok &&
        exec("CREATE INDEX IF NOT EXISTS idx_sample_not_noted "
             "ON health_samples(noted) WHERE noted=0") &&
        exec("CREATE INDEX IF NOT EXISTS idx_workout_not_noted "
             "ON workout_state(noted_at) WHERE noted_at IS NOT updated_at");

    ok &= exec(
        "CREATE TABLE IF NOT EXISTS step_counter_state ("
        "  source TEXT PRIMARY KEY,"
        "  counter INTEGER NOT NULL,"
        "  hardware_counter INTEGER NOT NULL DEFAULT -1,"
        "  boot_id TEXT NOT NULL DEFAULT '',"
        "  source_ts INTEGER NOT NULL,"
        "  local_day TEXT NOT NULL,"
        "  updated_at INTEGER NOT NULL"
        ")");
    if (!columnExists(
            QStringLiteral("step_counter_state"),
            QStringLiteral("hardware_counter"))) {
        ok &= exec(
            "ALTER TABLE step_counter_state "
            "ADD COLUMN hardware_counter INTEGER NOT NULL DEFAULT -1");
    }
    if (!columnExists(
            QStringLiteral("step_counter_state"),
            QStringLiteral("boot_id"))) {
        ok &= exec(
            "ALTER TABLE step_counter_state "
            "ADD COLUMN boot_id TEXT NOT NULL DEFAULT ''");
    }

    return ok;
}

// Another version may have stored or pruned something since this one last ran,
// without a note of it that this one understands. Then everything goes out once
// more: the phone ignores what it has.
bool HealthStore::takeOver()
{
    const QDate today = QDate::currentDate();
    qint64 known = 0;
    qint64 oldest = 0;
    bool stored = false;
    bool pruned = false;
    sqlite3_stmt *stmt = nullptr;
    // Pruning takes the oldest first: with our oldest step row still there, no
    // later one is missing.
    if (sqlite3_prepare_v2(m_db,
            "SELECT complete_from_ms, (SELECT MIN(ts) FROM health_samples "
            "WHERE metric IN ('steps','steps_superseded') AND ts>=?), "
            "EXISTS(SELECT 1 FROM health_samples WHERE noted=0) OR "
            "EXISTS(SELECT 1 FROM workout_state "
            "WHERE noted_at IS NOT updated_at), "
            "first_ms<9223372036854775807 AND NOT EXISTS("
            "SELECT 1 FROM health_samples WHERE ts=first_ms "
            "AND metric IN ('steps','steps_superseded')) "
            "FROM phone_unsent WHERE category='steps'",
            -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    // As in dailySteps(): anything older has a wrong date.
    sqlite3_bind_int64(stmt, 1, today.addDays(-366).startOfDay()
                                    .toMSecsSinceEpoch());
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        known = sqlite3_column_int64(stmt, 0);
        oldest = sqlite3_column_int64(stmt, 1);
        stored = sqlite3_column_int(stmt, 2) != 0;
        pruned = sqlite3_column_int(stmt, 3) != 0;
    }
    sqlite3_finalize(stmt);
    if (known != 0 && !stored && !pruned)
        return true;
    if ((stored || pruned) && !exec("UPDATE phone_unsent SET from_ms=0, after_id='', "
                         "late_ms=9223372036854775807"))
        return false;
    qint64 from = known;
    const QDate day = QDateTime::fromMSecsSinceEpoch(oldest).date();
    const qint64 cutoff = QDateTime::currentMSecsSinceEpoch() -
        m_retentionDays * 86400000LL;
    // Older versions pruned to the minute: the oldest day may be a part of one,
    // if it began early enough.
    if (pruned || (known == 0 && oldest != 0 &&
                   day.startOfDay().toMSecsSinceEpoch() < cutoff)) {
        // With the clock behind, that waits for the next start.
        if (day > today)
            return true;
        const qint64 todayMs = today.startOfDay().toMSecsSinceEpoch();
        from = qMax(
            // One set by a clock that was ahead means nothing.
            known <= todayMs ? known : 0,
            oldest == 0 ? 1
                : qMin(day.addDays(1).startOfDay().toMSecsSinceEpoch(),
                       todayMs));
    } else if (known == 0) {
        from = 1;
    }
    const bool ok = exec("BEGIN IMMEDIATE") &&
        runUpdate("UPDATE phone_unsent SET complete_from_ms=? "
                  "WHERE category='steps'", [from](sqlite3_stmt *stmt) {
            sqlite3_bind_int64(stmt, 1, from);
        }) &&
        noteFirstStep() &&
        exec("UPDATE health_samples SET noted=1 WHERE noted=0") &&
        exec("UPDATE workout_state SET noted_at=updated_at "
             "WHERE noted_at IS NOT updated_at") &&
        exec("COMMIT");
    if (!ok)
        exec("ROLLBACK");
    return ok;
}

bool HealthStore::noteFirstStep()
{
    return exec("UPDATE phone_unsent SET first_ms=IFNULL((" FIRST_STEP "),"
                "9223372036854775807) WHERE category='steps'");
}

// ─── Write ──────────────────────────────────────────────────────────────────

bool HealthStore::writeSamples(const QVector<Sample> &samples)
{
    return writeSamplesInternal(samples, nullptr);
}

bool HealthStore::writeSamplesAndStepState(
    const QVector<Sample> &samples, const StepCounterState &state)
{
    if (!state.valid || state.source.isEmpty())
        return false;
    return writeSamplesInternal(samples, &state);
}

bool HealthStore::writeSamplesInternal(
    const QVector<Sample> &samples, const StepCounterState *state,
    const QString *receiptId)
{
    if (!m_db || (samples.isEmpty() && !state && !receiptId))
        return false;

    if (!exec("BEGIN TRANSACTION"))
        return false;

    bool insertedAll = true;
    if (!samples.isEmpty()) {
        if (!insertSampleRows(samples) || !noteUnsentSamples(samples)) {
            exec("ROLLBACK");
            return false;
        }
    }

    if (insertedAll && state) {
        sqlite3_stmt *stateStmt = nullptr;
        int rc = sqlite3_prepare_v2(m_db,
            "INSERT INTO step_counter_state "
            "(source, counter, hardware_counter, boot_id, source_ts, local_day, updated_at) "
            "VALUES (?, ?, ?, ?, ?, ?, ?) "
            "ON CONFLICT(source) DO UPDATE SET "
            "counter=excluded.counter, "
            "hardware_counter=excluded.hardware_counter, "
            "boot_id=excluded.boot_id, "
            "source_ts=excluded.source_ts, "
            "local_day=excluded.local_day, updated_at=excluded.updated_at",
            -1, &stateStmt, nullptr);
        if (rc != SQLITE_OK) {
            insertedAll = false;
        } else {
            QByteArray source = state->source.toUtf8();
            QByteArray day = state->localDay.toUtf8();
            sqlite3_bind_text(stateStmt, 1, source.constData(),
                              -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(stateStmt, 2, state->counter);
            sqlite3_bind_int64(stateStmt, 3, state->hardwareCounter);
            QByteArray bootId = state->bootId.toUtf8();
            sqlite3_bind_text(stateStmt, 4, bootId.constData(),
                              -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(stateStmt, 5, state->sourceTs);
            sqlite3_bind_text(stateStmt, 6, day.constData(),
                              -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(stateStmt, 7, state->updatedAt);
            rc = sqlite3_step(stateStmt);
            if (rc != SQLITE_DONE)
                insertedAll = false;
        }
        if (stateStmt)
            sqlite3_finalize(stateStmt);
    }

    if (insertedAll && receiptId) {
        sqlite3_stmt *receiptStmt = nullptr;
        if (sqlite3_prepare_v2(m_db,
                "INSERT INTO health_replay_receipts (journal_id, applied_at) "
                "VALUES (?, ?)", -1, &receiptStmt, nullptr) != SQLITE_OK) {
            insertedAll = false;
        } else {
            const QByteArray id = receiptId->toUtf8();
            sqlite3_bind_text(receiptStmt, 1, id.constData(), -1,
                              SQLITE_TRANSIENT);
            sqlite3_bind_int64(receiptStmt, 2,
                               QDateTime::currentMSecsSinceEpoch());
            insertedAll = sqlite3_step(receiptStmt) == SQLITE_DONE;
        }
        if (receiptStmt)
            sqlite3_finalize(receiptStmt);
    }

    if (!insertedAll) {
        exec("ROLLBACK");
        return false;
    }
    if (!exec("COMMIT")) {
        exec("ROLLBACK");
        return false;
    }

    qDebug() << "HealthStore: Wrote" << samples.size()
             << "samples" << (state ? "and step state" : "");
    return true;
}

bool HealthStore::insertSampleRows(const QVector<Sample> &samples)
{
    sqlite3_stmt *stmt = nullptr;
    int rc = sqlite3_prepare_v2(m_db,
        "INSERT INTO health_samples "
        "(ts, metric, value, quality, source, source_ts, metadata, "
        "workout_session_id, noted) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, 1)",
        -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        qWarning() << "HealthStore: prepare failed:"
                   << sqlite3_errmsg(m_db);
        return false;
    }

    bool ok = true;
    for (const Sample &s : samples) {
        sqlite3_bind_int64(stmt, 1, s.ts);
        sqlite3_bind_text(stmt, 2, s.metric.toUtf8().constData(),
                          -1, SQLITE_TRANSIENT);
        sqlite3_bind_double(stmt, 3, s.value);
        sqlite3_bind_int(stmt, 4, s.quality);
        const QString source = s.source.isEmpty()
            ? QStringLiteral("unknown") : s.source;
        sqlite3_bind_text(stmt, 5, source.toUtf8().constData(),
                          -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 6, s.sourceTs);
        if (s.metadata.isEmpty()) {
            sqlite3_bind_null(stmt, 7);
        } else {
            const QByteArray metadata =
                QJsonDocument(s.metadata).toJson(QJsonDocument::Compact);
            sqlite3_bind_text(stmt, 7, metadata.constData(),
                              -1, SQLITE_TRANSIENT);
        }
        if (s.workoutSessionId.isEmpty()) {
            sqlite3_bind_null(stmt, 8);
        } else {
            const QByteArray sessionId = s.workoutSessionId.toUtf8();
            sqlite3_bind_text(stmt, 8, sessionId.constData(),
                              -1, SQLITE_TRANSIENT);
        }

        rc = sqlite3_step(stmt);
        if (rc != SQLITE_DONE) {
            qWarning() << "HealthStore: insert failed:"
                       << sqlite3_errmsg(m_db);
            ok = false;
            break;
        }
        sqlite3_clear_bindings(stmt);
        sqlite3_reset(stmt);
    }
    sqlite3_finalize(stmt);
    return ok;
}

bool HealthStore::noteUnsentSamples(const QVector<Sample> &samples)
{
    for (const QString &metric : {QStringLiteral("hr"),
                                  QStringLiteral("steps")}) {
        qint64 oldest = kAllSent;
        for (const Sample &sample : samples) {
            if (sample.metric == metric)
                oldest = qMin(oldest, sample.ts);
        }
        if (oldest != kAllSent && !noteUnsent(metric, oldest))
            return false;
    }
    return true;
}

HealthStore::McuRangeResult HealthStore::importMcuRange(
    const QString &kind, qint64 fromMs, qint64 toMs,
    const QVector<Sample> &samples)
{
    McuRangeResult result;
    if (!m_db || toMs <= fromMs || samples.isEmpty())
        return result;

    QString metric;
    if (kind == QLatin1String("act"))
        metric = QStringLiteral("steps");
    else if (kind == QLatin1String("hr"))
        metric = QStringLiteral("hr");
    else if (kind == QLatin1String("sleep"))
        metric = QStringLiteral("mcu_sleep");
    else
        return result;

    const QByteArray metricUtf8 = metric.toUtf8();
    // Runs one statement over [fromMs, toMs) and reports the rows it changed.
    const auto runRange = [&](const char *sql, bool bindMetric,
                              int *changed) {
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
            return false;
        int index = 1;
        if (bindMetric)
            sqlite3_bind_text(stmt, index++, metricUtf8.constData(), -1,
                              SQLITE_STATIC);
        sqlite3_bind_int64(stmt, index++, fromMs);
        sqlite3_bind_int64(stmt, index, toMs);
        const bool ok = sqlite3_step(stmt) == SQLITE_DONE;
        if (ok && changed)
            *changed = sqlite3_changes(m_db);
        sqlite3_finalize(stmt);
        return ok;
    };

    if (!exec("BEGIN TRANSACTION"))
        return result;

    // What an earlier pull already imported, to tell what this one changes.
    QHash<qint64, double> known;
    sqlite3_stmt *select = nullptr;
    bool ok = sqlite3_prepare_v2(m_db,
        "SELECT ts,value FROM health_samples "
        "WHERE source='mcu_hist' AND metric=? AND ts>=? AND ts<?",
        -1, &select, nullptr) == SQLITE_OK;
    if (ok) {
        sqlite3_bind_text(select, 1, metricUtf8.constData(), -1,
                          SQLITE_STATIC);
        sqlite3_bind_int64(select, 2, fromMs);
        sqlite3_bind_int64(select, 3, toMs);
        while (sqlite3_step(select) == SQLITE_ROW)
            known.insert(sqlite3_column_int64(select, 0),
                         sqlite3_column_double(select, 1));
    }
    sqlite3_finalize(select);
    qint64 oldestChange = kAllSent;
    qint64 oldestNonZeroChange = kAllSent;
    const auto noteChange = [&](qint64 ts, double before, double after) {
        oldestChange = qMin(oldestChange, ts);
        if (before != 0 || after != 0)
            oldestNonZeroChange = qMin(oldestNonZeroChange, ts);
    };
    for (const Sample &sample : samples) {
        const auto before = known.constFind(sample.ts);
        if (before == known.cend())
            noteChange(sample.ts, 0, sample.value);
        else if (*before != sample.value)
            noteChange(sample.ts, *before, sample.value);
        known.remove(sample.ts);
    }
    for (auto gone = known.cbegin(); gone != known.cend(); ++gone)
        noteChange(gone.key(), *gone, 0);

    // The pull replaces what an earlier pull of the same minutes imported.
    ok = ok && runRange(
        "DELETE FROM health_samples "
        "WHERE source='mcu_hist' AND metric=? AND ts>=? AND ts<?",
        true, nullptr);
    ok = ok && insertSampleRows(samples);
    if (ok && kind == QLatin1String("act")) {
        // The MCU history and the SensorFW counter are one stream: SensorFW
        // only sees the steps taken while the AP was up. Where the MCU has
        // answered, its rows are the truth, so the overlapping Linux rows stop
        // counting. They are relabelled, never deleted.
        ok = runRange(
            "UPDATE health_samples SET metric='steps_superseded' "
            "WHERE metric='steps' AND source<>'mcu_hist' "
            "AND ts>=? AND ts<?", false, &result.superseded);
        // The days they counted in have another total now.
        if (result.superseded > 0)
            oldestChange = fromMs;
        // A BAND window whose steps were unknown is no longer unknown.
        ok = ok && runRange(
            "UPDATE health_samples SET metric='steps_gap_resolved' "
            "WHERE metric='steps_gap' AND ts>=? "
            "AND ts+CAST(value*1000 AS INTEGER)<=?", false,
            &result.gapsResolved);
    }
    if (ok && oldestChange != kAllSent)
        ok = noteUnsent(metric, oldestChange);
    // Minutes awake make no night, so a day of them costs nothing here.
    if (ok && kind == QLatin1String("sleep") &&
        oldestNonZeroChange != kAllSent)
        ok = storeSleepNights(oldestNonZeroChange);

    if (!ok || !exec("COMMIT")) {
        exec("ROLLBACK");
        return McuRangeResult();
    }
    result.ok = true;
    result.inserted = samples.size();
    return result;
}

bool HealthStore::storeSleepNights(qint64 changedMs)
{
    QDate firstDay;
    qint64 fromMs = 0;
    if (changedMs > 0) {
        firstDay = QDateTime::fromMSecsSinceEpoch(changedMs).date();
        fromMs = firstDay.addDays(-1).startOfDay().toMSecsSinceEpoch();
    }
    bool ok = true;
    const auto load = [&](const char *sql, qint64 from, qint64 to) {
        QVector<SleepNights::Sample> rows;
        sqlite3_stmt *stmt = nullptr;
        ok = ok && sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr)
                       == SQLITE_OK;
        if (!ok)
            return rows;
        sqlite3_bind_int64(stmt, 1, from);
        sqlite3_bind_int64(stmt, 2, to);
        int rc;
        while ((rc = sqlite3_step(stmt)) == SQLITE_ROW)
            rows.append({sqlite3_column_int64(stmt, 0),
                         sqlite3_column_double(stmt, 1)});
        ok = rc == SQLITE_DONE;
        sqlite3_finalize(stmt);
        return rows;
    };
    const auto minutes = load(
        "SELECT ts,value FROM health_samples WHERE metric='mcu_sleep' "
        "AND ts>=? AND ts<=? AND value IN (1,2) ORDER BY ts",
        fromMs, std::numeric_limits<qint64>::max());
    if (!ok || minutes.isEmpty())
        return ok;
    const auto heartRates = load(
        "SELECT ts,value FROM health_samples WHERE metric='hr' "
        "AND ts>=? AND ts<=? AND quality=0",
        minutes.first().first, minutes.last().first);

    const QString kind = QStringLiteral("sleep_session");
    for (const SleepNights::Night &night :
             SleepNights::fromMinutes(minutes, heartRates)) {
        const QDate day =
            QDateTime::fromMSecsSinceEpoch(night.endMs).date();
        // The start of an earlier night may not have been loaded.
        if (firstDay.isValid() && day < firstDay)
            continue;
        const QString sourceId = QStringLiteral("mcu-sleep-")
            + day.toString(Qt::ISODate);
        const QByteArray id = sourceId.toUtf8();
        const QByteArray destination =
            legacyDestinationId(kLegacyImportVersion, kind, sourceId).toUtf8();
        const QByteArray json = compactJson(SleepNights::payload(night));
        const QByteArray hash = sha256(json).toUtf8();
        // What an earlier pull saw of this night may have ended the day before.
        ok = ok && runUpdate(
            "DELETE FROM legacy_health_imports WHERE kind='sleep_session' "
            "AND source_path='mcu_hist' AND created_at>? AND created_at<=?",
            [&](sqlite3_stmt *stmt) {
            sqlite3_bind_int64(stmt, 1, night.startMs);
            sqlite3_bind_int64(stmt, 2, night.endMs);
        }) && runUpdate(
            "INSERT OR REPLACE INTO legacy_health_imports "
            "(migration_version,kind,source_id,source_hash,payload_hash,"
            "payload_json,destination_type,destination_id,status,source_path,"
            "source_sha256,batch_sha256,created_at,updated_at) "
            "VALUES (?1,'sleep_session',?2,?3,?3,?4,'sleep_session',?5,"
            "'accepted','mcu_hist',?3,?3,?6,?7)", [&](sqlite3_stmt *stmt) {
            sqlite3_bind_int(stmt, 1, kLegacyImportVersion);
            sqlite3_bind_text(stmt, 2, id.constData(), -1, SQLITE_STATIC);
            sqlite3_bind_text(stmt, 3, hash.constData(), -1, SQLITE_STATIC);
            sqlite3_bind_text(stmt, 4, json.constData(), -1, SQLITE_STATIC);
            sqlite3_bind_text(stmt, 5, destination.constData(), -1,
                              SQLITE_STATIC);
            sqlite3_bind_int64(stmt, 6, night.endMs);
            sqlite3_bind_int64(stmt, 7, QDateTime::currentMSecsSinceEpoch());
        });
    }
    return ok;
}

bool HealthStore::storeFirstSleepNights()
{
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db,
            "SELECT 1 FROM legacy_health_imports WHERE kind='sleep_session' "
            "AND source_path='mcu_hist' LIMIT 1",
            -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    const int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc == SQLITE_ROW)
        return true;
    if (rc != SQLITE_DONE || !exec("BEGIN IMMEDIATE"))
        return false;
    if (storeSleepNights(0) && exec("COMMIT"))
        return true;
    exec("ROLLBACK");
    return false;
}

bool HealthStore::replayReceiptExists(const QString &journalId,
                                      bool *failed) const
{
    *failed = true;
    if (!m_db)
        return false;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db,
            "SELECT 1 FROM health_replay_receipts WHERE journal_id = ?",
            -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    const QByteArray id = journalId.toUtf8();
    sqlite3_bind_text(stmt, 1, id.constData(), -1, SQLITE_TRANSIENT);
    const int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_ROW && rc != SQLITE_DONE)
        return false;
    *failed = false;
    return rc == SQLITE_ROW;
}

HealthStore::ReplayResult HealthStore::replayJournal(
    const QString &journalId, const QVector<Sample> &samples,
    const StepCounterState *state)
{
    if (journalId.isEmpty() ||
        (state && (!state->valid || state->source.isEmpty())))
        return ReplayResult::Failed;
    bool failed = false;
    if (replayReceiptExists(journalId, &failed))
        return ReplayResult::AlreadyApplied;
    if (failed)
        return ReplayResult::Failed;
    return writeSamplesInternal(samples, state, &journalId)
        ? ReplayResult::Applied : ReplayResult::Failed;
}

// ─── Read ───────────────────────────────────────────────────────────────────

QJsonArray HealthStore::querySamples(const QString &metric, qint64 fromTs, qint64 toTs,
                                     int maxResults) const
{
    QJsonArray result;
    if (!m_db) return result;

    sqlite3_stmt *stmt = nullptr;
    int rc = sqlite3_prepare_v2(m_db,
        "SELECT ts, value, quality, source, source_ts, metadata FROM health_samples "
        "WHERE metric = ? AND ts BETWEEN ? AND ? "
        "ORDER BY ts ASC LIMIT ?",
        -1, &stmt, nullptr);

    if (rc != SQLITE_OK) return result;

    sqlite3_bind_text(stmt, 1, metric.toUtf8().constData(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, fromTs);
    sqlite3_bind_int64(stmt, 3, toTs);
    sqlite3_bind_int(stmt, 4, maxResults);

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        QJsonObject obj;
        obj[QLatin1String("ts")] = (qint64)sqlite3_column_int64(stmt, 0);
        obj[QLatin1String("value")] = sqlite3_column_double(stmt, 1);
        obj[QLatin1String("quality")] = sqlite3_column_int(stmt, 2);
        obj[QLatin1String("source")] = QString::fromUtf8(
            reinterpret_cast<const char *>(sqlite3_column_text(stmt, 3)));
        obj[QLatin1String("source_ts")] =
            static_cast<qint64>(sqlite3_column_int64(stmt, 4));
        const char *metadata = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 5));
        if (metadata)
            obj[QLatin1String("metadata")] = QJsonDocument::fromJson(
                QByteArray(metadata)).object();
        result.append(obj);
    }

    sqlite3_finalize(stmt);
    return result;
}

QVector<HealthStore::Sample> HealthStore::heartRatePage(
    qint64 fromTs, qint64 toTs, int limit) const
{
    QVector<Sample> page;
    sqlite3_stmt *stmt = nullptr;
    // There is one reading for a timestamp: the one stored last. The phone
    // keeps them by time too, and a page can go on after its last one.
    if (m_db && sqlite3_prepare_v2(m_db,
            "SELECT ts, value, MAX(rowid) FROM health_samples "
            "WHERE metric='hr' AND ts BETWEEN ? AND ? "
            "GROUP BY ts ORDER BY ts LIMIT ?",
            -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(stmt, 1, fromTs);
        sqlite3_bind_int64(stmt, 2, toTs);
        sqlite3_bind_int(stmt, 3, limit);
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            Sample sample;
            sample.ts = sqlite3_column_int64(stmt, 0);
            sample.metric = QStringLiteral("hr");
            sample.value = sqlite3_column_double(stmt, 1);
            page.append(sample);
        }
    }
    sqlite3_finalize(stmt);
    return page;
}

QJsonArray HealthStore::dailySteps(qint64 fromTs) const
{
    QJsonArray days;
    if (!m_db)
        return days;

    const auto run = [this](const char *sql, qint64 from, qint64 to,
                            const std::function<void(sqlite3_stmt *)> &read) {
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(stmt, 1, from);
            sqlite3_bind_int64(stmt, 2, to);
            if (sqlite3_step(stmt) == SQLITE_ROW)
                read(stmt);
        }
        sqlite3_finalize(stmt);
    };
    const QDate today = QDate::currentDate();
    const auto startOf = [](const QDate &day) {
        return day.startOfDay().toMSecsSinceEpoch();
    };

    // Where pruning stopped. One set by a clock that was ahead means nothing.
    qint64 completeFrom = 0;
    run("SELECT complete_from_ms FROM phone_unsent WHERE category='steps' "
        "AND complete_from_ms BETWEEN ? AND ?", 1, startOf(today),
        [&completeFrom](sqlite3_stmt *stmt) {
        completeFrom = sqlite3_column_int64(stmt, 0);
    });
    // Retention is at most a year: anything older has a wrong date.
    qint64 oldest = 0;
    run("SELECT MIN(ts) FROM health_samples "
        "WHERE metric IN ('steps','steps_superseded') AND ts>=? AND ts<?",
        qMax(startOf(today.addDays(-366)), completeFrom),
        startOf(today.addDays(1)),
        [&oldest](sqlite3_stmt *stmt) {
        oldest = sqlite3_column_int64(stmt, 0);
    });
    if (oldest == 0)
        return days;
    QDate day = QDateTime::fromMSecsSinceEpoch(oldest).date();
    // In the time zone of now pruning may have cut it in two.
    if (startOf(day) < completeFrom)
        day = day.addDays(1);
    day = qMax(day, QDateTime::fromMSecsSinceEpoch(fromTs).date());
    for (; day <= today; day = day.addDays(1)) {
        run("SELECT COALESCE(SUM(value),0) FROM health_samples "
            "WHERE metric='steps' AND quality=0 AND ts>=? AND ts<?",
            startOf(day), startOf(day.addDays(1)),
            [&days, day](sqlite3_stmt *stmt) {
            days.append(QJsonObject{
                {QStringLiteral("date"), day.toString(Qt::ISODate)},
                {QStringLiteral("steps"),
                 qRound(sqlite3_column_double(stmt, 0))}});
        });
    }
    return days;
}

QJsonArray HealthStore::queryLatest(const QString &metric, int count) const
{
    QJsonArray result;
    if (!m_db) return result;

    sqlite3_stmt *stmt = nullptr;
    int rc = sqlite3_prepare_v2(m_db,
        "SELECT ts, value, quality, source, source_ts, metadata FROM health_samples "
        "WHERE metric = ? ORDER BY ts DESC LIMIT ?",
        -1, &stmt, nullptr);

    if (rc != SQLITE_OK) return result;

    sqlite3_bind_text(stmt, 1, metric.toUtf8().constData(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 2, count);

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        QJsonObject obj;
        obj[QLatin1String("ts")] = (qint64)sqlite3_column_int64(stmt, 0);
        obj[QLatin1String("value")] = sqlite3_column_double(stmt, 1);
        obj[QLatin1String("quality")] = sqlite3_column_int(stmt, 2);
        obj[QLatin1String("source")] = QString::fromUtf8(
            reinterpret_cast<const char *>(sqlite3_column_text(stmt, 3)));
        obj[QLatin1String("source_ts")] =
            static_cast<qint64>(sqlite3_column_int64(stmt, 4));
        const char *metadata = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 5));
        if (metadata)
            obj[QLatin1String("metadata")] = QJsonDocument::fromJson(
                QByteArray(metadata)).object();
        result.append(obj);
    }

    sqlite3_finalize(stmt);
    return result;
}

HealthStore::StepCounterState HealthStore::stepCounterState(const QString &source) const
{
    StepCounterState state;
    if (!m_db)
        return state;

    sqlite3_stmt *stmt = nullptr;
    const int rc = sqlite3_prepare_v2(m_db,
        "SELECT source, counter, hardware_counter, boot_id, source_ts, local_day, updated_at "
        "FROM step_counter_state WHERE source = ?",
        -1, &stmt, nullptr);
    if (rc != SQLITE_OK)
        return state;

    sqlite3_bind_text(stmt, 1, source.toUtf8().constData(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        state.valid = true;
        state.source = QString::fromUtf8(
            reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0)));
        state.counter = static_cast<qint64>(sqlite3_column_int64(stmt, 1));
        state.hardwareCounter =
            static_cast<qint64>(sqlite3_column_int64(stmt, 2));
        state.bootId = QString::fromUtf8(
            reinterpret_cast<const char *>(sqlite3_column_text(stmt, 3)));
        state.sourceTs = static_cast<qint64>(sqlite3_column_int64(stmt, 4));
        state.localDay = QString::fromUtf8(
            reinterpret_cast<const char *>(sqlite3_column_text(stmt, 5)));
        state.updatedAt = static_cast<qint64>(sqlite3_column_int64(stmt, 6));
    }
    sqlite3_finalize(stmt);
    return state;
}

bool HealthStore::setStepCounterState(const StepCounterState &state)
{
    if (!m_db || !state.valid || state.source.isEmpty())
        return false;

    sqlite3_stmt *stmt = nullptr;
    int rc = sqlite3_prepare_v2(m_db,
        "INSERT INTO step_counter_state "
        "(source, counter, hardware_counter, boot_id, source_ts, local_day, updated_at) "
        "VALUES (?, ?, ?, ?, ?, ?, ?) "
        "ON CONFLICT(source) DO UPDATE SET "
        "counter=excluded.counter, "
        "hardware_counter=excluded.hardware_counter, "
        "boot_id=excluded.boot_id, "
        "source_ts=excluded.source_ts, "
        "local_day=excluded.local_day, updated_at=excluded.updated_at",
        -1, &stmt, nullptr);
    if (rc != SQLITE_OK)
        return false;

    QByteArray source = state.source.toUtf8();
    QByteArray day = state.localDay.toUtf8();
    sqlite3_bind_text(stmt, 1, source.constData(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, state.counter);
    sqlite3_bind_int64(stmt, 3, state.hardwareCounter);
    QByteArray bootId = state.bootId.toUtf8();
    sqlite3_bind_text(stmt, 4, bootId.constData(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 5, state.sourceTs);
    sqlite3_bind_text(stmt, 6, day.constData(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 7, state.updatedAt);
    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return rc == SQLITE_DONE;
}

QJsonArray HealthStore::queryAggregated(const QString &metric, qint64 fromTs, qint64 toTs,
                                        int bucketMinutes) const
{
    QJsonArray result;
    if (!m_db) return result;

    qint64 bucketMs = (qint64)bucketMinutes * 60 * 1000;

    sqlite3_stmt *stmt = nullptr;
    int rc = sqlite3_prepare_v2(m_db,
        "SELECT (ts / ?) * ? AS bucket_ts, "
        "  MIN(value), MAX(value), AVG(value), COUNT(*) "
        "FROM health_samples "
        "WHERE metric = ? AND ts BETWEEN ? AND ? AND quality = 0 "
        "GROUP BY bucket_ts ORDER BY bucket_ts ASC",
        -1, &stmt, nullptr);

    if (rc != SQLITE_OK) return result;

    sqlite3_bind_int64(stmt, 1, bucketMs);
    sqlite3_bind_int64(stmt, 2, bucketMs);
    sqlite3_bind_text(stmt, 3, metric.toUtf8().constData(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 4, fromTs);
    sqlite3_bind_int64(stmt, 5, toTs);

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        QJsonObject obj;
        obj[QLatin1String("ts")] = (qint64)sqlite3_column_int64(stmt, 0);
        obj[QLatin1String("min")] = sqlite3_column_double(stmt, 1);
        obj[QLatin1String("max")] = sqlite3_column_double(stmt, 2);
        obj[QLatin1String("avg")] = sqlite3_column_double(stmt, 3);
        obj[QLatin1String("count")] = sqlite3_column_int(stmt, 4);
        result.append(obj);
    }

    sqlite3_finalize(stmt);
    return result;
}

QJsonObject HealthStore::locallyEstimatedSleepSession(
    qint64 generatedAtMs) const
{
    QJsonObject sleep;
    sleep[QStringLiteral("available")] = false;
    sleep[QStringLiteral("duration_minutes")] = 0;
    sleep[QStringLiteral("deep_minutes")] = 0;
    sleep[QStringLiteral("light_minutes")] = 0;
    sleep[QStringLiteral("rem_minutes")] = 0;
    sleep[QStringLiteral("awake_minutes")] = 0;
    sleep[QStringLiteral("still_minutes")] = 0;
    sleep[QStringLiteral("quality_score")] = 0;
    sleep[QStringLiteral("source")] = QStringLiteral("none");
    if (!m_db || generatedAtMs <= 0)
        return sleep;

    const qint64 lookbackFrom = generatedAtMs - kSleepLookbackMs;
    QVector<SleepMovementSlot> movementSlots;
    sqlite3_stmt *stmt = nullptr;
    int rc = sqlite3_prepare_v2(
        m_db,
        "SELECT ts,value FROM health_samples "
        "WHERE metric='movement' AND quality=0 AND ts>=? AND ts<=? "
        "ORDER BY ts ASC",
        -1, &stmt, nullptr);
    if (rc == SQLITE_OK) {
        sqlite3_bind_int64(stmt, 1, lookbackFrom);
        sqlite3_bind_int64(stmt, 2, generatedAtMs);
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const qint64 ts = sqlite3_column_int64(stmt, 0);
            const int state =
                qRound(sqlite3_column_double(stmt, 1));
            if ((state != 1 && state != 2)
                    || !withinSleepNightWindow(ts))
                continue;
            movementSlots.append(SleepMovementSlot{ts, state});
        }
    }
    sqlite3_finalize(stmt);

    if (movementSlots.size() < kSleepMinSamples)
        return sleep; // not enough movement data to estimate anything

    // Scan for contiguous runs of mostly-still movementSlots. A single isolated
    // "active" slot inside a run is treated as brief restlessness and does
    // not end it; two or more consecutive active movementSlots close the run.
    auto scoreRun = [&](int start, int end, int *stillMinutesOut,
                         int *restlessMinutesOut) -> double {
        if (end <= start)
            return -1.0;
        qint64 stillMs = 0;
        qint64 restlessMs = 0;
        int stillCount = 0;
        for (int i = start; i < end; ++i) {
            const qint64 gapMs = qMin<qint64>(
                movementSlots[i + 1].ts - movementSlots[i].ts, 20 * 60 * 1000);
            if (movementSlots[i].state == 1) {
                stillMs += gapMs;
                ++stillCount;
            } else {
                restlessMs += gapMs;
            }
        }
        const int total = end - start;
        const double ratio =
            total > 0 ? double(stillCount) / total : 0.0;
        const qint64 spanMinutes =
            (movementSlots[end].ts - movementSlots[start].ts) / 60000;
        if (ratio < kSleepMinStillRatio
                || spanMinutes < kSleepMinRunMinutes)
            return -1.0;
        *stillMinutesOut = int(stillMs / 60000);
        *restlessMinutesOut = int(restlessMs / 60000);
        return ratio * double(spanMinutes);
    };

    int bestStart = -1;
    int bestEnd = -1;
    double bestScore = -1.0;
    int bestStillMinutes = 0;
    int bestRestlessMinutes = 0;
    auto considerRun = [&](int start, int end) {
        int stillMinutes = 0;
        int restlessMinutes = 0;
        const double score =
            scoreRun(start, end, &stillMinutes, &restlessMinutes);
        if (score > bestScore) {
            bestScore = score;
            bestStart = start;
            bestEnd = end;
            bestStillMinutes = stillMinutes;
            bestRestlessMinutes = restlessMinutes;
        }
    };
    int runStart = 0;
    int consecutiveActive = 0;
    for (int i = 0; i < movementSlots.size(); ++i) {
        // Hours without data are unknown, not sleep.
        if (i > runStart
                && movementSlots[i].ts - movementSlots[i - 1].ts
                    > kSleepMaxGapMs) {
            considerRun(runStart, i - 1 - consecutiveActive);
            runStart = i;
            consecutiveActive = 0;
        }
        if (movementSlots[i].state != 2) {
            consecutiveActive = 0;
            continue;
        }
        ++consecutiveActive;
        if (consecutiveActive < 2)
            continue;
        considerRun(runStart, i - consecutiveActive);
        runStart = i + 1;
        consecutiveActive = 0;
    }
    considerRun(runStart, movementSlots.size() - 1 - consecutiveActive);

    if (bestStart < 0 || bestEnd <= bestStart)
        return sleep;

    const qint64 startTs = movementSlots[bestStart].ts;
    const qint64 endTs = movementSlots[bestEnd].ts;
    const int durationMinutes = int((endTs - startTs) / 60000);
    const double qualityScore = durationMinutes > 0
        ? qBound(0.0,
              100.0 * double(bestStillMinutes) / double(durationMinutes),
              100.0)
        : 0.0;

    sleep[QStringLiteral("available")] = true;
    sleep[QStringLiteral("duration_minutes")] = durationMinutes;
    sleep[QStringLiteral("still_minutes")] = bestStillMinutes;
    sleep[QStringLiteral("awake_minutes")] = bestRestlessMinutes;
    sleep[QStringLiteral("quality_score")] = qRound(qualityScore);
    sleep[QStringLiteral("start_ts_ms")] = static_cast<double>(startTs);
    sleep[QStringLiteral("end_ts_ms")] = static_cast<double>(endTs);
    sleep[QStringLiteral("recorded_at_ms")] =
        static_cast<double>(generatedAtMs);
    sleep[QStringLiteral("source")] = QStringLiteral("local_estimate");
    sleep[QStringLiteral("method")] = QStringLiteral("movement_proxy");
    return sleep;
}

QJsonObject HealthStore::dailyHealthSummary(
    qint64 fromTs, qint64 toTs, qint64 generatedAtMs) const
{
    QJsonObject result;
    result[QStringLiteral("version")] = 1;
    result[QStringLiteral("from_ts_ms")] =
        static_cast<double>(fromTs);
    result[QStringLiteral("to_ts_ms")] =
        static_cast<double>(toTs);
    result[QStringLiteral("generated_at_ms")] =
        static_cast<double>(generatedAtMs);
    result[QStringLiteral("available")] = false;
    if (!m_db || fromTs <= 0 || toTs <= fromTs)
        return result;

    QJsonObject steps;
    steps[QStringLiteral("available")] = false;
    steps[QStringLiteral("total")] = 0;
    steps[QStringLiteral("sample_count")] = 0;
    steps[QStringLiteral("latest_ts_ms")] = 0;
    sqlite3_stmt *stepsStmt = nullptr;
    int rc = sqlite3_prepare_v2(
        m_db,
        "SELECT COUNT(*),COALESCE(SUM(value),0),COALESCE(MAX(ts),0) "
        "FROM health_samples "
        "WHERE metric='steps' AND quality=0 AND ts>=? AND ts<?",
        -1, &stepsStmt, nullptr);
    if (rc == SQLITE_OK) {
        sqlite3_bind_int64(stepsStmt, 1, fromTs);
        sqlite3_bind_int64(stepsStmt, 2, toTs);
        if (sqlite3_step(stepsStmt) == SQLITE_ROW) {
            const int sampleCount =
                sqlite3_column_int(stepsStmt, 0);
            const double total =
                sqlite3_column_double(stepsStmt, 1);
            const qint64 latestTs =
                sqlite3_column_int64(stepsStmt, 2);
            steps[QStringLiteral("sample_count")] = sampleCount;
            steps[QStringLiteral("total")] =
                qMax(0.0, total);
            steps[QStringLiteral("latest_ts_ms")] =
                static_cast<double>(latestTs);
            steps[QStringLiteral("available")] =
                sampleCount > 0 && latestTs > 0;
        }
    }
    sqlite3_finalize(stepsStmt);

    // Seconds the AP was off in BAND without an MCU step total: the steps for
    // that time are unknown, not zero.
    steps[QStringLiteral("gap_seconds")] = 0;
    steps[QStringLiteral("gap_windows")] = 0;
    sqlite3_stmt *gapStmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "SELECT COUNT(*),COALESCE(SUM(value),0) "
            "FROM health_samples "
            "WHERE metric='steps_gap' AND ts>=? AND ts<?",
            -1, &gapStmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(gapStmt, 1, fromTs);
        sqlite3_bind_int64(gapStmt, 2, toTs);
        if (sqlite3_step(gapStmt) == SQLITE_ROW) {
            steps[QStringLiteral("gap_windows")] =
                sqlite3_column_int(gapStmt, 0);
            steps[QStringLiteral("gap_seconds")] =
                qMax(0.0, sqlite3_column_double(gapStmt, 1));
        }
    }
    sqlite3_finalize(gapStmt);
    result[QStringLiteral("steps")] = steps;

    QJsonObject heartRate;
    heartRate[QStringLiteral("available")] = false;
    heartRate[QStringLiteral("bpm")] = 0;
    heartRate[QStringLiteral("quality")] = -1;
    heartRate[QStringLiteral("ts_ms")] = 0;
    heartRate[QStringLiteral("source")] =
        QStringLiteral("powerd");
    sqlite3_stmt *hrStmt = nullptr;
    rc = sqlite3_prepare_v2(
        m_db,
        "SELECT value,quality,source,source_ts,ts "
        "FROM health_samples "
        "WHERE metric='hr' AND quality=0 AND ts>0 AND value>0 "
        "ORDER BY ts DESC LIMIT 1",
        -1, &hrStmt, nullptr);
    if (rc == SQLITE_OK
            && sqlite3_step(hrStmt) == SQLITE_ROW) {
        const double bpm = sqlite3_column_double(hrStmt, 0);
        const qint64 sourceTs =
            sqlite3_column_int64(hrStmt, 3);
        const qint64 timestamp =
            sqlite3_column_int64(hrStmt, 4);
        if (qIsFinite(bpm) && bpm > 0.0 && timestamp > 0) {
            heartRate[QStringLiteral("available")] = true;
            heartRate[QStringLiteral("bpm")] =
                qRound(bpm);
            heartRate[QStringLiteral("quality")] =
                sqlite3_column_int(hrStmt, 1);
            heartRate[QStringLiteral("source")] =
                QString::fromUtf8(
                    reinterpret_cast<const char *>(
                        sqlite3_column_text(hrStmt, 2)));
            heartRate[QStringLiteral("source_ts_ms")] =
                static_cast<double>(sourceTs);
            heartRate[QStringLiteral("ts_ms")] =
                static_cast<double>(timestamp);
        }
    }
    sqlite3_finalize(hrStmt);
    result[QStringLiteral("heart_rate")] = heartRate;

    QJsonObject activity;
    activity[QStringLiteral("available")] = false;
    activity[QStringLiteral("recent_steps")] = 0;
    activity[QStringLiteral("sample_count")] = 0;
    activity[QStringLiteral("window_ms")] = 10 * 60 * 1000;
    const qint64 activityFrom =
        qMax(fromTs, generatedAtMs - 10 * 60 * 1000LL);
    sqlite3_stmt *activityStmt = nullptr;
    rc = sqlite3_prepare_v2(
        m_db,
        "SELECT COUNT(*),COALESCE(SUM(value),0),COALESCE(MAX(ts),0) "
        "FROM health_samples "
        "WHERE metric='steps' AND quality=0 AND ts>=? AND ts<=?",
        -1, &activityStmt, nullptr);
    if (rc == SQLITE_OK) {
        sqlite3_bind_int64(activityStmt, 1, activityFrom);
        sqlite3_bind_int64(activityStmt, 2, generatedAtMs);
        if (sqlite3_step(activityStmt) == SQLITE_ROW) {
            const int sampleCount =
                sqlite3_column_int(activityStmt, 0);
            const int recentSteps =
                qMax(0, qRound(
                    sqlite3_column_double(activityStmt, 1)));
            const qint64 latestTs =
                sqlite3_column_int64(activityStmt, 2);
            activity[QStringLiteral("sample_count")] =
                sampleCount;
            activity[QStringLiteral("recent_steps")] =
                recentSteps;
            activity[QStringLiteral("latest_ts_ms")] =
                static_cast<double>(latestTs);
            activity[QStringLiteral("available")] =
                sampleCount > 0 && latestTs > 0
                && recentSteps > 0;
        }
    }
    sqlite3_finalize(activityStmt);
    result[QStringLiteral("activity")] = activity;

    QJsonObject sleep;
    sleep[QStringLiteral("available")] = false;
    sleep[QStringLiteral("duration_minutes")] = 0;
    sleep[QStringLiteral("deep_minutes")] = 0;
    sleep[QStringLiteral("light_minutes")] = 0;
    sleep[QStringLiteral("rem_minutes")] = 0;
    sleep[QStringLiteral("awake_minutes")] = 0;
    sleep[QStringLiteral("still_minutes")] = 0;
    sleep[QStringLiteral("quality_score")] = 0;
    sleep[QStringLiteral("source")] = QStringLiteral("none");
    qint64 latestSleepEndMs = -1;
    sqlite3_stmt *sleepStmt = nullptr;
    rc = sqlite3_prepare_v2(
        m_db,
        "SELECT payload_json,created_at,source_path "
        "FROM legacy_health_imports "
        "WHERE kind='sleep_session' AND status='accepted' "
        "ORDER BY created_at DESC LIMIT 100",
        -1, &sleepStmt, nullptr);
    if (rc == SQLITE_OK) {
        while (sqlite3_step(sleepStmt) == SQLITE_ROW) {
            const QJsonDocument payload =
                QJsonDocument::fromJson(
                    QByteArray(
                        reinterpret_cast<const char *>(
                            sqlite3_column_text(
                                sleepStmt, 0))));
            if (!payload.isObject())
                continue;
            const QJsonObject value = payload.object();
            const int duration =
                value.value(
                    QStringLiteral("duration_minutes"))
                    .toInt();
            const qint64 endSeconds =
                value.value(
                    QStringLiteral("end_time")).toVariant()
                    .toLongLong();
            const qint64 startSeconds =
                value.value(
                    QStringLiteral("start_time")).toVariant()
                    .toLongLong();
            const qint64 sessionEndMs =
                endSeconds > 0
                    ? endSeconds * 1000
                    : startSeconds > 0
                        ? startSeconds * 1000
                        : sqlite3_column_int64(sleepStmt, 1);
            const qint64 recordEndMs =
                qMax<qint64>(
                    sqlite3_column_int64(sleepStmt, 1),
                    sessionEndMs);
            // An old night must not hide the estimate for this one.
            if (duration <= 0 || recordEndMs < latestSleepEndMs
                    || sessionEndMs < generatedAtMs - kSleepLookbackMs)
                continue;
            latestSleepEndMs = recordEndMs;
            sleep[QStringLiteral("available")] = true;
            sleep[QStringLiteral("duration_minutes")] =
                duration;
            sleep[QStringLiteral("deep_minutes")] =
                qMax(0, value.value(
                    QStringLiteral("deep_minutes")).toInt());
            sleep[QStringLiteral("light_minutes")] =
                qMax(0, value.value(
                    QStringLiteral("light_minutes")).toInt());
            sleep[QStringLiteral("rem_minutes")] =
                qMax(0, value.value(
                    QStringLiteral("rem_minutes")).toInt());
            sleep[QStringLiteral("awake_minutes")] =
                qMax(0, value.value(
                    QStringLiteral("awake_minutes")).toInt());
            sleep[QStringLiteral("quality_score")] =
                qBound(0.0, value.value(
                    QStringLiteral("quality_score"))
                    .toDouble(), 100.0);
            sleep[QStringLiteral("start_ts_ms")] =
                static_cast<double>(
                    startSeconds * 1000);
            sleep[QStringLiteral("end_ts_ms")] =
                static_cast<double>(
                    endSeconds * 1000);
            sleep[QStringLiteral("recorded_at_ms")] =
                static_cast<double>(recordEndMs);
            sleep[QStringLiteral("source")] =
                qstrcmp(reinterpret_cast<const char *>(
                            sqlite3_column_text(sleepStmt, 2)),
                        "mcu_hist") == 0
                    ? QStringLiteral("sensor_hub")
                    : QStringLiteral("legacy_import");
        }
    }
    sqlite3_finalize(sleepStmt);
    if (!sleep.value(QStringLiteral("available")).toBool()) {
        const QJsonObject estimated =
            locallyEstimatedSleepSession(generatedAtMs);
        if (estimated.value(QStringLiteral("available")).toBool())
            sleep = estimated;
    }
    result[QStringLiteral("sleep")] = sleep;
    result[QStringLiteral("available")] =
        steps.value(QStringLiteral("available")).toBool()
        || heartRate.value(
            QStringLiteral("available")).toBool()
        || activity.value(
            QStringLiteral("available")).toBool()
        || sleep.value(
            QStringLiteral("available")).toBool();
    return result;
}

// ─── Sessions ───────────────────────────────────────────────────────────────

qint64 HealthStore::startSession(const QString &type)
{
    if (!m_db) return -1;

    qint64 now = QDateTime::currentMSecsSinceEpoch();

    sqlite3_stmt *stmt = nullptr;
    int rc = sqlite3_prepare_v2(m_db,
        "INSERT INTO health_sessions (type, start_ts) VALUES (?, ?)",
        -1, &stmt, nullptr);

    if (rc != SQLITE_OK) return -1;

    sqlite3_bind_text(stmt, 1, type.toUtf8().constData(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, now);

    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE) return -1;

    return sqlite3_last_insert_rowid(m_db);
}

bool HealthStore::endSession(qint64 sessionId, const QJsonObject &metadata)
{
    if (!m_db) return false;

    qint64 now = QDateTime::currentMSecsSinceEpoch();
    QByteArray metaJson = QJsonDocument(metadata).toJson(QJsonDocument::Compact);

    sqlite3_stmt *stmt = nullptr;
    int rc = sqlite3_prepare_v2(m_db,
        "UPDATE health_sessions SET end_ts = ?, metadata = ? WHERE id = ?",
        -1, &stmt, nullptr);

    if (rc != SQLITE_OK) return false;

    sqlite3_bind_int64(stmt, 1, now);
    sqlite3_bind_text(stmt, 2, metaJson.constData(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, sessionId);

    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    return rc == SQLITE_DONE;
}

QJsonArray HealthStore::querySessions(const QString &type, qint64 fromTs, qint64 toTs) const
{
    QJsonArray result;
    if (!m_db) return result;

    sqlite3_stmt *stmt = nullptr;
    int rc = sqlite3_prepare_v2(m_db,
        "SELECT id, type, start_ts, end_ts, metadata FROM health_sessions "
        "WHERE type = ? AND start_ts BETWEEN ? AND ? "
        "ORDER BY start_ts DESC",
        -1, &stmt, nullptr);

    if (rc != SQLITE_OK) return result;

    sqlite3_bind_text(stmt, 1, type.toUtf8().constData(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, fromTs);
    sqlite3_bind_int64(stmt, 3, toTs);

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        QJsonObject obj;
        obj[QLatin1String("id")] = (qint64)sqlite3_column_int64(stmt, 0);
        obj[QLatin1String("type")] = QString::fromUtf8(
            (const char *)sqlite3_column_text(stmt, 1));
        obj[QLatin1String("start_ts")] = (qint64)sqlite3_column_int64(stmt, 2);
        if (sqlite3_column_type(stmt, 3) != SQLITE_NULL) {
            obj[QLatin1String("end_ts")] = (qint64)sqlite3_column_int64(stmt, 3);
        }
        const char *meta = (const char *)sqlite3_column_text(stmt, 4);
        if (meta) {
            obj[QLatin1String("metadata")] = QJsonDocument::fromJson(
                QByteArray(meta)).object();
        }
        result.append(obj);
    }

    sqlite3_finalize(stmt);
    return result;
}

bool HealthStore::saveWorkoutState(const QJsonObject &state)
{
    const QString sessionId =
        state.value(QStringLiteral("session_id")).toString();
    if (!m_db || sessionId.isEmpty())
        return false;

    sqlite3_stmt *stmt = nullptr;
    const int rc = sqlite3_prepare_v2(m_db,
        "INSERT INTO workout_state "
        "(session_id, active, paused, status, workout_type, profile_id, "
        "previous_profile_id, start_ts, last_heartbeat, updated_at, state_json, "
        "noted_at) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?10) "
        "ON CONFLICT(session_id) DO UPDATE SET "
        "active=excluded.active, paused=excluded.paused, "
        "status=excluded.status, workout_type=excluded.workout_type, "
        "profile_id=excluded.profile_id, "
        "previous_profile_id=excluded.previous_profile_id, "
        "start_ts=excluded.start_ts, last_heartbeat=excluded.last_heartbeat, "
        "updated_at=excluded.updated_at, state_json=excluded.state_json, "
        "noted_at=excluded.noted_at",
        -1, &stmt, nullptr);
    if (rc != SQLITE_OK)
        return false;

    const QByteArray session = sessionId.toUtf8();
    const QByteArray status =
        state.value(QStringLiteral("status")).toString(
            QStringLiteral("unknown")).toUtf8();
    const QByteArray type =
        state.value(QStringLiteral("workout_type")).toString().toUtf8();
    const QByteArray profile =
        state.value(QStringLiteral("profile_id")).toString().toUtf8();
    const QByteArray previous =
        state.value(QStringLiteral("previous_profile_id")).toString().toUtf8();
    const QByteArray json =
        QJsonDocument(state).toJson(QJsonDocument::Compact);

    sqlite3_bind_text(stmt, 1, session.constData(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 2, state.value(QStringLiteral("active")).toBool());
    sqlite3_bind_int(stmt, 3, state.value(QStringLiteral("paused")).toBool());
    sqlite3_bind_text(stmt, 4, status.constData(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, type.constData(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 6, profile.constData(), -1, SQLITE_TRANSIENT);
    if (previous.isEmpty())
        sqlite3_bind_null(stmt, 7);
    else
        sqlite3_bind_text(stmt, 7, previous.constData(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 8, state.value(
        QStringLiteral("start_timestamp_ms")).toVariant().toLongLong());
    sqlite3_bind_int64(stmt, 9, state.value(
        QStringLiteral("last_heartbeat")).toVariant().toLongLong());
    sqlite3_bind_int64(stmt, 10, state.value(
        QStringLiteral("updated_at_ms")).toVariant().toLongLong());
    sqlite3_bind_text(stmt, 11, json.constData(), -1, SQLITE_TRANSIENT);

    // Noted first: better sent once too often than never.
    const bool ok = (state.value(QStringLiteral("active")).toBool() ||
                     noteUnsent(QStringLiteral("workout_sessions"),
                                state.value(QStringLiteral("updated_at_ms"))
                                    .toVariant().toLongLong())) &&
        sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return ok;
}

QJsonObject HealthStore::latestUnfinishedWorkoutState() const
{
    QJsonObject result;
    if (!m_db)
        return result;

    sqlite3_stmt *stmt = nullptr;
    const int rc = sqlite3_prepare_v2(m_db,
        "SELECT state_json FROM workout_state "
        "WHERE active = 1 OR status IN ('starting', 'resuming', 'stopping') "
        "ORDER BY updated_at DESC LIMIT 1",
        -1, &stmt, nullptr);
    if (rc != SQLITE_OK)
        return result;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        const char *json = reinterpret_cast<const char *>(
            sqlite3_column_text(stmt, 0));
        if (json)
            result = QJsonDocument::fromJson(QByteArray(json)).object();
    }
    sqlite3_finalize(stmt);
    return result;
}

QJsonArray HealthStore::recentWorkouts(int limit) const
{
    QJsonArray result;
    if (!m_db || limit <= 0)
        return result;

    const int boundedLimit =
        qBound(1, limit, MAX_WORKOUT_READ_RESULTS);
    sqlite3_stmt *stmt = nullptr;
    const int rc = sqlite3_prepare_v2(m_db,
        "SELECT state_json FROM workout_state "
        "WHERE active = 0 AND status IN "
        "('completed', 'completed_after_restart', 'stale_finalized') "
        "ORDER BY updated_at DESC LIMIT ?",
        -1, &stmt, nullptr);
    if (rc != SQLITE_OK)
        return result;
    sqlite3_bind_int(stmt, 1, MAX_WORKOUT_READ_RESULTS);
    QSet<QString> sourceIdentities;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const char *json = reinterpret_cast<const char *>(
            sqlite3_column_text(stmt, 0));
        if (!json)
            continue;
        const QJsonObject workout =
            QJsonDocument::fromJson(QByteArray(json)).object();
        const QString identity =
            workout.value(
                QStringLiteral("legacy_source_id")).toString();
        if (!identity.isEmpty()) {
            if (sourceIdentities.contains(identity))
                continue;
            sourceIdentities.insert(identity);
        }
        result.append(workout);
        if (result.size() >= boundedLimit)
            break;
    }
    sqlite3_finalize(stmt);
    return result;
}

void HealthStore::visitStoredWorkouts(
    qint64 fromMs, const QString &afterId, qint64 toMs,
    const std::function<bool(const StoredWorkout &)> &visitor) const
{
    sqlite3_stmt *stmt = nullptr;
    const QByteArray after = afterId.toUtf8();
    if (m_db && sqlite3_prepare_v2(m_db,
            "SELECT updated_at, session_id, state_json FROM workout_state "
            "WHERE active = 0 AND status IN "
            "('completed', 'completed_after_restart', 'stale_finalized') "
            "AND updated_at BETWEEN ?1 AND ?2 "
            "AND (updated_at > ?1 OR session_id > ?3) "
            "ORDER BY updated_at, session_id",
            -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(stmt, 1, fromMs);
        sqlite3_bind_int64(stmt, 2, toMs);
        sqlite3_bind_text(stmt, 3, after.constData(), -1, SQLITE_STATIC);
        bool more = true;
        while (more && sqlite3_step(stmt) == SQLITE_ROW) {
            StoredWorkout workout;
            workout.storedMs = sqlite3_column_int64(stmt, 0);
            workout.id = QString::fromUtf8(reinterpret_cast<const char *>(
                sqlite3_column_text(stmt, 1)));
            workout.state = QJsonDocument::fromJson(QByteArray(
                reinterpret_cast<const char *>(
                    sqlite3_column_text(stmt, 2)))).object();
            more = visitor(workout);
        }
    }
    sqlite3_finalize(stmt);
}

QJsonObject HealthStore::workoutDetails(
    const QString &sessionId, int maxResults) const
{
    const int boundedMax = qBound(
        1, maxResults, MAX_WORKOUT_READ_RESULTS);
    auto failure = [boundedMax](
                       const QString &error, bool retryable) {
        QJsonObject reply;
        reply[QStringLiteral("found")] = false;
        reply[QStringLiteral("error")] = error;
        reply[QStringLiteral("retryable")] = retryable;
        reply[QStringLiteral("truncated")] = false;
        reply[QStringLiteral("max_results")] = boundedMax;
        return reply;
    };
    if (sessionId.trimmed().isEmpty() || sessionId.size() > 128)
        return failure(QStringLiteral("invalid_session_id"), false);
    if (!m_db)
        return failure(QStringLiteral("health_store_unavailable"), true);

    sqlite3_stmt *workoutStmt = nullptr;
    int rc = sqlite3_prepare_v2(
        m_db,
        "SELECT state_json FROM workout_state "
        "WHERE session_id = ? LIMIT 1",
        -1, &workoutStmt, nullptr);
    if (rc != SQLITE_OK)
        return failure(QStringLiteral("workout_query_failed"), true);
    const QByteArray session = sessionId.toUtf8();
    sqlite3_bind_text(
        workoutStmt, 1, session.constData(), -1, SQLITE_TRANSIENT);
    rc = sqlite3_step(workoutStmt);
    if (rc == SQLITE_DONE) {
        sqlite3_finalize(workoutStmt);
        return failure(QStringLiteral("not_found"), false);
    }
    if (rc != SQLITE_ROW) {
        sqlite3_finalize(workoutStmt);
        return failure(QStringLiteral("workout_query_failed"), true);
    }
    const char *stateText =
        reinterpret_cast<const char *>(sqlite3_column_text(workoutStmt, 0));
    if (!stateText) {
        sqlite3_finalize(workoutStmt);
        return failure(QStringLiteral("workout_state_invalid"), true);
    }
    QJsonParseError stateError;
    const QJsonDocument stateDocument = QJsonDocument::fromJson(
        QByteArray(stateText), &stateError);
    sqlite3_finalize(workoutStmt);
    if (stateError.error != QJsonParseError::NoError ||
        !stateDocument.isObject() ||
        stateDocument.object().isEmpty()) {
        return failure(QStringLiteral("workout_state_invalid"), true);
    }
    const QJsonObject workout = stateDocument.object();

    sqlite3_stmt *sampleStmt = nullptr;
    rc = sqlite3_prepare_v2(
        m_db,
        "SELECT metric, ts, value, quality, source, source_ts, metadata "
        "FROM health_samples "
        "WHERE workout_session_id = ? "
        "AND metric IN ('hr', 'workout_steps', "
        "              'workout_import_sample', 'gps', 'barometer') "
        "ORDER BY ts DESC, rowid DESC LIMIT ?",
        -1, &sampleStmt, nullptr);
    if (rc != SQLITE_OK)
        return failure(QStringLiteral("workout_samples_query_failed"), true);
    sqlite3_bind_text(
        sampleStmt, 1, session.constData(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(sampleStmt, 2, boundedMax + 1);

    struct SampleRow {
        QString metric;
        QJsonObject sample;
    };
    QVector<SampleRow> rows;
    bool truncated = false;
    while ((rc = sqlite3_step(sampleStmt)) == SQLITE_ROW) {
        if (rows.size() >= boundedMax) {
            truncated = true;
            continue;
        }
        SampleRow row;
        row.metric = QString::fromUtf8(
            reinterpret_cast<const char *>(
                sqlite3_column_text(sampleStmt, 0)));
        row.sample[QStringLiteral("ts")] =
            static_cast<qint64>(sqlite3_column_int64(sampleStmt, 1));
        row.sample[QStringLiteral("value")] =
            sqlite3_column_double(sampleStmt, 2);
        row.sample[QStringLiteral("quality")] =
            sqlite3_column_int(sampleStmt, 3);
        const char *source =
            reinterpret_cast<const char *>(
                sqlite3_column_text(sampleStmt, 4));
        row.sample[QStringLiteral("source")] =
            source ? QString::fromUtf8(source) : QString();
        row.sample[QStringLiteral("source_ts")] =
            static_cast<qint64>(sqlite3_column_int64(sampleStmt, 5));
        const char *metadata =
            reinterpret_cast<const char *>(
                sqlite3_column_text(sampleStmt, 6));
        if (metadata) {
            QJsonParseError metadataError;
            const QJsonDocument metadataDocument =
                QJsonDocument::fromJson(
                    QByteArray(metadata), &metadataError);
            if (metadataError.error == QJsonParseError::NoError &&
                metadataDocument.isObject()) {
                row.sample[QStringLiteral("metadata")] =
                    metadataDocument.object();
            } else {
                row.sample[QStringLiteral("metadata_error")] =
                    QStringLiteral("invalid_json");
            }
        }
        rows.append(row);
    }
    sqlite3_finalize(sampleStmt);
    if (rc != SQLITE_DONE)
        return failure(QStringLiteral("workout_samples_query_failed"), true);

    QJsonArray heartRate;
    QJsonArray steps;
    QJsonArray gps;
    QJsonArray barometer;
    QJsonArray raw;
    for (int i = rows.size() - 1; i >= 0; --i) {
        const SampleRow &row = rows.at(i);
        if (row.metric == QLatin1String("hr"))
            heartRate.append(row.sample);
        else if (row.metric == QLatin1String("workout_steps"))
            steps.append(row.sample);
        else if (row.metric == QLatin1String("gps")) {
            gps.append(row.sample);
            raw.append(row.sample);
        } else if (row.metric == QLatin1String("barometer"))
            barometer.append(row.sample);
        else if (row.metric == QLatin1String("workout_import_sample"))
            raw.append(row.sample);
    }

    if (!workout.value(
            QStringLiteral("legacy_source_id")).toString().isEmpty() ||
        !workout.value(
            QStringLiteral("manifest_sha256")).toString().isEmpty()) {
        const QJsonObject samplePage =
            workoutSamplesPage(
                sessionId, 0, qMin(boundedMax, 500));
        if (!samplePage.value(QStringLiteral("found")).toBool())
            return failure(
                samplePage.value(
                    QStringLiteral("error")).toString(
                    QStringLiteral("workout_sample_readback_failed")),
                samplePage.value(
                    QStringLiteral("retryable")).toBool(true));
        const QJsonArray pageSamples =
            samplePage.value(QStringLiteral("samples")).toArray();
        raw = QJsonArray();
        for (const QJsonValue &sampleValue : pageSamples) {
            const QJsonObject sample = sampleValue.toObject();
            QJsonObject wrapped;
            wrapped[QStringLiteral("ts")] =
                sample.value(QStringLiteral("timestamp"));
            wrapped[QStringLiteral("value")] =
                sample.value(QStringLiteral("speed")).toDouble(
                    sample.value(QStringLiteral("value")).toDouble());
            wrapped[QStringLiteral("quality")] = 0;
            wrapped[QStringLiteral("source")] =
                QStringLiteral("companion_import");
            wrapped[QStringLiteral("source_ts")] =
                sample.value(QStringLiteral("timestamp"));
            wrapped[QStringLiteral("metadata")] = sample;
            raw.append(wrapped);
        }
        truncated =
            truncated ||
            samplePage.value(
                QStringLiteral("truncated")).toBool();
    }

    QJsonObject samples;
    samples[QStringLiteral("heart_rate")] = heartRate;
    samples[QStringLiteral("steps")] = steps;
    samples[QStringLiteral("gps")] = gps;
    samples[QStringLiteral("barometer")] = barometer;
    samples[QStringLiteral("raw")] = raw;
    QJsonObject result;
    result[QStringLiteral("found")] = true;
    result[QStringLiteral("workout")] = workout;
    result[QStringLiteral("samples")] = samples;
    result[QStringLiteral("truncated")] = truncated;
    result[QStringLiteral("max_results")] = boundedMax;
    return result;
}

QJsonArray HealthStore::queryWorkoutSamples(
    const QString &sessionId, const QString &metric, int maxResults) const
{
    QJsonArray result;
    if (!m_db || sessionId.isEmpty() || maxResults <= 0)
        return result;

    sqlite3_stmt *stmt = nullptr;
    const int rc = sqlite3_prepare_v2(m_db,
        "SELECT ts, value, quality, source, source_ts, metadata FROM ("
        "  SELECT ts, value, quality, source, source_ts, metadata "
        "  FROM health_samples "
        "  WHERE workout_session_id = ? AND metric = ? "
        "  ORDER BY ts DESC LIMIT ?"
        ") ORDER BY ts ASC",
        -1, &stmt, nullptr);
    if (rc != SQLITE_OK)
        return result;

    const QByteArray session = sessionId.toUtf8();
    const QByteArray metricValue = metric.toUtf8();
    sqlite3_bind_text(stmt, 1, session.constData(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, metricValue.constData(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 3, maxResults);

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        QJsonObject sample;
        sample[QStringLiteral("ts")] =
            static_cast<qint64>(sqlite3_column_int64(stmt, 0));
        sample[QStringLiteral("value")] = sqlite3_column_double(stmt, 1);
        sample[QStringLiteral("quality")] = sqlite3_column_int(stmt, 2);
        sample[QStringLiteral("source")] = QString::fromUtf8(
            reinterpret_cast<const char *>(sqlite3_column_text(stmt, 3)));
        sample[QStringLiteral("source_ts")] =
            static_cast<qint64>(sqlite3_column_int64(stmt, 4));
        const char *metadata = reinterpret_cast<const char *>(
            sqlite3_column_text(stmt, 5));
        if (metadata) {
            sample[QStringLiteral("metadata")] =
                QJsonDocument::fromJson(QByteArray(metadata)).object();
        }
        result.append(sample);
    }
    sqlite3_finalize(stmt);
    return result;
}

QJsonObject HealthStore::workoutSummary(const QString &sessionId) const
{
    auto failure = [&sessionId](const QString &error) {
        QJsonObject reply;
        reply[QStringLiteral("v")] = 1;
        reply[QStringLiteral("found")] = false;
        reply[QStringLiteral("session_id")] = sessionId;
        reply[QStringLiteral("error")] = error;
        return reply;
    };
    if (sessionId.trimmed().isEmpty() || sessionId.size() > 128)
        return failure(QStringLiteral("invalid_session_id"));
    if (!m_db)
        return failure(QStringLiteral("health_store_unavailable"));

    const QByteArray session = sessionId.toUtf8();
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db,
            "SELECT state_json FROM workout_state WHERE session_id=?",
            -1, &stmt, nullptr) != SQLITE_OK)
        return failure(QStringLiteral("workout_query_failed"));
    sqlite3_bind_text(stmt, 1, session.constData(), -1, SQLITE_TRANSIENT);
    QByteArray stateJson;
    int rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        stateJson = reinterpret_cast<const char *>(
            sqlite3_column_text(stmt, 0));
    }
    sqlite3_finalize(stmt);
    if (rc == SQLITE_DONE)
        return failure(QStringLiteral("not_found"));
    const QJsonDocument state = QJsonDocument::fromJson(stateJson);
    if (!state.isObject())
        return failure(QStringLiteral("workout_state_invalid"));

    // Each metric is one range of idx_workout_sample, already in time order.
    if (sqlite3_prepare_v2(m_db,
            "SELECT ts, value, source_ts, metadata FROM health_samples "
            "WHERE workout_session_id=? AND metric=? ORDER BY ts "
            "LIMIT 100000",
            -1, &stmt, nullptr) != SQLITE_OK)
        return failure(QStringLiteral("workout_sample_query_failed"));
    WorkoutSummary summary(state.object());
    // Pressure comes before gps: it decides which altitude to follow.
    for (const char *metric : {"barometer", "gps", "hr", "workout_steps",
                               "workout_import_sample"}) {
        sqlite3_reset(stmt);
        sqlite3_bind_text(
            stmt, 1, session.constData(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, metric, -1, SQLITE_STATIC);
        const bool gps = qstrcmp(metric, "gps") == 0;
        const bool imported = qstrcmp(metric, "workout_import_sample") == 0;
        while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
            const qint64 ts = sqlite3_column_int64(stmt, 0);
            const double value = sqlite3_column_double(stmt, 1);
            if (qstrcmp(metric, "hr") == 0) {
                summary.addHeartRate(ts, value);
            } else if (qstrcmp(metric, "workout_steps") == 0) {
                summary.addSteps(value);
            } else if (qstrcmp(metric, "barometer") == 0) {
                summary.addPressure(ts, value);
            } else if (gps || imported) {
                const QJsonObject data = QJsonDocument::fromJson(QByteArray(
                    reinterpret_cast<const char *>(
                        sqlite3_column_text(stmt, 3)))).object();
                const auto read = [&data](const char *a, const char *b) {
                    return data.value(QLatin1String(a)).toDouble(
                        data.value(QLatin1String(b)).toDouble());
                };
                const qint64 sourceTs = sqlite3_column_int64(stmt, 2);
                const qint64 at = gps && sourceTs > 0 ? sourceTs : ts;
                summary.addPosition(at, read("latitude", "lat"),
                                    read("longitude", "lon"),
                                    read("accuracy_m", "accuracy"));
                summary.addGpsAltitude(ts, read("altitude_m", "altitude"));
                if (imported && data.contains(QStringLiteral("speed")))
                    summary.addSpeed(ts, value);
            }
        }
        if (rc != SQLITE_DONE) {
            sqlite3_finalize(stmt);
            return failure(QStringLiteral("workout_sample_query_failed"));
        }
    }
    sqlite3_finalize(stmt);
    return summary.result();
}

QJsonObject HealthStore::readWorkoutSummary(const QString &dbPath,
                                            const QString &sessionId)
{
    HealthStore reader(dbPath);
    if (sqlite3_open_v2(dbPath.toUtf8().constData(), &reader.m_db,
                        SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK)
        sqlite3_busy_timeout(reader.m_db, 2000);
    else
        reader.close();
    return reader.workoutSummary(sessionId);
}

QJsonObject HealthStore::workoutSamplesPage(
    const QString &sessionId, int offset, int limit) const
{
    const int boundedOffset = qMax(0, offset);
    const int boundedLimit = qBound(
        1, limit, MAX_WORKOUT_SAMPLE_PAGE_RESULTS);
    auto failure = [boundedOffset, boundedLimit, sessionId](
                       const QString &error, bool retryable) {
        QJsonObject reply;
        reply[QStringLiteral("found")] = false;
        reply[QStringLiteral("session_id")] = sessionId;
        reply[QStringLiteral("offset")] = boundedOffset;
        reply[QStringLiteral("limit")] = boundedLimit;
        reply[QStringLiteral("next_offset")] = boundedOffset;
        reply[QStringLiteral("samples")] = QJsonArray();
        reply[QStringLiteral("truncated")] = false;
        reply[QStringLiteral("retryable")] = retryable;
        reply[QStringLiteral("error")] = error;
        return reply;
    };
    if (sessionId.trimmed().isEmpty() ||
        sessionId.size() > 128)
        return failure(QStringLiteral("invalid_session_id"), false);
    if (!m_db)
        return failure(
            QStringLiteral("health_store_unavailable"), true);

    sqlite3_stmt *stateStmt = nullptr;
    int rc = sqlite3_prepare_v2(
        m_db,
        "SELECT state_json FROM workout_state WHERE session_id=?",
        -1, &stateStmt, nullptr);
    if (rc != SQLITE_OK)
        return failure(
            QStringLiteral("workout_query_failed"), true);
    const QByteArray sessionBytes = sessionId.toUtf8();
    sqlite3_bind_text(
        stateStmt, 1, sessionBytes.constData(),
        -1, SQLITE_TRANSIENT);
    rc = sqlite3_step(stateStmt);
    if (rc == SQLITE_DONE) {
        sqlite3_finalize(stateStmt);
        return failure(QStringLiteral("not_found"), false);
    }
    if (rc != SQLITE_ROW) {
        sqlite3_finalize(stateStmt);
        return failure(
            QStringLiteral("workout_query_failed"), true);
    }
    const QJsonDocument stateDocument =
        QJsonDocument::fromJson(
            QByteArray(reinterpret_cast<const char *>(
                sqlite3_column_text(stateStmt, 0))));
    sqlite3_finalize(stateStmt);
    if (!stateDocument.isObject()) {
        return failure(
            QStringLiteral("workout_state_invalid"), true);
    }
    const QJsonObject workout = stateDocument.object();

    sqlite3_stmt *countStmt = nullptr;
    rc = sqlite3_prepare_v2(
        m_db,
        "SELECT COUNT(*) FROM health_samples "
        "WHERE workout_session_id=? "
        "AND metric='workout_import_sample'",
        -1, &countStmt, nullptr);
    if (rc != SQLITE_OK)
        return failure(
            QStringLiteral("workout_sample_count_failed"), true);
    sqlite3_bind_text(
        countStmt, 1, sessionBytes.constData(),
        -1, SQLITE_TRANSIENT);
    rc = sqlite3_step(countStmt);
    if (rc != SQLITE_ROW) {
        sqlite3_finalize(countStmt);
        return failure(
            QStringLiteral("workout_sample_count_failed"), true);
    }
    const int sampleCount =
        sqlite3_column_int(countStmt, 0);
    sqlite3_finalize(countStmt);
    const int declaredSampleCount =
        workout.value(QStringLiteral("sample_count")).toInt(
            sampleCount);
    if (!workout.value(QStringLiteral("manifest_sha256"))
            .toString().isEmpty() &&
        declaredSampleCount != sampleCount) {
        return failure(
            QStringLiteral(
                "workout sample count readback mismatch"),
            true);
    }

    sqlite3_stmt *pageStmt = nullptr;
    rc = sqlite3_prepare_v2(
        m_db,
        "SELECT metadata FROM health_samples "
        "WHERE workout_session_id=? "
        "AND metric='workout_import_sample' "
        "ORDER BY rowid ASC LIMIT ? OFFSET ?",
        -1, &pageStmt, nullptr);
    if (rc != SQLITE_OK)
        return failure(
            QStringLiteral("workout_sample_query_failed"), true);
    sqlite3_bind_text(
        pageStmt, 1, sessionBytes.constData(),
        -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(pageStmt, 2, boundedLimit);
    sqlite3_bind_int(pageStmt, 3, boundedOffset);
    QJsonArray samples;
    while ((rc = sqlite3_step(pageStmt)) == SQLITE_ROW) {
        const char *metadata =
            reinterpret_cast<const char *>(
                sqlite3_column_text(pageStmt, 0));
        QJsonParseError parseError;
        const QJsonDocument sampleDocument =
            QJsonDocument::fromJson(
                metadata ? QByteArray(metadata) : QByteArray(),
                &parseError);
        if (parseError.error != QJsonParseError::NoError ||
            !sampleDocument.isObject()) {
            sqlite3_finalize(pageStmt);
            return failure(
                QStringLiteral(
                    "workout sample readback is corrupt"),
                true);
        }
        samples.append(sampleDocument.object());
    }
    sqlite3_finalize(pageStmt);
    if (rc != SQLITE_DONE)
        return failure(
            QStringLiteral("workout_sample_query_failed"), true);

    QJsonObject result;
    result[QStringLiteral("found")] = true;
    result[QStringLiteral("session_id")] = sessionId;
    result[QStringLiteral("legacy_source_id")] =
        workout.value(QStringLiteral("legacy_source_id"));
    result[QStringLiteral("source_id")] =
        workout.value(QStringLiteral("source_id"));
    result[QStringLiteral("source_hash")] =
        workout.value(QStringLiteral("source_hash"));
    result[QStringLiteral("idempotency_key")] =
        workout.value(QStringLiteral("idempotency_key"));
    result[QStringLiteral("migration_id")] =
        workout.value(QStringLiteral("migration_id"));
    result[QStringLiteral("manifest_sha256")] =
        workout.value(QStringLiteral("manifest_sha256"));
    result[QStringLiteral("total_payload_sha256")] =
        workout.value(QStringLiteral("total_payload_sha256"));
    result[QStringLiteral("chunk_count")] =
        workout.value(QStringLiteral("chunk_count")).toInt(1);
    result[QStringLiteral("sample_count")] = sampleCount;
    result[QStringLiteral("workout_metrics_count")] =
        workout.value(
            QStringLiteral("workout_metrics_count")).toInt();
    result[QStringLiteral("offset")] = boundedOffset;
    result[QStringLiteral("limit")] = boundedLimit;
    result[QStringLiteral("next_offset")] =
        boundedOffset + samples.size();
    result[QStringLiteral("samples")] = samples;
    result[QStringLiteral("truncated")] =
        boundedOffset + samples.size() < sampleCount;
    result[QStringLiteral("retryable")] = false;
    return result;
}

QJsonObject HealthStore::importWorkoutEnvelope(const QString &payloadJson)
{
    return importWorkoutEnvelopeInternal(payloadJson, false);
}

QJsonObject HealthStore::importWorkoutEnvelopeInternal(
    const QString &payloadJson, bool allowOversize,
    bool manageTransaction)
{
    auto failure = [](const QString &error, bool retryable,
                      const QString &key = QString()) {
        QJsonObject reply;
        reply[QStringLiteral("accepted")] = false;
        reply[QStringLiteral("duplicate")] = false;
        reply[QStringLiteral("persistence_authoritative")] = false;
        reply[QStringLiteral("retryable")] = retryable;
        reply[QStringLiteral("status")] =
            retryable ? QStringLiteral("retryable")
                      : QStringLiteral("rejected");
        reply[QStringLiteral("code")] =
            retryable ? QStringLiteral("storage_error")
                      : QStringLiteral("invalid_request");
        reply[QStringLiteral("code")] = retryable
            ? QStringLiteral("storage_error")
            : QStringLiteral("invalid_request");
        reply[QStringLiteral("reason")] = error;
        reply[QStringLiteral("error")] = error;
        if (!key.isEmpty())
            reply[QStringLiteral("idempotency_key")] = key;
        return reply;
    };

    if (!m_db)
        return failure(QStringLiteral("health store unavailable"), true);
    if (!allowOversize &&
        payloadJson.toUtf8().size() > 1024 * 1024)
        return failure(QStringLiteral("import exceeds 1 MiB"), false);

    QJsonParseError parseError;
    const QJsonDocument document =
        QJsonDocument::fromJson(payloadJson.toUtf8(), &parseError);
    if (parseError.error != QJsonParseError::NoError ||
        !document.isObject()) {
        return failure(
            QStringLiteral("invalid workout import JSON"), false);
    }
    const QJsonObject envelope = document.object();
    const int schemaVersion =
        envelope.value(QStringLiteral("schema_version")).toInt();
    if (!allowOversize &&
        schemaVersion == 1 &&
        payloadJson.toUtf8().size() > 256 * 1024) {
        return failure(QStringLiteral("import exceeds 256 KiB"), false);
    }
    if (schemaVersion == 2)
        return importWorkoutV2Envelope(envelope, payloadJson);
    if (schemaVersion != 1)
        return failure(QStringLiteral("unsupported schema_version"), false);
    const QString key =
        envelope.value(QStringLiteral("idempotency_key")).toString();
    const QString keyHash = QString::fromLatin1(
        QCryptographicHash::hash(
            key.toUtf8(), QCryptographicHash::Sha256).toHex());
    const QString payloadHash = QString::fromLatin1(
        QCryptographicHash::hash(
            payloadJson.toUtf8(), QCryptographicHash::Sha256).toHex());
    const QJsonObject workout =
        envelope.value(QStringLiteral("workout")).toObject();
    const QJsonArray samples =
        envelope.value(QStringLiteral("samples")).toArray();
    const QJsonArray workoutMetrics =
        envelope.value(QStringLiteral("workout_metrics")).toArray();
    const QString sourceId =
        envelope.value(QStringLiteral("source_id")).toString(
            workout.value(QStringLiteral("source_id")).toString(
                workout.value(QStringLiteral("legacy_source_id"))
                    .toString()));
    const QString legacySourceId =
        envelope.value(QStringLiteral("legacy_source_id")).toString(
            workout.value(QStringLiteral("legacy_source_id")).toString(
                sourceId));
    QString sourceHash =
        envelope.value(QStringLiteral("source_hash")).toString(
            workout.value(QStringLiteral("source_hash")).toString());
    if (sourceHash.isEmpty() &&
        key.startsWith(QStringLiteral("legacy-v1-"))) {
        sourceHash = key.mid(
            QStringLiteral("legacy-v1-").size());
    }
    const QString migrationId =
        envelope.value(QStringLiteral("migration_id")).toString(key);
    const QString workoutSourceId =
        workout.value(QStringLiteral("legacy_source_id")).toString(
            workout.value(QStringLiteral("source_id")).toString());
    const QString workoutSourceHash =
        workout.value(QStringLiteral("source_hash")).toString();
    if ((!workoutSourceId.isEmpty() &&
         !legacySourceId.isEmpty() &&
         workoutSourceId != legacySourceId) ||
        (!workoutSourceHash.isEmpty() &&
         !sourceHash.isEmpty() &&
         workoutSourceHash != sourceHash)) {
        return failure(
            QStringLiteral("workout source identity mismatch"),
            false, key);
    }
    const QString manifestSha256 =
        envelope.value(QStringLiteral("manifest_sha256")).toString();
    const QString totalPayloadSha256 =
        envelope.value(QStringLiteral("total_payload_sha256")).toString();
    const QJsonArray chunkSha256 =
        envelope.value(QStringLiteral("chunk_sha256")).toArray();
    const QJsonObject workoutPayload =
        envelope.value(QStringLiteral("workout_payload")).isObject()
            ? envelope.value(
                  QStringLiteral("workout_payload")).toObject()
            : workout;
    QJsonObject canonicalPayload;
    canonicalPayload[QStringLiteral("workout")] =
        workoutPayload;
    canonicalPayload[QStringLiteral("workout_metrics")] =
        workoutMetrics;
    canonicalPayload[QStringLiteral("samples")] = samples;
    const QString sourcePayloadHash = sha256(
        QJsonDocument(canonicalPayload).toJson(QJsonDocument::Compact));
    if (!envelope.contains(QStringLiteral("samples")) ||
        !envelope.value(QStringLiteral("samples")).isArray())
        return failure(QStringLiteral("samples must be an array"), false, key);
    if (envelope.contains(QStringLiteral("workout_metrics")) &&
        !envelope.value(QStringLiteral("workout_metrics")).isArray())
        return failure(
            QStringLiteral("workout_metrics must be an array"),
            false, key);
    if (key.isEmpty() || workout.isEmpty())
        return failure(
            QStringLiteral("idempotency_key and workout are required"),
            false, key);
    const QString workoutType =
        workout.value(QStringLiteral("type")).toString(
            workout.value(QStringLiteral("workout_type")).toString());
    qint64 startSeconds =
        workout.value(QStringLiteral("startTime")).toVariant().toLongLong();
    if (startSeconds <= 0)
        startSeconds =
            workout.value(QStringLiteral("start_time")).toVariant().toLongLong();
    if (workoutType.isEmpty() || startSeconds <= 0)
        return failure(
            QStringLiteral("workout type and start time are required"),
            false, key);

    sqlite3_stmt *existing = nullptr;
    if (sqlite3_prepare_v2(m_db,
            "SELECT payload_json, payload_hash, source_payload_hash, "
            "session_id, status "
            "FROM workout_imports "
            "WHERE idempotency_key=? OR key_hash=?",
            -1, &existing, nullptr) != SQLITE_OK) {
        return failure(QStringLiteral("could not inspect imports"), true, key);
    }
    const QByteArray keyBytes = key.toUtf8();
    sqlite3_bind_text(
        existing, 1, keyBytes.constData(), -1, SQLITE_TRANSIENT);
    const QByteArray keyHashBytes = keyHash.toUtf8();
    sqlite3_bind_text(
        existing, 2, keyHashBytes.constData(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(existing) == SQLITE_ROW) {
        const QString existingPayload = QString::fromUtf8(
            reinterpret_cast<const char *>(sqlite3_column_text(existing, 0)));
        const char *existingHashValue =
            reinterpret_cast<const char *>(sqlite3_column_text(existing, 1));
        const QString existingHash = existingHashValue
            ? QString::fromUtf8(existingHashValue) : QString();
        const char *existingSourceHashValue =
            reinterpret_cast<const char *>(
                sqlite3_column_text(existing, 2));
        const QString existingSourcePayloadHash =
            existingSourceHashValue
                ? QString::fromUtf8(existingSourceHashValue)
                : QString();
        const QString existingSession = QString::fromUtf8(
            reinterpret_cast<const char *>(
                sqlite3_column_text(existing, 3)));
        sqlite3_finalize(existing);
        if ((existingPayload != payloadJson &&
             existingHash != payloadHash) ||
            (!existingSourcePayloadHash.isEmpty() &&
             existingSourcePayloadHash != sourcePayloadHash))
            return failure(
                QStringLiteral("idempotency key reused with another payload"),
                false, key);
        QJsonObject duplicate;
        duplicate[QStringLiteral("accepted")] = true;
        duplicate[QStringLiteral("duplicate")] = true;
        duplicate[QStringLiteral("status")] =
            QStringLiteral("duplicate");
        duplicate[QStringLiteral("persistence_authoritative")] = true;
        duplicate[QStringLiteral("session_id")] = existingSession;
        duplicate[QStringLiteral("idempotency_key")] = key;
        duplicate[QStringLiteral("migration_id")] = migrationId;
        duplicate[QStringLiteral("legacy_source_id")] = legacySourceId;
        duplicate[QStringLiteral("source_id")] = sourceId;
        duplicate[QStringLiteral("source_hash")] = sourceHash;
        return duplicate;
    }
    sqlite3_finalize(existing);

    if (!legacySourceId.isEmpty()) {
        sqlite3_stmt *sourceIdentity = nullptr;
        if (sqlite3_prepare_v2(
                m_db,
                "SELECT source_payload_hash, session_id "
                "FROM workout_imports WHERE legacy_source_id=?",
                -1, &sourceIdentity, nullptr) != SQLITE_OK) {
            return failure(
                QStringLiteral("could not inspect source identity"),
                true, key);
        }
        const QByteArray legacySourceBytes =
            legacySourceId.toUtf8();
        sqlite3_bind_text(
            sourceIdentity, 1, legacySourceBytes.constData(),
            -1, SQLITE_TRANSIENT);
        if (sqlite3_step(sourceIdentity) == SQLITE_ROW) {
            const QString existingContentHash =
                QString::fromUtf8(
                    reinterpret_cast<const char *>(
                        sqlite3_column_text(sourceIdentity, 0)));
            const QString existingSession =
                QString::fromUtf8(
                    reinterpret_cast<const char *>(
                        sqlite3_column_text(sourceIdentity, 1)));
            sqlite3_finalize(sourceIdentity);
            if (existingContentHash != sourcePayloadHash) {
                return failure(
                    QStringLiteral(
                        "legacy source identity reused with another payload"),
                    false, key);
            }
            QJsonObject duplicate;
            duplicate[QStringLiteral("accepted")] = true;
            duplicate[QStringLiteral("duplicate")] = true;
            duplicate[QStringLiteral("status")] =
                QStringLiteral("duplicate_source");
            duplicate[QStringLiteral("persistence_authoritative")] =
                true;
            duplicate[QStringLiteral("session_id")] =
                existingSession;
            duplicate[QStringLiteral("idempotency_key")] = key;
            duplicate[QStringLiteral("migration_id")] = migrationId;
            duplicate[QStringLiteral("legacy_source_id")] =
                legacySourceId;
            duplicate[QStringLiteral("source_id")] = sourceId;
            duplicate[QStringLiteral("source_hash")] = sourceHash;
            return duplicate;
        }
        sqlite3_finalize(sourceIdentity);
    }

    const QString sessionId = QStringLiteral("workout-import-") +
        QString::fromLatin1(QCryptographicHash::hash(
            key.toUtf8(), QCryptographicHash::Sha256).toHex().left(32));
    const qint64 startMs = startSeconds > 2000000000
        ? startSeconds : startSeconds * 1000;
    qint64 durationSeconds =
        workout.value(QStringLiteral("duration_seconds")).toVariant().toLongLong();
    if (durationSeconds <= 0)
        durationSeconds =
            workout.value(QStringLiteral("duration")).toVariant().toLongLong();
    const qint64 elapsedMs = qMax<qint64>(0, durationSeconds * 1000);
    const qint64 endMs = workout.value(
        QStringLiteral("end_time")).toVariant().toLongLong();
    const qint64 normalizedEndMs = endMs > 0
        ? (endMs > 2000000000 ? endMs : endMs * 1000)
        : startMs + elapsedMs;
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();

    QJsonObject metrics = workout.value(QStringLiteral("metrics")).toObject();
    auto copyMetric = [&](const QString &target, const QStringList &aliases) {
        if (metrics.contains(target))
            return;
        for (const QString &alias : aliases) {
            if (workout.contains(alias)) {
                metrics[target] = workout.value(alias);
                return;
            }
        }
    };
    copyMetric(QStringLiteral("heart_rate"),
               QStringList() << QStringLiteral("avgHR")
                             << QStringLiteral("average_hr"));
    copyMetric(QStringLiteral("steps"),
               QStringList() << QStringLiteral("steps"));
    copyMetric(QStringLiteral("distance_m"),
               QStringList() << QStringLiteral("distance_m")
                             << QStringLiteral("distance"));
    copyMetric(QStringLiteral("calories"),
               QStringList() << QStringLiteral("calories"));
    copyMetric(QStringLiteral("elevation_gain_m"),
               QStringList() << QStringLiteral("elevationGain")
                             << QStringLiteral("elevation_gain_m"));
    copyMetric(QStringLiteral("altitude_m"),
               QStringList() << QStringLiteral("altitude")
                             << QStringLiteral("altitude_m"));

    QJsonObject state;
    state[QStringLiteral("active")] = false;
    state[QStringLiteral("paused")] = false;
    state[QStringLiteral("status")] = QStringLiteral("completed");
    state[QStringLiteral("session_id")] = sessionId;
    state[QStringLiteral("workout_type")] = workoutType;
    state[QStringLiteral("profile_id")] =
        workout.value(QStringLiteral("profile_id")).toString();
    state[QStringLiteral("previous_profile_id")] = QString();
    state[QStringLiteral("start_timestamp_ms")] =
        static_cast<double>(startMs);
    state[QStringLiteral("end_timestamp_ms")] =
        static_cast<double>(normalizedEndMs);
    state[QStringLiteral("elapsed_ms")] =
        static_cast<double>(elapsedMs);
    state[QStringLiteral("elapsed_seconds")] =
        static_cast<double>(elapsedMs / 1000);
    state[QStringLiteral("last_heartbeat")] =
        static_cast<double>(normalizedEndMs);
    state[QStringLiteral("updated_at_ms")] =
        static_cast<double>(nowMs);
    state[QStringLiteral("recoverable")] = false;
    state[QStringLiteral("source")] = QStringLiteral("companion_import");
    state[QStringLiteral("persistence_authoritative")] = true;
    state[QStringLiteral("metrics")] = metrics;
    state[QStringLiteral("faults")] = QJsonObject();
    state[QStringLiteral("sampling_policy")] = QJsonObject();
    state[QStringLiteral("idempotency_key")] = key;
    state[QStringLiteral("migration_id")] = migrationId;
    state[QStringLiteral("legacy_source_id")] = legacySourceId;
    state[QStringLiteral("source_id")] = sourceId;
    state[QStringLiteral("source_hash")] = sourceHash;
    state[QStringLiteral("manifest_sha256")] = manifestSha256;
    state[QStringLiteral("total_payload_sha256")] =
        totalPayloadSha256.isEmpty()
            ? sourcePayloadHash : totalPayloadSha256;
    state[QStringLiteral("sample_count")] = samples.size();
    state[QStringLiteral("chunk_count")] =
        envelope.value(QStringLiteral("chunk_count")).toInt(1);
    state[QStringLiteral("chunk_sha256")] = chunkSha256;
    state[QStringLiteral("workout_metrics")] = workoutMetrics;
    state[QStringLiteral("workout_metrics_count")] =
        workoutMetrics.size();
    state[QStringLiteral("workout_payload")] =
        workoutPayload;
    for (auto it = workout.constBegin();
         it != workout.constEnd(); ++it) {
        if (!state.contains(it.key()))
            state[it.key()] = it.value();
    }
    if (workout.contains(QStringLiteral("metadata")))
        state[QStringLiteral("metadata")] =
            workout.value(QStringLiteral("metadata"));
    state[QStringLiteral("imported")] = true;

    const QByteArray stateJson =
        QJsonDocument(state).toJson(QJsonDocument::Compact);
    const QByteArray typeBytes = workoutType.toUtf8();
    const QByteArray profileBytes =
        state.value(QStringLiteral("profile_id")).toString().toUtf8();
    const QByteArray sessionBytes = sessionId.toUtf8();
    const QByteArray payloadBytes = payloadJson.toUtf8();

    auto rollback = [this, manageTransaction]() {
        if (manageTransaction)
            exec("ROLLBACK");
    };
    if (manageTransaction && !exec("BEGIN IMMEDIATE"))
        return failure(QStringLiteral("could not begin import"), true, key);

    sqlite3_stmt *stateStmt = nullptr;
    int rc = sqlite3_prepare_v2(m_db,
        "INSERT INTO workout_state "
        "(session_id, active, paused, status, workout_type, profile_id, "
        "previous_profile_id, start_ts, last_heartbeat, updated_at, state_json, "
        "noted_at) VALUES (?, 0, 0, 'completed', ?, ?, NULL, ?, ?, ?, ?, ?6)",
        -1, &stateStmt, nullptr);
    if (rc != SQLITE_OK) {
        rollback();
        return failure(QStringLiteral("could not persist workout"), true, key);
    }
    sqlite3_bind_text(
        stateStmt, 1, sessionBytes.constData(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(
        stateStmt, 2, typeBytes.constData(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(
        stateStmt, 3, profileBytes.constData(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stateStmt, 4, startMs);
    sqlite3_bind_int64(stateStmt, 5, normalizedEndMs);
    sqlite3_bind_int64(stateStmt, 6, nowMs);
    sqlite3_bind_text(
        stateStmt, 7, stateJson.constData(), -1, SQLITE_TRANSIENT);
    rc = sqlite3_step(stateStmt);
    sqlite3_finalize(stateStmt);
    if (rc != SQLITE_DONE) {
        rollback();
        return failure(QStringLiteral("could not persist workout"), true, key);
    }

    sqlite3_stmt *sampleStmt = nullptr;
    rc = sqlite3_prepare_v2(m_db,
        "INSERT INTO health_samples "
        "(ts, metric, value, quality, source, source_ts, metadata, "
        "workout_session_id, noted) "
        "VALUES (?, ?, ?, 0, 'companion_import', ?, ?, ?, 1)",
        -1, &sampleStmt, nullptr);
    if (rc != SQLITE_OK) {
        rollback();
        return failure(QStringLiteral("could not persist samples"), true, key);
    }
    auto insertSample = [&](qint64 ts, const QString &metric,
                            double value, const QJsonObject &metadata) {
        const QByteArray metricBytes = metric.toUtf8();
        const QByteArray metadataBytes =
            QJsonDocument(metadata).toJson(QJsonDocument::Compact);
        sqlite3_reset(sampleStmt);
        sqlite3_clear_bindings(sampleStmt);
        sqlite3_bind_int64(sampleStmt, 1, ts);
        sqlite3_bind_text(
            sampleStmt, 2, metricBytes.constData(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_double(sampleStmt, 3, value);
        sqlite3_bind_int64(sampleStmt, 4, ts);
        sqlite3_bind_text(
            sampleStmt, 5, metadataBytes.constData(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(
            sampleStmt, 6, sessionBytes.constData(), -1, SQLITE_TRANSIENT);
        return sqlite3_step(sampleStmt) == SQLITE_DONE;
    };
    bool samplesSaved =
        noteUnsent(QStringLiteral("workout_sessions"), nowMs);
    qint64 oldestSample = kAllSent;
    for (const QJsonValue &sampleValue : samples) {
        const QJsonObject sample = sampleValue.toObject();
        qint64 sampleTs =
            sample.value(QStringLiteral("timestamp")).toVariant().toLongLong();
        if (sampleTs > 0 && sampleTs <= 2000000000)
            sampleTs *= 1000;
        if (sampleTs <= 0)
            sampleTs = startMs;
        oldestSample = qMin(oldestSample, sampleTs);
        const double speed = sample.value(
            QStringLiteral("speed")).toDouble();
        if (!insertSample(
                sampleTs, QStringLiteral("workout_import_sample"),
                speed, sample)) {
            samplesSaved = false;
            break;
        }
        if (sample.contains(QStringLiteral("heartRate"))) {
            if (!insertSample(
                    sampleTs, QStringLiteral("hr"),
                    sample.value(QStringLiteral("heartRate")).toDouble(),
                    sample)) {
                samplesSaved = false;
                break;
            }
        }
        if (sample.contains(QStringLiteral("heart_rate")) &&
            !sample.contains(QStringLiteral("heartRate"))) {
            if (!insertSample(
                    sampleTs, QStringLiteral("hr"),
                    sample.value(QStringLiteral("heart_rate")).toDouble(),
                    sample)) {
                samplesSaved = false;
                break;
            }
        }
    }
    sqlite3_finalize(sampleStmt);
    if (samplesSaved && oldestSample != kAllSent)
        samplesSaved = noteUnsent(QStringLiteral("hr"), oldestSample);
    if (!samplesSaved) {
        rollback();
        return failure(QStringLiteral("could not persist samples"), true, key);
    }

    sqlite3_stmt *importStmt = nullptr;
    rc = sqlite3_prepare_v2(m_db,
        "INSERT INTO workout_imports "
        "(idempotency_key, key_hash, original_key, payload_json, payload_hash, "
        "source_payload_hash, session_id, source, status, legacy_source_id, "
        "legacy_source_hash, source_id, source_hash, migration_id, "
        "manifest_sha256, total_payload_sha256, created_at, completed_at, "
        "updated_at) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, 'companion', 'accepted', ?, ?, ?, ?, ?, "
        "?, ?, ?, ?, ?)",
        -1, &importStmt, nullptr);
    if (rc == SQLITE_OK) {
        sqlite3_bind_text(
            importStmt, 1, keyBytes.constData(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(
            importStmt, 2, keyHashBytes.constData(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(
            importStmt, 3, keyBytes.constData(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(
            importStmt, 4, payloadBytes.constData(), -1, SQLITE_TRANSIENT);
        const QByteArray payloadHashBytes = payloadHash.toUtf8();
        sqlite3_bind_text(
            importStmt, 5, payloadHashBytes.constData(), -1, SQLITE_TRANSIENT);
        const QByteArray sourcePayloadHashBytes =
            sourcePayloadHash.toUtf8();
        sqlite3_bind_text(
            importStmt, 6, sourcePayloadHashBytes.constData(),
            -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(
            importStmt, 7, sessionBytes.constData(), -1, SQLITE_TRANSIENT);
        const QByteArray legacySourceBytes =
            legacySourceId.toUtf8();
        const QByteArray sourceIdBytes = sourceId.toUtf8();
        const QByteArray sourceHashBytes = sourceHash.toUtf8();
        const QByteArray migrationBytes = migrationId.toUtf8();
        const QByteArray manifestBytes = manifestSha256.toUtf8();
        const QByteArray totalHashBytes =
            (totalPayloadSha256.isEmpty()
                 ? sourcePayloadHash : totalPayloadSha256).toUtf8();
        if (legacySourceId.isEmpty())
            sqlite3_bind_null(importStmt, 8);
        else
            sqlite3_bind_text(
                importStmt, 8, legacySourceBytes.constData(),
                -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(
            importStmt, 9, sourceHashBytes.constData(), -1,
            SQLITE_TRANSIENT);
        if (sourceId.isEmpty())
            sqlite3_bind_null(importStmt, 10);
        else
            sqlite3_bind_text(
                importStmt, 10, sourceIdBytes.constData(),
                -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(
            importStmt, 11, sourceHashBytes.constData(), -1,
            SQLITE_TRANSIENT);
        sqlite3_bind_text(
            importStmt, 12, migrationBytes.constData(), -1,
            SQLITE_TRANSIENT);
        sqlite3_bind_text(
            importStmt, 13, manifestBytes.constData(), -1,
            SQLITE_TRANSIENT);
        sqlite3_bind_text(
            importStmt, 14, totalHashBytes.constData(), -1,
            SQLITE_TRANSIENT);
        sqlite3_bind_int64(importStmt, 15, nowMs);
        sqlite3_bind_int64(importStmt, 16, nowMs);
        sqlite3_bind_int64(importStmt, 17, nowMs);
        rc = sqlite3_step(importStmt);
    }
    sqlite3_finalize(importStmt);
    if (rc != SQLITE_DONE) {
        rollback();
        return failure(QStringLiteral("could not persist idempotency"), true, key);
    }
    if (manageTransaction && !exec("COMMIT")) {
        rollback();
        return failure(QStringLiteral("could not commit import"), true, key);
    }

    QJsonObject reply;
    reply[QStringLiteral("accepted")] = true;
    reply[QStringLiteral("duplicate")] = false;
    reply[QStringLiteral("status")] = QStringLiteral("accepted");
    reply[QStringLiteral("persistence_authoritative")] = true;
    reply[QStringLiteral("session_id")] = sessionId;
    reply[QStringLiteral("idempotency_key")] = key;
    reply[QStringLiteral("migration_id")] = migrationId;
    reply[QStringLiteral("legacy_source_id")] = legacySourceId;
    reply[QStringLiteral("source_id")] = sourceId;
    reply[QStringLiteral("source_hash")] = sourceHash;
    reply[QStringLiteral("manifest_sha256")] = manifestSha256;
    reply[QStringLiteral("total_payload_sha256")] =
        totalPayloadSha256.isEmpty()
            ? sourcePayloadHash : totalPayloadSha256;
    reply[QStringLiteral("sample_count")] = samples.size();
    reply[QStringLiteral("chunk_count")] =
        envelope.value(QStringLiteral("chunk_count")).toInt(1);
    reply[QStringLiteral("workout_metrics_count")] =
        workoutMetrics.size();
    return reply;
}

QJsonObject HealthStore::importWorkoutV2Envelope(
    const QJsonObject &envelope, const QString &payloadJson)
{
    Q_UNUSED(payloadJson);
    auto failure = [envelope](const QString &error, bool retryable,
                              const QString &operation,
                              const QString &idempotencyKey,
                              const QString &migrationId) {
        QJsonObject reply;
        reply[QStringLiteral("accepted")] = false;
        reply[QStringLiteral("persistence_authoritative")] = false;
        reply[QStringLiteral("operation")] = operation;
        reply[QStringLiteral("idempotency_key")] = idempotencyKey;
        reply[QStringLiteral("migration_id")] = migrationId;
        reply[QStringLiteral("source_id")] =
            envelope.value(QStringLiteral("source_id"));
        reply[QStringLiteral("source_hash")] =
            envelope.value(QStringLiteral("source_hash"));
        reply[QStringLiteral("legacy_source_id")] =
            envelope.value(QStringLiteral("legacy_source_id"));
        reply[QStringLiteral("manifest_sha256")] =
            envelope.value(QStringLiteral("manifest_sha256"));
        reply[QStringLiteral("total_payload_sha256")] =
            envelope.value(QStringLiteral("total_payload_sha256"));
        reply[QStringLiteral("retryable")] = retryable;
        reply[QStringLiteral("status")] =
            retryable ? QStringLiteral("retryable")
                      : QStringLiteral("rejected");
        reply[QStringLiteral("code")] =
            retryable ? QStringLiteral("storage_error")
                      : QStringLiteral("invalid_request");
        reply[QStringLiteral("error")] = error;
        reply[QStringLiteral("reason")] = error;
        QJsonObject failed;
        failed[QStringLiteral("operation")] = operation;
        failed[QStringLiteral("error")] = error;
        failed[QStringLiteral("retryable")] = retryable;
        reply[QStringLiteral("failed")] = QJsonArray{failed};
        return reply;
    };
    const QString operation =
        envelope.value(QStringLiteral("operation")).toString();
    const QString key =
        envelope.value(QStringLiteral("idempotency_key")).toString();
    const QString migrationId =
        envelope.value(QStringLiteral("migration_id")).toString();
    if (operation != QLatin1String("manifest") &&
        operation != QLatin1String("append"))
        return failure(
            QStringLiteral("unsupported workout import operation"),
            false, operation, key, migrationId);
    if (key.isEmpty() || key != migrationId) {
        return failure(
            QStringLiteral(
                "idempotency_key and migration_id must match"),
            false, operation, key, migrationId);
    }

    const QString sourceId =
        envelope.value(QStringLiteral("source_id")).toString();
    const QString sourceHash =
        envelope.value(QStringLiteral("source_hash")).toString();
    const QString legacySourceId =
        envelope.value(QStringLiteral("legacy_source_id")).toString(
            sourceId);
    const QString manifestHash =
        envelope.value(QStringLiteral("manifest_sha256")).toString();
    const QString totalPayloadHash =
        envelope.value(QStringLiteral("total_payload_sha256")).toString();
    if (sourceId.isEmpty() || legacySourceId.isEmpty() ||
        sourceId != legacySourceId ||
        !validSha256(sourceHash)) {
        return failure(
            QStringLiteral("workout source identity is invalid"),
            false, operation, key, migrationId);
    }
    if (!validSha256(manifestHash) ||
        !validSha256(totalPayloadHash)) {
        return failure(
            QStringLiteral("workout manifest hash is invalid"),
            false, operation, key, migrationId);
    }

    auto commonFields = [&](QJsonObject &reply) {
        reply[QStringLiteral("idempotency_key")] = key;
        reply[QStringLiteral("migration_id")] = migrationId;
        reply[QStringLiteral("legacy_source_id")] = legacySourceId;
        reply[QStringLiteral("source_id")] = sourceId;
        reply[QStringLiteral("source_hash")] = sourceHash;
        reply[QStringLiteral("manifest_sha256")] = manifestHash;
        reply[QStringLiteral("total_payload_sha256")] =
            totalPayloadHash;
        reply[QStringLiteral("failed")] = QJsonArray();
    };

    if (operation == QLatin1String("manifest")) {
        const QJsonObject workout =
            envelope.value(QStringLiteral("workout")).toObject();
        const QJsonValue metricsValue =
            envelope.value(QStringLiteral("workout_metrics"));
        const QJsonValue chunksValue =
            envelope.value(QStringLiteral("chunk_sha256"));
        if (workout.isEmpty() || !metricsValue.isArray() ||
            !chunksValue.isArray()) {
            return failure(
                QStringLiteral("workout manifest payload is invalid"),
                false, operation, key, migrationId);
        }
        const QString workoutLegacySource =
            workout.value(
                QStringLiteral("legacy_source_id")).toString();
        const QString workoutSourceId =
            workout.value(QStringLiteral("source_id")).toString();
        const QString workoutSourceHash =
            workout.value(QStringLiteral("source_hash")).toString();
        if (workoutLegacySource != legacySourceId ||
            workoutSourceId != sourceId) {
            return failure(
                QStringLiteral(
                    "workout legacy source identity mismatch"),
                false, operation, key, migrationId);
        }
        if (workoutSourceHash != sourceHash) {
            return failure(
                QStringLiteral(
                    "workout source hash identity mismatch"),
                false, operation, key, migrationId);
        }
        const QJsonArray workoutMetrics = metricsValue.toArray();
        const QJsonArray chunkHashes = chunksValue.toArray();
        for (const QJsonValue &metric : workoutMetrics) {
            if (!metric.isObject()) {
                return failure(
                    QStringLiteral(
                        "workout metric must be an object"),
                    false, operation, key, migrationId);
            }
        }
        const QJsonValue sampleCountValue =
            envelope.value(QStringLiteral("sample_count"));
        const QJsonValue chunkCountValue =
            envelope.value(QStringLiteral("chunk_count"));
        if (!sampleCountValue.isDouble() ||
            !chunkCountValue.isDouble() ||
            qFloor(sampleCountValue.toDouble()) !=
                sampleCountValue.toDouble() ||
            qFloor(chunkCountValue.toDouble()) !=
                chunkCountValue.toDouble() ||
            sampleCountValue.toInt() < 0 ||
            chunkCountValue.toInt() < 1 ||
            chunkCountValue.toInt() > 4096 ||
            chunkHashes.size() != chunkCountValue.toInt()) {
            return failure(
                QStringLiteral(
                    "workout manifest counts are invalid"),
                false, operation, key, migrationId);
        }
        const int sampleCount = sampleCountValue.toInt();
        const int chunkCount = chunkCountValue.toInt();
        for (const QJsonValue &chunkHash : chunkHashes) {
            if (!chunkHash.isString() ||
                !validSha256(chunkHash.toString())) {
                return failure(
                    QStringLiteral(
                        "workout manifest chunk hash is invalid"),
                    false, operation, key, migrationId);
            }
        }
        QJsonObject hashedManifest = envelope;
        hashedManifest.remove(QStringLiteral("manifest_sha256"));
        const QString actualManifestHash = sha256(
            compactJson(hashedManifest));
        if (actualManifestHash.compare(
                manifestHash, Qt::CaseInsensitive) != 0) {
            return failure(
                QStringLiteral("workout manifest_sha256 mismatch"),
                false, operation, key, migrationId);
        }
        const QByteArray manifestJson =
            compactJson(envelope);
        const QByteArray workoutJson =
            compactJson(workout);
        const QByteArray workoutMetricsJson =
            QJsonDocument(workoutMetrics).toJson(
                QJsonDocument::Compact);
        const QByteArray chunkHashesJson =
            QJsonDocument(chunkHashes).toJson(
                QJsonDocument::Compact);
        if (!exec("BEGIN IMMEDIATE")) {
            return failure(
                QStringLiteral("could not begin workout manifest"),
                true, operation, key, migrationId);
        }
        sqlite3_stmt *existing = nullptr;
        int rc = sqlite3_prepare_v2(
            m_db,
            "SELECT manifest_sha256,total_payload_sha256,"
            "sample_count,chunk_count,chunk_sha256_json,"
            "workout_json,workout_metrics_json,manifest_json,status,"
            "session_id,legacy_source_id,source_id,source_hash "
            "FROM workout_import_manifests WHERE migration_id=?",
            -1, &existing, nullptr);
        if (rc == SQLITE_OK) {
            const QByteArray migrationBytes = migrationId.toUtf8();
            sqlite3_bind_text(
                existing, 1, migrationBytes.constData(),
                -1, SQLITE_TRANSIENT);
            rc = sqlite3_step(existing);
        }
        if (rc == SQLITE_ROW) {
            const bool same =
                QString::fromUtf8(
                    reinterpret_cast<const char *>(
                        sqlite3_column_text(existing, 0))) ==
                    manifestHash &&
                QString::fromUtf8(
                    reinterpret_cast<const char *>(
                        sqlite3_column_text(existing, 1))) ==
                    totalPayloadHash &&
                sqlite3_column_int(existing, 2) == sampleCount &&
                sqlite3_column_int(existing, 3) == chunkCount &&
                QByteArray(reinterpret_cast<const char *>(
                    sqlite3_column_text(existing, 4))) ==
                    chunkHashesJson &&
                QByteArray(reinterpret_cast<const char *>(
                    sqlite3_column_text(existing, 5))) ==
                    workoutJson &&
                QByteArray(reinterpret_cast<const char *>(
                    sqlite3_column_text(existing, 6))) ==
                    workoutMetricsJson &&
                QByteArray(reinterpret_cast<const char *>(
                    sqlite3_column_text(existing, 7))) ==
                    manifestJson &&
                QString::fromUtf8(
                    reinterpret_cast<const char *>(
                        sqlite3_column_text(existing, 10))) ==
                    legacySourceId &&
                QString::fromUtf8(
                    reinterpret_cast<const char *>(
                        sqlite3_column_text(existing, 11))) ==
                    sourceId &&
                QString::fromUtf8(
                    reinterpret_cast<const char *>(
                        sqlite3_column_text(existing, 12))) ==
                    sourceHash;
            sqlite3_finalize(existing);
            if (!same) {
                exec("ROLLBACK");
                return failure(
                    QStringLiteral("workout manifest identity conflict"),
                    false, operation, key, migrationId);
            }
            exec("COMMIT");
            QJsonObject reply;
            reply[QStringLiteral("accepted")] = true;
            reply[QStringLiteral("persistence_authoritative")] =
                false;
            reply[QStringLiteral("operation")] = operation;
            reply[QStringLiteral("status")] =
                QStringLiteral("duplicate_manifest");
            reply[QStringLiteral("sample_count")] = sampleCount;
            reply[QStringLiteral("chunk_count")] = chunkCount;
            reply[QStringLiteral("workout_metrics_count")] =
                workoutMetrics.size();
            reply[QStringLiteral("retryable")] = false;
            commonFields(reply);
            return reply;
        }
        sqlite3_finalize(existing);
        if (rc != SQLITE_DONE) {
            exec("ROLLBACK");
            return failure(
                QStringLiteral("could not inspect workout manifest"),
                true, operation, key, migrationId);
        }

        sqlite3_stmt *sourceManifest = nullptr;
        rc = sqlite3_prepare_v2(
            m_db,
            "SELECT migration_id FROM workout_import_manifests "
            "WHERE legacy_source_id=?",
            -1, &sourceManifest, nullptr);
        if (rc == SQLITE_OK) {
            const QByteArray legacyBytes =
                legacySourceId.toUtf8();
            sqlite3_bind_text(
                sourceManifest, 1, legacyBytes.constData(),
                -1, SQLITE_TRANSIENT);
            rc = sqlite3_step(sourceManifest);
        }
        if (rc == SQLITE_ROW) {
            sqlite3_finalize(sourceManifest);
            exec("ROLLBACK");
            return failure(
                QStringLiteral(
                    "legacy workout source already has a manifest"),
                false, operation, key, migrationId);
        }
        sqlite3_finalize(sourceManifest);
        if (rc != SQLITE_DONE) {
            exec("ROLLBACK");
            return failure(
                QStringLiteral(
                    "could not inspect workout source identity"),
                true, operation, key, migrationId);
        }

        sqlite3_stmt *insert = nullptr;
        rc = sqlite3_prepare_v2(
            m_db,
            "INSERT INTO workout_import_manifests "
            "(migration_id,idempotency_key,legacy_source_id,source_id,"
            "source_hash,manifest_sha256,total_payload_sha256,"
            "sample_count,chunk_count,chunk_sha256_json,workout_json,"
            "workout_metrics_json,manifest_json,status,created_at,"
            "updated_at) "
            "VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,'manifested',?,?)",
            -1, &insert, nullptr);
        const qint64 now =
            QDateTime::currentMSecsSinceEpoch();
        if (rc == SQLITE_OK) {
            const QByteArray migrationBytes = migrationId.toUtf8();
            const QByteArray keyBytes = key.toUtf8();
            const QByteArray legacyBytes = legacySourceId.toUtf8();
            const QByteArray sourceIdBytes = sourceId.toUtf8();
            const QByteArray sourceHashBytes = sourceHash.toUtf8();
            const QByteArray manifestHashBytes =
                manifestHash.toUtf8();
            const QByteArray totalHashBytes =
                totalPayloadHash.toUtf8();
            sqlite3_bind_text(
                insert, 1, migrationBytes.constData(),
                -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(
                insert, 2, keyBytes.constData(),
                -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(
                insert, 3, legacyBytes.constData(),
                -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(
                insert, 4, sourceIdBytes.constData(),
                -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(
                insert, 5, sourceHashBytes.constData(),
                -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(
                insert, 6, manifestHashBytes.constData(),
                -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(
                insert, 7, totalHashBytes.constData(),
                -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(insert, 8, sampleCount);
            sqlite3_bind_int(insert, 9, chunkCount);
            sqlite3_bind_text(
                insert, 10, chunkHashesJson.constData(),
                -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(
                insert, 11, workoutJson.constData(),
                -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(
                insert, 12, workoutMetricsJson.constData(),
                -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(
                insert, 13, manifestJson.constData(),
                -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(insert, 14, now);
            sqlite3_bind_int64(insert, 15, now);
            rc = sqlite3_step(insert);
        }
        sqlite3_finalize(insert);
        if (rc != SQLITE_DONE) {
            exec("ROLLBACK");
            return failure(
                QStringLiteral("could not persist workout manifest"),
                true, operation, key, migrationId);
        }
        if (!exec("COMMIT")) {
            exec("ROLLBACK");
            return failure(
                QStringLiteral("could not commit workout manifest"),
                true, operation, key, migrationId);
        }
        QJsonObject reply;
        reply[QStringLiteral("accepted")] = true;
        reply[QStringLiteral("persistence_authoritative")] = false;
        reply[QStringLiteral("operation")] = operation;
        reply[QStringLiteral("status")] =
            QStringLiteral("manifested");
        reply[QStringLiteral("sample_count")] = sampleCount;
        reply[QStringLiteral("chunk_count")] = chunkCount;
        reply[QStringLiteral("workout_metrics_count")] =
            workoutMetrics.size();
        reply[QStringLiteral("retryable")] = false;
        commonFields(reply);
        return reply;
    }

    const QJsonValue chunkCountValue =
        envelope.value(QStringLiteral("chunk_count"));
    const QJsonValue chunkIndexValue =
        envelope.value(QStringLiteral("chunk_index"));
    const QJsonValue chunkSampleCountValue =
        envelope.value(QStringLiteral("chunk_sample_count"));
    const QJsonValue samplesValue =
        envelope.value(QStringLiteral("samples"));
    const QString chunkHash =
        envelope.value(QStringLiteral("chunk_sha256")).toString();
    if (!chunkCountValue.isDouble() ||
        !chunkIndexValue.isDouble() ||
        !chunkSampleCountValue.isDouble() ||
        qFloor(chunkCountValue.toDouble()) !=
            chunkCountValue.toDouble() ||
        qFloor(chunkIndexValue.toDouble()) !=
            chunkIndexValue.toDouble() ||
        qFloor(chunkSampleCountValue.toDouble()) !=
            chunkSampleCountValue.toDouble() ||
        !samplesValue.isArray() ||
        !validSha256(chunkHash)) {
        return failure(
            QStringLiteral("workout append payload is invalid"),
            false, operation, key, migrationId);
    }
    const int chunkCount = chunkCountValue.toInt();
    const int chunkIndex = chunkIndexValue.toInt();
    const int chunkSampleCount =
        chunkSampleCountValue.toInt();
    const QJsonArray samples = samplesValue.toArray();
    if (chunkCount < 1 || chunkCount > 4096 ||
        chunkIndex < 0 || chunkIndex >= chunkCount ||
        chunkSampleCount < 0 ||
        samples.size() != chunkSampleCount) {
        return failure(
            QStringLiteral("workout append counts are invalid"),
            false, operation, key, migrationId);
    }
    for (const QJsonValue &sample : samples) {
        if (!sample.isObject()) {
            return failure(
                QStringLiteral(
                    "workout chunk sample must be an object"),
                false, operation, key, migrationId);
        }
    }
    const QString actualChunkHash =
        sha256(QJsonDocument(samples).toJson(
            QJsonDocument::Compact));
    if (actualChunkHash.compare(
            chunkHash, Qt::CaseInsensitive) != 0) {
        return failure(
            QStringLiteral("workout chunk_sha256 mismatch"),
            false, operation, key, migrationId);
    }

    struct Manifest {
        QString manifestHash;
        QString totalHash;
        QString sourceId;
        QString sourceHash;
        QString legacySourceId;
        int sampleCount = 0;
        int chunkCount = 0;
        QJsonArray chunkHashes;
        QJsonObject workout;
        QJsonArray workoutMetrics;
        QString status;
        QString sessionId;
    };
    Manifest manifest;
    sqlite3_stmt *manifestStmt = nullptr;
    int rc = sqlite3_prepare_v2(
        m_db,
        "SELECT manifest_sha256,total_payload_sha256,"
        "source_id,source_hash,legacy_source_id,sample_count,"
        "chunk_count,chunk_sha256_json,workout_json,"
        "workout_metrics_json,status,session_id,idempotency_key "
        "FROM workout_import_manifests WHERE migration_id=?",
        -1, &manifestStmt, nullptr);
    if (rc != SQLITE_OK) {
        return failure(
            QStringLiteral("could not inspect workout manifest"),
            true, operation, key, migrationId);
    }
    const QByteArray migrationBytes = migrationId.toUtf8();
    sqlite3_bind_text(
        manifestStmt, 1, migrationBytes.constData(),
        -1, SQLITE_TRANSIENT);
    rc = sqlite3_step(manifestStmt);
    if (rc != SQLITE_ROW) {
        sqlite3_finalize(manifestStmt);
        return failure(
            rc == SQLITE_DONE
                ? QStringLiteral("workout manifest not found")
                : QStringLiteral(
                      "could not inspect workout manifest"),
            rc != SQLITE_DONE, operation, key, migrationId);
    }
    const auto columnText = [manifestStmt](int column) {
        return QString::fromUtf8(reinterpret_cast<const char *>(
            sqlite3_column_text(manifestStmt, column)));
    };
    manifest.manifestHash = columnText(0);
    manifest.totalHash = columnText(1);
    manifest.sourceId = columnText(2);
    manifest.sourceHash = columnText(3);
    manifest.legacySourceId = columnText(4);
    manifest.sampleCount = sqlite3_column_int(manifestStmt, 5);
    manifest.chunkCount = sqlite3_column_int(manifestStmt, 6);
    QJsonDocument chunkDocument =
        QJsonDocument::fromJson(
            QByteArray(reinterpret_cast<const char *>(
                sqlite3_column_text(manifestStmt, 7))));
    QJsonDocument workoutDocument =
        QJsonDocument::fromJson(
            QByteArray(reinterpret_cast<const char *>(
                sqlite3_column_text(manifestStmt, 8))));
    QJsonDocument metricsDocument =
        QJsonDocument::fromJson(
            QByteArray(reinterpret_cast<const char *>(
                sqlite3_column_text(manifestStmt, 9))));
    manifest.status = columnText(10);
    if (sqlite3_column_type(manifestStmt, 11) != SQLITE_NULL)
        manifest.sessionId = columnText(11);
    const QString storedKey = columnText(12);
    sqlite3_finalize(manifestStmt);
    if (!chunkDocument.isArray() ||
        !workoutDocument.isObject() ||
        !metricsDocument.isArray()) {
        return failure(
            QStringLiteral("stored workout manifest is corrupt"),
            true, operation, key, migrationId);
    }
    manifest.chunkHashes = chunkDocument.array();
    manifest.workout = workoutDocument.object();
    manifest.workoutMetrics = metricsDocument.array();
    if (storedKey != key ||
        manifest.manifestHash != manifestHash ||
        manifest.totalHash != totalPayloadHash ||
        manifest.sourceId != sourceId ||
        manifest.legacySourceId != legacySourceId ||
        manifest.sourceHash != sourceHash ||
        manifest.chunkCount != chunkCount ||
        chunkIndex >= manifest.chunkHashes.size() ||
        manifest.chunkHashes.at(chunkIndex).toString().compare(
            chunkHash, Qt::CaseInsensitive) != 0) {
        return failure(
            QStringLiteral("workout append does not match manifest"),
            false, operation, key, migrationId);
    }

    const QByteArray samplesJson =
        QJsonDocument(samples).toJson(QJsonDocument::Compact);
    bool duplicateChunk = false;
    sqlite3_stmt *chunkStmt = nullptr;
    rc = sqlite3_prepare_v2(
        m_db,
        "SELECT chunk_sha256,chunk_sample_count,samples_json "
        "FROM workout_import_chunks "
        "WHERE migration_id=? AND chunk_index=?",
        -1, &chunkStmt, nullptr);
    if (rc != SQLITE_OK) {
        return failure(
            QStringLiteral("could not inspect workout chunk"),
            true, operation, key, migrationId);
    }
    sqlite3_bind_text(
        chunkStmt, 1, migrationBytes.constData(),
        -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(chunkStmt, 2, chunkIndex);
    rc = sqlite3_step(chunkStmt);
    if (rc == SQLITE_ROW) {
        duplicateChunk =
            QString::fromUtf8(reinterpret_cast<const char *>(
                sqlite3_column_text(chunkStmt, 0))) ==
                chunkHash &&
            sqlite3_column_int(chunkStmt, 1) ==
                chunkSampleCount &&
            QByteArray(reinterpret_cast<const char *>(
                sqlite3_column_text(chunkStmt, 2))) ==
                samplesJson;
        sqlite3_finalize(chunkStmt);
        if (!duplicateChunk) {
            return failure(
                QStringLiteral("workout chunk index conflict"),
                false, operation, key, migrationId);
        }
    } else {
        sqlite3_finalize(chunkStmt);
        if (rc != SQLITE_DONE) {
            return failure(
                QStringLiteral("could not inspect workout chunk"),
                true, operation, key, migrationId);
        }
    }

    if (!duplicateChunk) {
        if (!exec("BEGIN IMMEDIATE")) {
            return failure(
                QStringLiteral("could not begin workout chunk append"),
                true, operation, key, migrationId);
        }
        sqlite3_stmt *insertChunk = nullptr;
        rc = sqlite3_prepare_v2(
            m_db,
            "INSERT INTO workout_import_chunks "
            "(migration_id,chunk_index,chunk_sha256,"
            "chunk_sample_count,samples_json,created_at,updated_at) "
            "VALUES (?,?,?,?,?,?,?)",
            -1, &insertChunk, nullptr);
        const qint64 now =
            QDateTime::currentMSecsSinceEpoch();
        if (rc == SQLITE_OK) {
            const QByteArray chunkHashBytes =
                chunkHash.toUtf8();
            sqlite3_bind_text(
                insertChunk, 1, migrationBytes.constData(),
                -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(insertChunk, 2, chunkIndex);
            sqlite3_bind_text(
                insertChunk, 3, chunkHashBytes.constData(),
                -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(
                insertChunk, 4, chunkSampleCount);
            sqlite3_bind_text(
                insertChunk, 5, samplesJson.constData(),
                -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(insertChunk, 6, now);
            sqlite3_bind_int64(insertChunk, 7, now);
            rc = sqlite3_step(insertChunk);
        }
        sqlite3_finalize(insertChunk);
        if (rc != SQLITE_DONE ||
            !exec("COMMIT")) {
            exec("ROLLBACK");
            return failure(
                QStringLiteral("could not persist workout chunk"),
                true, operation, key, migrationId);
        }
    }

    int appendedChunkCount = 0;
    int appendedSampleCount = 0;
    sqlite3_stmt *countStmt = nullptr;
    rc = sqlite3_prepare_v2(
        m_db,
        "SELECT COUNT(*),COALESCE(SUM(chunk_sample_count),0) "
        "FROM workout_import_chunks WHERE migration_id=?",
        -1, &countStmt, nullptr);
    if (rc == SQLITE_OK) {
        sqlite3_bind_text(
            countStmt, 1, migrationBytes.constData(),
            -1, SQLITE_TRANSIENT);
        rc = sqlite3_step(countStmt);
    }
    if (rc == SQLITE_ROW) {
        appendedChunkCount = sqlite3_column_int(countStmt, 0);
        appendedSampleCount = sqlite3_column_int(countStmt, 1);
    }
    sqlite3_finalize(countStmt);
    if (rc != SQLITE_ROW) {
        return failure(
            QStringLiteral("could not count workout chunks"),
            true, operation, key, migrationId);
    }

    auto appendReply = [&](const QString &status,
                           bool authoritative,
                           const QString &sessionId) {
        QJsonObject reply;
        reply[QStringLiteral("accepted")] = true;
        reply[QStringLiteral("persistence_authoritative")] =
            authoritative;
        reply[QStringLiteral("operation")] = operation;
        reply[QStringLiteral("status")] = status;
        reply[QStringLiteral("chunk_count")] = chunkCount;
        reply[QStringLiteral("chunk_index")] = chunkIndex;
        reply[QStringLiteral("chunk_sha256")] = chunkHash;
        reply[QStringLiteral("appended_chunk_count")] =
            appendedChunkCount;
        reply[QStringLiteral("appended_sample_count")] =
            appendedSampleCount;
        reply[QStringLiteral("sample_count")] =
            manifest.sampleCount;
        reply[QStringLiteral("workout_metrics_count")] =
            manifest.workoutMetrics.size();
        reply[QStringLiteral("retryable")] = false;
        if (!sessionId.isEmpty())
            reply[QStringLiteral("session_id")] = sessionId;
        commonFields(reply);
        return reply;
    };

    auto committedReadback =
        [&](const QString &sessionId, QString *error) {
        if (sessionId.isEmpty()) {
            if (error)
                *error =
                    QStringLiteral(
                        "committed workout session is missing");
            return false;
        }
        QJsonArray persistedSamples;
        int persistedOffset = 0;
        while (true) {
            const QJsonObject page =
                workoutSamplesPage(
                    sessionId, persistedOffset,
                    MAX_WORKOUT_SAMPLE_PAGE_RESULTS);
            if (!page.value(QStringLiteral("found")).toBool()) {
                if (error)
                    *error = page.value(
                        QStringLiteral("error")).toString(
                            QStringLiteral(
                                "committed workout readback failed"));
                return false;
            }
            const QJsonArray pageSamples =
                page.value(QStringLiteral("samples")).toArray();
            for (const QJsonValue &sample : pageSamples)
                persistedSamples.append(sample);
            persistedOffset =
                page.value(QStringLiteral("next_offset")).toInt();
            if (!page.value(
                    QStringLiteral("truncated")).toBool())
                break;
        }
        QJsonObject persistedPayload;
        persistedPayload[QStringLiteral("workout")] =
            manifest.workout;
        persistedPayload[QStringLiteral("workout_metrics")] =
            manifest.workoutMetrics;
        persistedPayload[QStringLiteral("samples")] =
            persistedSamples;
        if (persistedSamples.size() != manifest.sampleCount ||
            sha256(compactJson(persistedPayload)).compare(
                manifest.totalHash,
                Qt::CaseInsensitive) != 0) {
            if (error)
                *error = QStringLiteral(
                    "committed workout sample/hash readback mismatch");
            return false;
        }
        const QJsonObject persistedWorkout =
            workoutDetails(
                sessionId,
                MAX_WORKOUT_SAMPLE_PAGE_RESULTS);
        const QJsonObject persistedState =
            persistedWorkout.value(
                QStringLiteral("workout")).toObject();
        if (!persistedWorkout.value(
                QStringLiteral("found")).toBool() ||
            persistedState.value(
                QStringLiteral("workout_payload")).toObject() !=
                manifest.workout ||
            persistedState.value(
                QStringLiteral("workout_metrics")).toArray() !=
                manifest.workoutMetrics ||
            persistedState.value(
                QStringLiteral("sample_count")).toInt() !=
                manifest.sampleCount ||
            persistedState.value(
                QStringLiteral("workout_metrics_count")).toInt() !=
                manifest.workoutMetrics.size() ||
            persistedState.value(
                QStringLiteral("legacy_source_id")).toString() !=
                legacySourceId ||
            persistedState.value(
                QStringLiteral("source_id")).toString() != sourceId ||
            persistedState.value(
                QStringLiteral("source_hash")).toString() !=
                sourceHash ||
            persistedState.value(
                QStringLiteral("manifest_sha256")).toString() !=
                manifestHash ||
            persistedState.value(
                QStringLiteral("total_payload_sha256")).toString() !=
                manifest.totalHash ||
            persistedState.value(
                QStringLiteral("chunk_count")).toInt() !=
                manifest.chunkCount ||
            persistedState.value(
                QStringLiteral("chunk_sha256")).toArray() !=
                manifest.chunkHashes ||
            persistedState.value(
                QStringLiteral("idempotency_key")).toString() !=
                key ||
            persistedState.value(
                QStringLiteral("migration_id")).toString() !=
                migrationId) {
            if (error)
                *error = QStringLiteral(
                    "committed workout state readback mismatch");
            return false;
        }
        return true;
    };

    if (manifest.status == QLatin1String("committed") &&
        !manifest.sessionId.isEmpty()) {
        QString readbackError;
        if (!committedReadback(
                manifest.sessionId, &readbackError)) {
            return failure(
                readbackError, true, operation, key, migrationId);
        }
        return appendReply(
            QStringLiteral("committed"), true,
            manifest.sessionId);
    }
    if (appendedChunkCount < manifest.chunkCount) {
        return appendReply(
            duplicateChunk
                ? QStringLiteral("duplicate_chunk")
                : QStringLiteral("chunk_appended"),
            false, QString());
    }
    if (appendedChunkCount != manifest.chunkCount ||
        appendedSampleCount != manifest.sampleCount) {
        return failure(
            QStringLiteral(
                "workout chunk count or sample count mismatch"),
            false, operation, key, migrationId);
    }

    QJsonArray allSamples;
    sqlite3_stmt *allChunks = nullptr;
    rc = sqlite3_prepare_v2(
        m_db,
        "SELECT chunk_index,chunk_sha256,chunk_sample_count,samples_json "
        "FROM workout_import_chunks WHERE migration_id=? "
        "ORDER BY chunk_index",
        -1, &allChunks, nullptr);
    if (rc != SQLITE_OK) {
        return failure(
            QStringLiteral("could not read workout chunks"),
            true, operation, key, migrationId);
    }
    sqlite3_bind_text(
        allChunks, 1, migrationBytes.constData(),
        -1, SQLITE_TRANSIENT);
    int expectedIndex = 0;
    bool chunksValid = true;
    while ((rc = sqlite3_step(allChunks)) == SQLITE_ROW) {
        const int index = sqlite3_column_int(allChunks, 0);
        const QString storedHash =
            QString::fromUtf8(reinterpret_cast<const char *>(
                sqlite3_column_text(allChunks, 1)));
        const int storedCount =
            sqlite3_column_int(allChunks, 2);
        const QJsonDocument storedSamples =
            QJsonDocument::fromJson(
                QByteArray(reinterpret_cast<const char *>(
                    sqlite3_column_text(allChunks, 3))));
        if (index != expectedIndex ||
            index >= manifest.chunkHashes.size() ||
            storedHash.compare(
                manifest.chunkHashes.at(index).toString(),
                Qt::CaseInsensitive) != 0 ||
            !storedSamples.isArray() ||
            storedSamples.array().size() != storedCount ||
            sha256(QJsonDocument(
                storedSamples.array()).toJson(
                    QJsonDocument::Compact)).compare(
                        storedHash, Qt::CaseInsensitive) != 0) {
            chunksValid = false;
            break;
        }
        for (const QJsonValue &sample : storedSamples.array())
            allSamples.append(sample);
        ++expectedIndex;
    }
    if (rc != SQLITE_DONE)
        chunksValid = false;
    if (expectedIndex != manifest.chunkCount)
        chunksValid = false;
    sqlite3_finalize(allChunks);
    if (!chunksValid ||
        allSamples.size() != manifest.sampleCount) {
        return failure(
            QStringLiteral("workout chunks failed exact readback"),
            true, operation, key, migrationId);
    }

    QJsonObject completePayload;
    completePayload[QStringLiteral("workout")] = manifest.workout;
    completePayload[QStringLiteral("workout_metrics")] =
        manifest.workoutMetrics;
    completePayload[QStringLiteral("samples")] = allSamples;
    const QString actualTotalHash =
        sha256(compactJson(completePayload));
    if (actualTotalHash.compare(
            manifest.totalHash, Qt::CaseInsensitive) != 0) {
        return failure(
            QStringLiteral("workout total_payload_sha256 mismatch"),
            false, operation, key, migrationId);
    }

    QJsonObject oneShot;
    oneShot[QStringLiteral("schema_version")] = 1;
    oneShot[QStringLiteral("idempotency_key")] = key;
    oneShot[QStringLiteral("migration_id")] = migrationId;
    oneShot[QStringLiteral("legacy_source_id")] = legacySourceId;
    oneShot[QStringLiteral("source_id")] = sourceId;
    oneShot[QStringLiteral("source_hash")] = sourceHash;
    oneShot[QStringLiteral("manifest_sha256")] = manifestHash;
    oneShot[QStringLiteral("total_payload_sha256")] = manifest.totalHash;
    oneShot[QStringLiteral("sample_count")] =
        manifest.sampleCount;
    oneShot[QStringLiteral("chunk_count")] =
        manifest.chunkCount;
    oneShot[QStringLiteral("chunk_sha256")] =
        manifest.chunkHashes;
    QJsonObject storedWorkout = manifest.workout;
    storedWorkout[QStringLiteral("legacy_source_id")] =
        legacySourceId;
    storedWorkout[QStringLiteral("source_id")] = sourceId;
    storedWorkout[QStringLiteral("source_hash")] = sourceHash;
    oneShot[QStringLiteral("workout")] = storedWorkout;
    oneShot[QStringLiteral("workout_payload")] =
        manifest.workout;
    oneShot[QStringLiteral("workout_metrics")] =
        manifest.workoutMetrics;
    oneShot[QStringLiteral("samples")] = allSamples;
    if (!exec("BEGIN IMMEDIATE")) {
        return failure(
            QStringLiteral(
                "could not begin authoritative workout import"),
            true, operation, key, migrationId);
    }
    auto finalFailure = [&](const QString &error, bool retryable) {
        exec("ROLLBACK");
        return failure(
            error, retryable, operation, key, migrationId);
    };
    QJsonObject committed = importWorkoutEnvelopeInternal(
        QString::fromUtf8(QJsonDocument(oneShot).toJson(
            QJsonDocument::Compact)),
        true, false);
    if (!committed.value(QStringLiteral("accepted")).toBool()) {
        exec("ROLLBACK");
        QJsonObject rejected = committed;
        rejected[QStringLiteral("operation")] = operation;
        rejected[QStringLiteral("migration_id")] = migrationId;
        rejected[QStringLiteral("legacy_source_id")] =
            legacySourceId;
        rejected[QStringLiteral("source_id")] = sourceId;
        rejected[QStringLiteral("source_hash")] = sourceHash;
        rejected[QStringLiteral("manifest_sha256")] =
            manifestHash;
        rejected[QStringLiteral("total_payload_sha256")] =
            manifest.totalHash;
        rejected[QStringLiteral("failed")] =
            QJsonArray{QJsonObject{
                {QStringLiteral("operation"), operation},
                {QStringLiteral("error"),
                 committed.value(QStringLiteral("error"))},
                {QStringLiteral("retryable"),
                 committed.value(
                     QStringLiteral("retryable")).toBool()}}};
        return rejected;
    }
    const QString sessionId =
        committed.value(QStringLiteral("session_id")).toString();
    if (sessionId.isEmpty()) {
        return finalFailure(
            QStringLiteral("committed workout session is missing"),
            true);
    }
    sqlite3_stmt *associateState = nullptr;
    rc = sqlite3_prepare_v2(
        m_db, "SELECT state_json FROM workout_state WHERE session_id=?",
        -1, &associateState, nullptr);
    if (rc != SQLITE_OK) {
        return finalFailure(
            QStringLiteral("could not read workout state for association"),
            true);
    }
    const QByteArray sessionBytes = sessionId.toUtf8();
    sqlite3_bind_text(
        associateState, 1, sessionBytes.constData(),
        -1, SQLITE_TRANSIENT);
    rc = sqlite3_step(associateState);
    QJsonDocument associatedDocument;
    if (rc == SQLITE_ROW) {
        associatedDocument = QJsonDocument::fromJson(
            QByteArray(reinterpret_cast<const char *>(
                sqlite3_column_text(associateState, 0))));
    }
    sqlite3_finalize(associateState);
    if (rc != SQLITE_ROW || !associatedDocument.isObject()) {
        return finalFailure(
            QStringLiteral("workout state association failed"), true);
    }
    QJsonObject associatedState = associatedDocument.object();
    associatedState[QStringLiteral("idempotency_key")] = key;
    associatedState[QStringLiteral("migration_id")] = migrationId;
    associatedState[QStringLiteral("legacy_source_id")] =
        legacySourceId;
    associatedState[QStringLiteral("source_id")] = sourceId;
    associatedState[QStringLiteral("source_hash")] = sourceHash;
    associatedState[QStringLiteral("manifest_sha256")] =
        manifestHash;
    associatedState[QStringLiteral("total_payload_sha256")] =
        manifest.totalHash;
    associatedState[QStringLiteral("sample_count")] =
        manifest.sampleCount;
    associatedState[QStringLiteral("chunk_count")] =
        manifest.chunkCount;
    associatedState[QStringLiteral("chunk_sha256")] =
        manifest.chunkHashes;
    associatedState[QStringLiteral("workout_payload")] =
        manifest.workout;
    associatedState[QStringLiteral("workout_metrics")] =
        manifest.workoutMetrics;
    associatedState[QStringLiteral("workout_metrics_count")] =
        manifest.workoutMetrics.size();
    for (auto it = manifest.workout.constBegin();
         it != manifest.workout.constEnd(); ++it) {
        associatedState[it.key()] = it.value();
    }
    sqlite3_stmt *associateUpdate = nullptr;
    rc = sqlite3_prepare_v2(
        m_db,
        "UPDATE workout_state SET state_json=? WHERE session_id=?",
        -1, &associateUpdate, nullptr);
    if (rc == SQLITE_OK) {
        const QByteArray associatedBytes =
            QJsonDocument(associatedState).toJson(
                QJsonDocument::Compact);
        sqlite3_bind_text(
            associateUpdate, 1, associatedBytes.constData(),
            -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(
            associateUpdate, 2, sessionBytes.constData(),
            -1, SQLITE_TRANSIENT);
        rc = sqlite3_step(associateUpdate);
    }
    sqlite3_finalize(associateUpdate);
    if (rc != SQLITE_DONE) {
        return finalFailure(
            QStringLiteral("could not associate workout state"),
            true);
    }
    sqlite3_stmt *associateImport = nullptr;
    rc = sqlite3_prepare_v2(
        m_db,
        "UPDATE workout_imports SET legacy_source_id=?,"
        "legacy_source_hash=?,source_id=?,source_hash=?,"
        "migration_id=?,manifest_sha256=?,"
        "total_payload_sha256=?,source_payload_hash=?,updated_at=? "
        "WHERE session_id=?",
        -1, &associateImport, nullptr);
    if (rc == SQLITE_OK) {
        const qint64 now =
            QDateTime::currentMSecsSinceEpoch();
        const QByteArray legacyBytes = legacySourceId.toUtf8();
        const QByteArray sourceIdBytes = sourceId.toUtf8();
        const QByteArray sourceHashBytes = sourceHash.toUtf8();
        const QByteArray migrationIdBytes = migrationId.toUtf8();
        const QByteArray manifestHashBytes =
            manifestHash.toUtf8();
        const QByteArray totalHashBytes =
            manifest.totalHash.toUtf8();
        const QByteArray sourcePayloadBytes =
            actualTotalHash.toUtf8();
        sqlite3_bind_text(
            associateImport, 1, legacyBytes.constData(),
            -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(
            associateImport, 2, sourceHashBytes.constData(),
            -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(
            associateImport, 3, sourceIdBytes.constData(),
            -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(
            associateImport, 4, sourceHashBytes.constData(),
            -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(
            associateImport, 5, migrationIdBytes.constData(),
            -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(
            associateImport, 6, manifestHashBytes.constData(),
            -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(
            associateImport, 7, totalHashBytes.constData(),
            -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(
            associateImport, 8, sourcePayloadBytes.constData(),
            -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(associateImport, 9, now);
        sqlite3_bind_text(
            associateImport, 10, sessionBytes.constData(),
            -1, SQLITE_TRANSIENT);
        rc = sqlite3_step(associateImport);
    }
    const bool importAssociated =
        rc == SQLITE_DONE && sqlite3_changes(m_db) == 1;
    sqlite3_finalize(associateImport);
    if (!importAssociated) {
        return finalFailure(
            QStringLiteral("could not associate workout import"),
            true);
    }
    QString committedReadbackError;
    if (!committedReadback(
            sessionId, &committedReadbackError)) {
        return finalFailure(committedReadbackError, true);
    }
    sqlite3_stmt *completeStmt = nullptr;
    rc = sqlite3_prepare_v2(
        m_db,
        "UPDATE workout_import_manifests "
        "SET status='committed',session_id=?,updated_at=? "
        "WHERE migration_id=? AND manifest_sha256=?",
        -1, &completeStmt, nullptr);
    if (rc == SQLITE_OK) {
        const qint64 now =
            QDateTime::currentMSecsSinceEpoch();
        const QByteArray sessionBytes = sessionId.toUtf8();
        const QByteArray manifestBytes = manifestHash.toUtf8();
        sqlite3_bind_text(
            completeStmt, 1, sessionBytes.constData(),
            -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(completeStmt, 2, now);
        sqlite3_bind_text(
            completeStmt, 3, migrationBytes.constData(),
            -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(
            completeStmt, 4, manifestBytes.constData(),
            -1, SQLITE_TRANSIENT);
        rc = sqlite3_step(completeStmt);
    }
    const bool updated =
        rc == SQLITE_DONE && sqlite3_changes(m_db) == 1;
    sqlite3_finalize(completeStmt);
    if (!updated || !exec("COMMIT")) {
        exec("ROLLBACK");
        return failure(
            QStringLiteral(
                "could not record committed workout manifest"),
            true, operation, key, migrationId);
    }
    appendedChunkCount = manifest.chunkCount;
    appendedSampleCount = manifest.sampleCount;
    return appendReply(
        QStringLiteral("committed"), true, sessionId);
}

QJsonObject HealthStore::importLegacyHealthBatch(
    const QString &payloadJson)
{
    const QByteArray bytes = payloadJson.toUtf8();
    if (bytes.size() > kLegacyMaxJsonBytes) {
        return legacyFailure(
            QStringLiteral("legacy import batch exceeds 1 MiB"),
            false, 0, QString(), 0, 0, QString(), QString());
    }
    QJsonParseError parseError;
    const QJsonDocument document =
        QJsonDocument::fromJson(bytes, &parseError);
    if (parseError.error != QJsonParseError::NoError ||
        !document.isObject()) {
        return legacyFailure(
            QStringLiteral("legacy import batch JSON is invalid"),
            false, 0, QString(), 0, 0, QString(), QString());
    }
    const QJsonObject batch = document.object();
    const QSet<QString> requiredFields = {
        QStringLiteral("migration_version"),
        QStringLiteral("kind"),
        QStringLiteral("offset"),
        QStringLiteral("limit"),
        QStringLiteral("source_path"),
        QStringLiteral("source_sha256"),
        QStringLiteral("source_sha256_after"),
        QStringLiteral("rows"),
        QStringLiteral("row_count"),
        QStringLiteral("state"),
        QStringLiteral("contract_available"),
        QStringLiteral("batch_sha256")};
    for (const QString &field : requiredFields) {
        if (!batch.contains(field)) {
            return legacyFailure(
                QStringLiteral("legacy import field missing:") + field,
                false, 0, QString(), 0, 0,
                batch.value(QStringLiteral("batch_sha256")).toString(),
                batch.value(QStringLiteral("source_sha256")).toString());
        }
    }
    const QJsonValue versionValue =
        batch.value(QStringLiteral("migration_version"));
    if (!versionValue.isDouble() ||
        versionValue.toDouble() != kLegacyImportVersion) {
        return legacyFailure(
            QStringLiteral("unsupported legacy migration version"),
            false, 0,
            batch.value(QStringLiteral("kind")).toString(),
            0, 0,
            batch.value(QStringLiteral("batch_sha256")).toString(),
            batch.value(QStringLiteral("source_sha256")).toString());
    }
    const int version = kLegacyImportVersion;
    const QString kind =
        batch.value(QStringLiteral("kind")).toString().trimmed();
    const QJsonValue offsetValue =
        batch.value(QStringLiteral("offset"));
    const QJsonValue limitValue =
        batch.value(QStringLiteral("limit"));
    const QJsonValue rowCountValue =
        batch.value(QStringLiteral("row_count"));
    const bool integralNumbers =
        offsetValue.isDouble() &&
        limitValue.isDouble() &&
        rowCountValue.isDouble() &&
        qFloor(offsetValue.toDouble()) ==
            offsetValue.toDouble() &&
        qFloor(limitValue.toDouble()) ==
            limitValue.toDouble() &&
        qFloor(rowCountValue.toDouble()) ==
            rowCountValue.toDouble() &&
        offsetValue.toDouble() >= 0 &&
        offsetValue.toDouble() <= INT_MAX &&
        limitValue.toDouble() >= 0 &&
        limitValue.toDouble() <= INT_MAX &&
        rowCountValue.toDouble() >= 0 &&
        rowCountValue.toDouble() <= INT_MAX;
    const int offset =
        integralNumbers ? static_cast<int>(offsetValue.toDouble()) : 0;
    const int limit =
        integralNumbers ? static_cast<int>(limitValue.toDouble()) : 0;
    const int declaredRowCount =
        integralNumbers ? static_cast<int>(rowCountValue.toDouble()) : -1;
    const QString sourcePath =
        batch.value(QStringLiteral("source_path")).toString();
    const QString sourceHash =
        batch.value(QStringLiteral("source_sha256")).toString();
    const QString sourceHashAfter =
        batch.value(QStringLiteral("source_sha256_after")).toString();
    const QString batchHash =
        batch.value(QStringLiteral("batch_sha256")).toString();
    const auto failBatch = [&](
        const QString &error, bool retryable,
        const QString &sourceId = QString()) {
        return legacyFailure(
            error, retryable, version, kind, offset,
            qMax(0, declaredRowCount), batchHash,
            sourceHash, sourceId);
    };
    if (!legacyKindSupported(kind)) {
        return failBatch(
            QStringLiteral("unsupported legacy source kind"), false);
    }
    if (!integralNumbers || offset < 0 || limit < 1 ||
        limit > kLegacyBatchMaxRows ||
        declaredRowCount < 0 ||
        declaredRowCount > kLegacyBatchMaxRows) {
        return failBatch(
            QStringLiteral("legacy batch cursor or row bound invalid"),
            false);
    }
    if (sourcePath.trimmed().isEmpty() ||
        sourcePath.toUtf8().size() > 4096 ||
        !batch.value(QStringLiteral("state")).isString() ||
        !batch.value(QStringLiteral("contract_available")).isBool() ||
        !validSha256(sourceHash) ||
        !validSha256(sourceHashAfter) ||
        sourceHash.compare(sourceHashAfter,
                           Qt::CaseSensitive) != 0 ||
        !validSha256(batchHash)) {
        return failBatch(
            QStringLiteral("legacy source contract metadata is invalid"),
            false);
    }
    const QJsonValue rowsValue =
        batch.value(QStringLiteral("rows"));
    if (!rowsValue.isArray()) {
        return failBatch(
            QStringLiteral("legacy batch rows are invalid"), false);
    }
    const QJsonArray rows = rowsValue.toArray();
    if (rows.size() != declaredRowCount) {
        return failBatch(
            QStringLiteral("legacy batch row_count does not match rows"),
            false);
    }
    QJsonObject canonicalBatch = batch;
    canonicalBatch.remove(QStringLiteral("batch_sha256"));
    const QString expectedBatchHash =
        sha256(compactJson(canonicalBatch));
    if (batchHash.compare(
            expectedBatchHash, Qt::CaseInsensitive) != 0) {
        return failBatch(
            QStringLiteral("legacy batch_sha256 mismatch"), false);
    }

    struct LegacyRow {
        QString sourceId;
        QString sourceHash;
        QByteArray payloadJson;
        QString payloadHash;
        QString destinationId;
        QString expectedSourcePath;
        QString expectedSourceSha256;
        QString expectedBatchSha256;
        bool skipped = false;
    };
    QVector<LegacyRow> parsedRows;
    QSet<QString> sourceIds;
    for (const QJsonValue &rowValue : rows) {
        if (!rowValue.isObject()) {
            return failBatch(
                QStringLiteral("legacy row is not an object"), false);
        }
        const QJsonObject row = rowValue.toObject();
        const QString rowKind =
            row.value(QStringLiteral("kind")).toString();
        const QString sourceId =
            row.value(QStringLiteral("source_id")).toString();
        const QString rowHash =
            row.value(QStringLiteral("source_hash")).toString();
        const QJsonValue payloadValue =
            row.value(QStringLiteral("payload"));
        if (rowKind != kind || sourceId.trimmed().isEmpty() ||
            sourceId.size() > 1024 ||
            !validSha256(rowHash) ||
            !payloadValue.isObject() ||
            sourceIds.contains(sourceId)) {
            return failBatch(
                QStringLiteral(
                    "legacy row kind/source/hash is invalid or duplicate"),
                false, sourceId);
        }
        sourceIds.insert(sourceId);
        const QByteArray payloadJsonBytes =
            compactJson(payloadValue.toObject());
        const QString payloadHash =
            sha256(payloadJsonBytes);
        if (payloadHash.compare(rowHash, Qt::CaseInsensitive) != 0) {
            return failBatch(
                QStringLiteral("legacy row source_hash mismatch"),
                false, sourceId);
        }
        LegacyRow parsed;
        parsed.sourceId = sourceId;
        parsed.sourceHash = rowHash.toLower();
        parsed.payloadJson = payloadJsonBytes;
        parsed.payloadHash = payloadHash;
        parsed.destinationId =
            legacyDestinationId(version, kind, sourceId);
        parsed.expectedSourcePath = sourcePath;
        parsed.expectedSourceSha256 = sourceHash;
        parsed.expectedBatchSha256 = batchHash;
        parsedRows.append(parsed);
    }

    if (!m_db) {
        return failBatch(
            QStringLiteral("legacy health store is unavailable"),
            true);
    }
    if (!exec("BEGIN IMMEDIATE")) {
        return failBatch(
            QStringLiteral("could not begin legacy import"),
            true);
    }

    sqlite3_stmt *selectStmt = nullptr;
    int rc = sqlite3_prepare_v2(
        m_db,
        "SELECT source_hash,payload_hash,payload_json,"
        "destination_type,destination_id,status,"
        "source_path,source_sha256,batch_sha256 "
        "FROM legacy_health_imports "
        "WHERE migration_version=? AND kind=? AND source_id=?",
        -1, &selectStmt, nullptr);
    if (rc != SQLITE_OK) {
        sqlite3_finalize(selectStmt);
        exec("ROLLBACK");
        return failBatch(
            QStringLiteral("could not prepare legacy import readback"),
            true);
    }

    const QByteArray kindBytes = kind.toUtf8();
    for (LegacyRow &row : parsedRows) {
        sqlite3_reset(selectStmt);
        sqlite3_clear_bindings(selectStmt);
        const QByteArray sourceIdBytes = row.sourceId.toUtf8();
        sqlite3_bind_int(selectStmt, 1, version);
        sqlite3_bind_text(
            selectStmt, 2, kindBytes.constData(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(
            selectStmt, 3, sourceIdBytes.constData(), -1, SQLITE_TRANSIENT);
        rc = sqlite3_step(selectStmt);
        if (rc == SQLITE_DONE)
            continue;
        if (rc != SQLITE_ROW) {
            sqlite3_finalize(selectStmt);
            exec("ROLLBACK");
            return failBatch(
                QStringLiteral("legacy import conflict lookup failed"),
                true, row.sourceId);
        }
        const QString existingSourceHash =
            QString::fromUtf8(reinterpret_cast<const char *>(
                sqlite3_column_text(selectStmt, 0)));
        const QString existingPayloadHash =
            QString::fromUtf8(reinterpret_cast<const char *>(
                sqlite3_column_text(selectStmt, 1)));
        const QByteArray existingPayload =
            reinterpret_cast<const char *>(
                sqlite3_column_text(selectStmt, 2));
        const QString destinationType =
            QString::fromUtf8(reinterpret_cast<const char *>(
                sqlite3_column_text(selectStmt, 3)));
        const QString destinationId =
            QString::fromUtf8(reinterpret_cast<const char *>(
                sqlite3_column_text(selectStmt, 4)));
        const QString status =
            QString::fromUtf8(reinterpret_cast<const char *>(
                sqlite3_column_text(selectStmt, 5)));
        row.skipped = true;
        if (existingSourceHash != row.sourceHash ||
            existingPayloadHash != row.payloadHash ||
            existingPayload != row.payloadJson ||
            destinationType != kind ||
            destinationId != row.destinationId ||
            status != QLatin1String("accepted")) {
            sqlite3_finalize(selectStmt);
            exec("ROLLBACK");
            return failBatch(
                QStringLiteral(
                    "legacy source hash/payload conflict"),
                false, row.sourceId);
        }
        row.expectedSourcePath =
            QString::fromUtf8(reinterpret_cast<const char *>(
                sqlite3_column_text(selectStmt, 6)));
        row.expectedSourceSha256 =
            QString::fromUtf8(reinterpret_cast<const char *>(
                sqlite3_column_text(selectStmt, 7)));
        row.expectedBatchSha256 =
            QString::fromUtf8(reinterpret_cast<const char *>(
                sqlite3_column_text(selectStmt, 8)));
    }
    sqlite3_finalize(selectStmt);

    sqlite3_stmt *insertStmt = nullptr;
    rc = sqlite3_prepare_v2(
        m_db,
        "INSERT INTO legacy_health_imports "
        "(migration_version,kind,source_id,source_hash,payload_hash,"
        "payload_json,destination_type,destination_id,status,source_path,"
        "source_sha256,batch_sha256,created_at,updated_at) "
        "VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
        -1, &insertStmt, nullptr);
    if (rc != SQLITE_OK) {
        sqlite3_finalize(insertStmt);
        exec("ROLLBACK");
        return failBatch(
            QStringLiteral("could not prepare legacy import insert"),
            true);
    }
    const qint64 now =
        QDateTime::currentMSecsSinceEpoch();
    const QByteArray sourcePathBytes = sourcePath.toUtf8();
    const QByteArray sourceHashBytes = sourceHash.toUtf8();
    const QByteArray batchHashBytes = batchHash.toUtf8();
    for (const LegacyRow &row : parsedRows) {
        if (row.skipped)
            continue;
        sqlite3_reset(insertStmt);
        sqlite3_clear_bindings(insertStmt);
        const QByteArray sourceId = row.sourceId.toUtf8();
        const QByteArray sourceRowHash = row.sourceHash.toUtf8();
        const QByteArray payloadHash = row.payloadHash.toUtf8();
        const QByteArray destinationId = row.destinationId.toUtf8();
        sqlite3_bind_int(insertStmt, 1, version);
        sqlite3_bind_text(
            insertStmt, 2, kindBytes.constData(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(
            insertStmt, 3, sourceId.constData(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(
            insertStmt, 4, sourceRowHash.constData(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(
            insertStmt, 5, payloadHash.constData(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(
            insertStmt, 6, row.payloadJson.constData(),
            -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(
            insertStmt, 7, kindBytes.constData(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(
            insertStmt, 8, destinationId.constData(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(
            insertStmt, 9, "accepted", -1, SQLITE_STATIC);
        sqlite3_bind_text(
            insertStmt, 10, sourcePathBytes.constData(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(
            insertStmt, 11, sourceHashBytes.constData(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(
            insertStmt, 12, batchHashBytes.constData(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(insertStmt, 13, now);
        sqlite3_bind_int64(insertStmt, 14, now);
        rc = sqlite3_step(insertStmt);
        if (rc != SQLITE_DONE) {
            sqlite3_finalize(insertStmt);
            exec("ROLLBACK");
            return failBatch(
                QStringLiteral("could not persist legacy import row"),
                true, row.sourceId);
        }
    }
    sqlite3_finalize(insertStmt);

    sqlite3_stmt *readbackStmt = nullptr;
    rc = sqlite3_prepare_v2(
        m_db,
        "SELECT migration_version,kind,source_id,"
        "source_hash,payload_hash,payload_json,"
        "destination_type,destination_id,status,"
        "source_path,source_sha256,batch_sha256 "
        "FROM legacy_health_imports "
        "WHERE destination_id=?",
        -1, &readbackStmt, nullptr);
    if (rc != SQLITE_OK) {
        sqlite3_finalize(readbackStmt);
        exec("ROLLBACK");
        return failBatch(
            QStringLiteral("could not prepare legacy readback"), true);
    }
    for (const LegacyRow &row : parsedRows) {
        sqlite3_reset(readbackStmt);
        sqlite3_clear_bindings(readbackStmt);
        const QByteArray destinationId =
            row.destinationId.toUtf8();
        sqlite3_bind_text(
            readbackStmt, 1, destinationId.constData(),
            -1, SQLITE_TRANSIENT);
        rc = sqlite3_step(readbackStmt);
        const bool exact = rc == SQLITE_ROW &&
            sqlite3_column_int(readbackStmt, 0) == version &&
            QString::fromUtf8(reinterpret_cast<const char *>(
                sqlite3_column_text(readbackStmt, 1))) == kind &&
            QString::fromUtf8(reinterpret_cast<const char *>(
                sqlite3_column_text(readbackStmt, 2))) ==
                row.sourceId &&
            QString::fromUtf8(reinterpret_cast<const char *>(
                sqlite3_column_text(readbackStmt, 3))) ==
                row.sourceHash &&
            QString::fromUtf8(reinterpret_cast<const char *>(
                sqlite3_column_text(readbackStmt, 4))) ==
                row.payloadHash &&
            QByteArray(reinterpret_cast<const char *>(
                sqlite3_column_text(readbackStmt, 5))) ==
                row.payloadJson &&
            QString::fromUtf8(reinterpret_cast<const char *>(
                sqlite3_column_text(readbackStmt, 6))) == kind &&
            QString::fromUtf8(reinterpret_cast<const char *>(
                sqlite3_column_text(readbackStmt, 7))) ==
                row.destinationId &&
            QString::fromUtf8(reinterpret_cast<const char *>(
                sqlite3_column_text(readbackStmt, 8))) ==
                QLatin1String("accepted") &&
            QString::fromUtf8(reinterpret_cast<const char *>(
                sqlite3_column_text(readbackStmt, 9))) ==
                row.expectedSourcePath &&
            QString::fromUtf8(reinterpret_cast<const char *>(
                sqlite3_column_text(readbackStmt, 10))) ==
                row.expectedSourceSha256 &&
            QString::fromUtf8(reinterpret_cast<const char *>(
                sqlite3_column_text(readbackStmt, 11))) ==
                row.expectedBatchSha256;
        if (!exact) {
            sqlite3_finalize(readbackStmt);
            exec("ROLLBACK");
            return failBatch(
                QStringLiteral("legacy import readback mismatch"),
                true, row.sourceId);
        }
    }
    sqlite3_finalize(readbackStmt);
    if (!exec("COMMIT")) {
        exec("ROLLBACK");
        return failBatch(
            QStringLiteral("could not commit legacy import"), true);
    }

    QJsonArray acceptedIds;
    QJsonArray destinations;
    int copied = 0;
    int skipped = 0;
    for (const LegacyRow &row : parsedRows) {
        acceptedIds.append(row.sourceId);
        QJsonObject destination;
        destination[QStringLiteral("source_id")] = row.sourceId;
        destination[QStringLiteral("destination_id")] =
            row.destinationId;
        destination[QStringLiteral("destination_type")] = kind;
        destination[QStringLiteral("status")] =
            row.skipped ? QStringLiteral("skipped")
                        : QStringLiteral("copied");
        destinations.append(destination);
        if (row.skipped)
            ++skipped;
        else
            ++copied;
    }
    QJsonObject result;
    result[QStringLiteral("accepted")] = true;
    result[QStringLiteral("persistence_authoritative")] = true;
    result[QStringLiteral("migration_version")] = version;
    result[QStringLiteral("kind")] = kind;
    result[QStringLiteral("batch_sha256")] = batchHash;
    result[QStringLiteral("accepted_batch_sha256")] = batchHash;
    result[QStringLiteral("source_sha256")] = sourceHash;
    result[QStringLiteral("copied_count")] = copied;
    result[QStringLiteral("skipped_count")] = skipped;
    result[QStringLiteral("failed_count")] = 0;
    result[QStringLiteral("row_count")] = parsedRows.size();
    result[QStringLiteral("next_offset")] =
        offset + parsedRows.size();
    result[QStringLiteral("retryable")] = false;
    result[QStringLiteral("accepted_source_ids")] = acceptedIds;
    result[QStringLiteral("destinations")] = destinations;
    result[QStringLiteral("failed")] = QJsonArray();
    return result;
}

QJsonObject HealthStore::importedHealthRecord(
    const QString &destinationId) const
{
    QJsonObject result;
    result[QStringLiteral("found")] = false;
    if (!m_db) {
        result[QStringLiteral("error")] =
            QStringLiteral("health store unavailable");
        result[QStringLiteral("retryable")] = true;
        return result;
    }
    if (destinationId.trimmed().isEmpty() ||
        destinationId.size() > 256) {
        result[QStringLiteral("error")] =
            QStringLiteral("destination id is invalid");
        result[QStringLiteral("retryable")] = false;
        return result;
    }
    sqlite3_stmt *stmt = nullptr;
    const int prepare = sqlite3_prepare_v2(
        m_db,
        "SELECT migration_version,kind,source_id,source_hash,payload_hash,"
        "payload_json,destination_type,destination_id,status,source_path,"
        "source_sha256,batch_sha256,created_at,updated_at "
        "FROM legacy_health_imports WHERE destination_id=?",
        -1, &stmt, nullptr);
    if (prepare != SQLITE_OK) {
        result[QStringLiteral("error")] =
            QStringLiteral("legacy health read failed");
        result[QStringLiteral("retryable")] = true;
        return result;
    }
    const QByteArray idBytes = destinationId.toUtf8();
    sqlite3_bind_text(
        stmt, 1, idBytes.constData(), -1, SQLITE_TRANSIENT);
    const int rc = sqlite3_step(stmt);
    if (rc == SQLITE_DONE) {
        sqlite3_finalize(stmt);
        result[QStringLiteral("error")] =
            QStringLiteral("destination id not found");
        result[QStringLiteral("retryable")] = false;
        return result;
    }
    if (rc != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        result[QStringLiteral("error")] =
            QStringLiteral("legacy health read failed");
        result[QStringLiteral("retryable")] = true;
        return result;
    }
    const QJsonDocument payloadDocument =
        QJsonDocument::fromJson(
            QByteArray(reinterpret_cast<const char *>(
                sqlite3_column_text(stmt, 5))));
    if (!payloadDocument.isObject()) {
        sqlite3_finalize(stmt);
        result[QStringLiteral("error")] =
            QStringLiteral("legacy payload readback is corrupt");
        result[QStringLiteral("retryable")] = true;
        return result;
    }
    result[QStringLiteral("found")] = true;
    result[QStringLiteral("migration_version")] =
        sqlite3_column_int(stmt, 0);
    result[QStringLiteral("kind")] =
        QString::fromUtf8(reinterpret_cast<const char *>(
            sqlite3_column_text(stmt, 1)));
    result[QStringLiteral("source_id")] =
        QString::fromUtf8(reinterpret_cast<const char *>(
            sqlite3_column_text(stmt, 2)));
    result[QStringLiteral("source_hash")] =
        QString::fromUtf8(reinterpret_cast<const char *>(
            sqlite3_column_text(stmt, 3)));
    result[QStringLiteral("payload_hash")] =
        QString::fromUtf8(reinterpret_cast<const char *>(
            sqlite3_column_text(stmt, 4)));
    result[QStringLiteral("payload")] = payloadDocument.object();
    result[QStringLiteral("destination_type")] =
        QString::fromUtf8(reinterpret_cast<const char *>(
            sqlite3_column_text(stmt, 6)));
    result[QStringLiteral("destination_id")] =
        QString::fromUtf8(reinterpret_cast<const char *>(
            sqlite3_column_text(stmt, 7)));
    result[QStringLiteral("status")] =
        QString::fromUtf8(reinterpret_cast<const char *>(
            sqlite3_column_text(stmt, 8)));
    result[QStringLiteral("source_path")] =
        QString::fromUtf8(reinterpret_cast<const char *>(
            sqlite3_column_text(stmt, 9)));
    result[QStringLiteral("source_sha256")] =
        QString::fromUtf8(reinterpret_cast<const char *>(
            sqlite3_column_text(stmt, 10)));
    result[QStringLiteral("batch_sha256")] =
        QString::fromUtf8(reinterpret_cast<const char *>(
            sqlite3_column_text(stmt, 11)));
    result[QStringLiteral("created_at_ms")] =
        static_cast<double>(sqlite3_column_int64(stmt, 12));
    result[QStringLiteral("updated_at_ms")] =
        static_cast<double>(sqlite3_column_int64(stmt, 13));
    result[QStringLiteral("retryable")] = false;
    sqlite3_finalize(stmt);
    return result;
}

QJsonObject HealthStore::importedHealthRecords(
    const QString &kind, int offset, int limit) const
{
    QJsonObject result;
    result[QStringLiteral("found")] = false;
    result[QStringLiteral("kind")] = kind;
    result[QStringLiteral("offset")] = qMax(0, offset);
    result[QStringLiteral("limit")] =
        qBound(1, limit, kLegacyReadMaxRows);
    result[QStringLiteral("records")] = QJsonArray();
    if (!legacyKindSupported(kind)) {
        result[QStringLiteral("error")] =
            QStringLiteral("unsupported legacy source kind");
        result[QStringLiteral("retryable")] = false;
        return result;
    }
    if (!m_db) {
        result[QStringLiteral("error")] =
            QStringLiteral("health store unavailable");
        result[QStringLiteral("retryable")] = true;
        return result;
    }
    const int boundedOffset = qMax(0, offset);
    const int boundedLimit =
        qBound(1, limit, kLegacyReadMaxRows);
    sqlite3_stmt *stmt = nullptr;
    const int prepare = sqlite3_prepare_v2(
        m_db,
        "SELECT migration_version,kind,source_id,source_hash,payload_hash,"
        "payload_json,destination_type,destination_id,status,source_path,"
        "source_sha256,batch_sha256,created_at,updated_at "
        "FROM legacy_health_imports WHERE kind=? "
        "ORDER BY created_at,source_id LIMIT ? OFFSET ?",
        -1, &stmt, nullptr);
    if (prepare != SQLITE_OK) {
        result[QStringLiteral("error")] =
            QStringLiteral("legacy health list failed");
        result[QStringLiteral("retryable")] = true;
        return result;
    }
    const QByteArray kindBytes = kind.toUtf8();
    sqlite3_bind_text(
        stmt, 1, kindBytes.constData(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 2, boundedLimit + 1);
    sqlite3_bind_int(stmt, 3, boundedOffset);

    QJsonArray records;
    bool truncated = false;
    int count = 0;
    while (true) {
        const int rc = sqlite3_step(stmt);
        if (rc == SQLITE_DONE)
            break;
        if (rc != SQLITE_ROW) {
            sqlite3_finalize(stmt);
            result[QStringLiteral("error")] =
                QStringLiteral("legacy health list failed");
            result[QStringLiteral("retryable")] = true;
            return result;
        }
        if (count >= boundedLimit) {
            truncated = true;
            break;
        }
        const QJsonDocument payload =
            QJsonDocument::fromJson(
                QByteArray(reinterpret_cast<const char *>(
                    sqlite3_column_text(stmt, 5))));
        if (!payload.isObject()) {
            sqlite3_finalize(stmt);
            result[QStringLiteral("error")] =
                QStringLiteral("legacy payload readback is corrupt");
            result[QStringLiteral("retryable")] = true;
            return result;
        }
        QJsonObject record;
        record[QStringLiteral("migration_version")] =
            sqlite3_column_int(stmt, 0);
        record[QStringLiteral("kind")] =
            QString::fromUtf8(reinterpret_cast<const char *>(
                sqlite3_column_text(stmt, 1)));
        record[QStringLiteral("source_id")] =
            QString::fromUtf8(reinterpret_cast<const char *>(
                sqlite3_column_text(stmt, 2)));
        record[QStringLiteral("source_hash")] =
            QString::fromUtf8(reinterpret_cast<const char *>(
                sqlite3_column_text(stmt, 3)));
        record[QStringLiteral("payload_hash")] =
            QString::fromUtf8(reinterpret_cast<const char *>(
                sqlite3_column_text(stmt, 4)));
        record[QStringLiteral("payload")] = payload.object();
        record[QStringLiteral("destination_type")] =
            QString::fromUtf8(reinterpret_cast<const char *>(
                sqlite3_column_text(stmt, 6)));
        record[QStringLiteral("destination_id")] =
            QString::fromUtf8(reinterpret_cast<const char *>(
                sqlite3_column_text(stmt, 7)));
        record[QStringLiteral("status")] =
            QString::fromUtf8(reinterpret_cast<const char *>(
                sqlite3_column_text(stmt, 8)));
        record[QStringLiteral("source_path")] =
            QString::fromUtf8(reinterpret_cast<const char *>(
                sqlite3_column_text(stmt, 9)));
        record[QStringLiteral("source_sha256")] =
            QString::fromUtf8(reinterpret_cast<const char *>(
                sqlite3_column_text(stmt, 10)));
        record[QStringLiteral("batch_sha256")] =
            QString::fromUtf8(reinterpret_cast<const char *>(
                sqlite3_column_text(stmt, 11)));
        record[QStringLiteral("created_at_ms")] =
            static_cast<double>(sqlite3_column_int64(stmt, 12));
        record[QStringLiteral("updated_at_ms")] =
            static_cast<double>(sqlite3_column_int64(stmt, 13));
        records.append(record);
        if (QString::fromUtf8(
                QJsonDocument(records).toJson(QJsonDocument::Compact))
                .toUtf8().size() > kLegacyMaxJsonBytes) {
            records.removeLast();
            truncated = true;
            break;
        }
        ++count;
    }
    sqlite3_finalize(stmt);
    result[QStringLiteral("found")] = true;
    result[QStringLiteral("records")] = records;
    result[QStringLiteral("offset")] = boundedOffset;
    result[QStringLiteral("limit")] = boundedLimit;
    result[QStringLiteral("next_offset")] =
        boundedOffset + records.size();
    result[QStringLiteral("truncated")] = truncated;
    result[QStringLiteral("retryable")] = false;
    return result;
}

// ─── Sync watermarks ────────────────────────────────────────────────────────

qint64 HealthStore::syncWatermark(const QString &category) const
{
    if (!m_db) return 0;

    sqlite3_stmt *stmt = nullptr;
    int rc = sqlite3_prepare_v2(m_db,
        "SELECT acked_ts FROM sync_watermarks WHERE category = ?",
        -1, &stmt, nullptr);
    if (rc != SQLITE_OK) return 0;

    sqlite3_bind_text(stmt, 1, category.toUtf8().constData(), -1, SQLITE_TRANSIENT);

    qint64 ts = 0;
    if (sqlite3_step(stmt) == SQLITE_ROW)
        ts = sqlite3_column_int64(stmt, 0);

    sqlite3_finalize(stmt);
    return ts;
}

bool HealthStore::setSyncWatermark(const QString &category, qint64 ackedTs)
{
    if (!m_db) return false;

    sqlite3_stmt *stmt = nullptr;
    int rc = sqlite3_prepare_v2(m_db,
        "INSERT INTO sync_watermarks (category, acked_ts) VALUES (?, ?)"
        " ON CONFLICT(category) DO UPDATE SET "
        "acked_ts = MAX(sync_watermarks.acked_ts, excluded.acked_ts)",
        -1, &stmt, nullptr);
    if (rc != SQLITE_OK) return false;

    sqlite3_bind_text(stmt, 1, category.toUtf8().constData(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, ackedTs);

    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return rc == SQLITE_DONE;
}

bool HealthStore::runUpdate(const char *sql,
                            const std::function<void(sqlite3_stmt *)> &bind)
{
    sqlite3_stmt *stmt = nullptr;
    if (!m_db || sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    bind(stmt);
    const bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return ok;
}

bool HealthStore::noteUnsent(const QString &category, qint64 fromMs)
{
    const QByteArray name = category.toUtf8();
    return runUpdate(
        "UPDATE phone_unsent SET late_ms=MIN(late_ms,?) WHERE category=?",
        [&](sqlite3_stmt *stmt) {
        sqlite3_bind_int64(stmt, 1, fromMs);
        sqlite3_bind_text(stmt, 2, name.constData(), -1, SQLITE_STATIC);
    }) && (category != QLatin1String("steps") || noteFirstStep());
}

bool HealthStore::unsent(const QString &category, Unsent &unsent)
{
    unsent = Unsent();
    const QByteArray name = category.toUtf8();
    if (!runUpdate(
            "UPDATE phone_unsent SET from_ms=MIN(from_ms,late_ms), "
            "after_id=CASE WHEN late_ms<=from_ms OR after_ms<>from_ms "
            "THEN '' ELSE after_id END, "
            "late_ms=9223372036854775807 WHERE category=?",
            [&name](sqlite3_stmt *stmt) {
            sqlite3_bind_text(stmt, 1, name.constData(), -1, SQLITE_STATIC);
        }))
        return false;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db,
            "SELECT from_ms, after_id FROM phone_unsent WHERE category=?",
            -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    sqlite3_bind_text(stmt, 1, name.constData(), -1, SQLITE_STATIC);
    const int rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        unsent.fromMs = sqlite3_column_int64(stmt, 0);
        unsent.afterId = QString::fromUtf8(
            reinterpret_cast<const char *>(sqlite3_column_text(stmt, 1)));
    }
    sqlite3_finalize(stmt);
    return rc == SQLITE_ROW || rc == SQLITE_DONE;
}

bool HealthStore::settleUnsent(const QString &category, const Unsent &next)
{
    const QByteArray name = category.toUtf8();
    const QByteArray after = next.afterId.toUtf8();
    return runUpdate(
        "UPDATE phone_unsent SET from_ms=?1, after_ms=?1, after_id=?2 "
        "WHERE category=?3",
        [&](sqlite3_stmt *stmt) {
        sqlite3_bind_int64(stmt, 1, next.fromMs);
        sqlite3_bind_text(stmt, 2, after.constData(), after.size(),
                          SQLITE_STATIC);
        sqlite3_bind_text(stmt, 3, name.constData(), -1, SQLITE_STATIC);
    });
}

bool HealthStore::noteStepsZone(const QString &zone)
{
    const QByteArray name = zone.toUtf8();
    return runUpdate(
        "UPDATE phone_unsent SET zone=?1, from_ms=0 "
        "WHERE category='steps' AND zone IS NOT ?1", [&](sqlite3_stmt *stmt) {
        sqlite3_bind_text(stmt, 1, name.constData(), -1, SQLITE_STATIC);
    });
}

// ─── Maintenance ────────────────────────────────────────────────────────────

bool HealthStore::pruneOlderThan(int days)
{
    const QDate today = QDate::currentDate();
    const qint64 cutoff = today.addDays(-days).startOfDay().toMSecsSinceEpoch();
    const qint64 todayMs = today.startOfDay().toMSecsSinceEpoch();
    if (!exec("BEGIN IMMEDIATE"))
        return false;
    const auto bindCutoff = [cutoff](sqlite3_stmt *stmt) {
        sqlite3_bind_int64(stmt, 1, cutoff);
    };
    bool ok = runUpdate("DELETE FROM health_samples WHERE ts < ?",
                           bindCutoff);
    const int deleted = ok ? sqlite3_changes(m_db) : 0;
    // A later mark stays, unless a clock that was ahead set it.
    if (deleted > 0)
        ok = runUpdate(
            "UPDATE phone_unsent SET complete_from_ms=MAX(?1, "
            "CASE WHEN complete_from_ms<=?2 THEN complete_from_ms ELSE 0 END) "
            "WHERE category='steps'", [&](sqlite3_stmt *stmt) {
            bindCutoff(stmt);
            sqlite3_bind_int64(stmt, 2, todayMs);
        }) && noteFirstStep();
    // The nights go with the minutes they were made of.
    ok = ok && runUpdate(
             "DELETE FROM legacy_health_imports WHERE kind='sleep_session' "
             "AND source_path='mcu_hist' AND created_at < ?", bindCutoff) &&
        runUpdate(
             "DELETE FROM workout_state WHERE active = 0 AND updated_at < ?",
             bindCutoff) &&
        runUpdate("DELETE FROM workout_imports WHERE completed_at < ?",
                     bindCutoff) &&
        exec("COMMIT");
    if (!ok) {
        exec("ROLLBACK");
        return false;
    }
    if (deleted > 0)
        qInfo() << "HealthStore: Pruned" << deleted << "samples older than"
                << days << "days";
    return true;
}

qint64 HealthStore::databaseSizeBytes() const
{
    QFileInfo fi(m_dbPath);
    return fi.exists() ? fi.size() : 0;
}

// ─── Helpers ────────────────────────────────────────────────────────────────

bool HealthStore::exec(const char *sql)
{
    if (!m_db) return false;
    char *err = nullptr;
    int rc = sqlite3_exec(m_db, sql, nullptr, nullptr, &err);
    if (rc != SQLITE_OK) {
        qWarning() << "HealthStore: SQL error:" << (err ? err : "unknown") << "in:" << sql;
        sqlite3_free(err);
        return false;
    }
    return true;
}

bool HealthStore::columnExists(const QString &table, const QString &column) const
{
    if (!m_db || table.isEmpty() || column.isEmpty())
        return false;

    sqlite3_stmt *stmt = nullptr;
    const QByteArray sql = QByteArray("PRAGMA table_info(") + table.toUtf8() + ")";
    if (sqlite3_prepare_v2(m_db, sql.constData(), -1, &stmt, nullptr) != SQLITE_OK)
        return false;

    bool found = false;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const QString name = QString::fromUtf8(
            reinterpret_cast<const char *>(sqlite3_column_text(stmt, 1)));
        if (name == column) {
            found = true;
            break;
        }
    }
    sqlite3_finalize(stmt);
    return found;
}
