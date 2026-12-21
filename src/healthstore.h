#ifndef HEALTHSTORE_H
#define HEALTHSTORE_H

#include <QObject>
#include <QString>
#include <QVector>
#include <QDateTime>
#include <QJsonArray>
#include <QJsonObject>
#include <sqlite3.h>

class HealthStore : public QObject
{
    Q_OBJECT

public:
    explicit HealthStore(const QString &dbPath, QObject *parent = nullptr);
    ~HealthStore();

    bool open();
    void close();
    bool isOpen() const { return m_db != nullptr; }

    // ─── Write (called by HealthMonitor during batch flush) ─────────────

    struct Sample {
        qint64  ts;         // unix epoch ms
        QString metric;     // "hr", "workout_steps", "gps", "barometer", ...
        double  value;
        int     quality = 0; // 0=good, 1=motion artifact, 2=weak signal
        QString source;
        qint64  sourceTs = 0;
        QJsonObject metadata;
        QString workoutSessionId;
    };

    bool writeSamples(const QVector<Sample> &samples);

    struct StepCounterState {
        bool valid = false;
        QString source;
        qint64 counter = 0;
        qint64 hardwareCounter = -1;
        QString bootId;
        qint64 sourceTs = 0;
        QString localDay;
        qint64 updatedAt = 0;
    };

    StepCounterState stepCounterState(const QString &source) const;
    bool setStepCounterState(const StepCounterState &state);
    bool writeSamplesAndStepState(const QVector<Sample> &samples,
                                  const StepCounterState &state);

    // Applies a pending-journal replay exactly once: samples, optional step
    // state and the receipt commit in one transaction. AlreadyApplied means
    // the receipt exists, so the caller may delete the journal.
    enum class ReplayResult { Failed, Applied, AlreadyApplied };
    ReplayResult replayJournal(const QString &journalId,
                               const QVector<Sample> &samples,
                               const StepCounterState *state);

    // ─── Read (called by D-Bus for UI) ──────────────────────────────────

    // Returns JSON array of {ts, value, quality} for a metric in time range
    QJsonArray querySamples(const QString &metric, qint64 fromTs, qint64 toTs,
                            int maxResults = 1000) const;

    // Returns latest N samples for a metric
    QJsonArray queryLatest(const QString &metric, int count = 1) const;

    // Returns aggregated stats: {min, max, avg, count} per time bucket
    QJsonArray queryAggregated(const QString &metric, qint64 fromTs, qint64 toTs,
                               int bucketMinutes = 60) const;
    QJsonObject dailyHealthSummary(
        qint64 fromTs, qint64 toTs, qint64 generatedAtMs) const;

    // ─── Sessions ───────────────────────────────────────────────────────

    qint64 startSession(const QString &type);
    bool endSession(qint64 sessionId, const QJsonObject &metadata = QJsonObject());
    QJsonArray querySessions(const QString &type, qint64 fromTs, qint64 toTs) const;
    bool saveWorkoutState(const QJsonObject &state);
    QJsonObject latestUnfinishedWorkoutState() const;
    QJsonArray recentWorkouts(int limit = 10) const;
    static constexpr int MAX_WORKOUT_READ_RESULTS = 1000;
    static constexpr int MAX_WORKOUT_SAMPLE_PAGE_RESULTS = 500;
    QJsonObject workoutDetails(
        const QString &sessionId,
        int maxResults = MAX_WORKOUT_READ_RESULTS) const;
    QJsonArray queryWorkoutSamples(const QString &sessionId,
                                   const QString &metric,
                                   int maxResults = 120) const;
    QJsonObject importWorkoutEnvelope(const QString &payloadJson);
    QJsonObject workoutSamplesPage(
        const QString &sessionId, int offset, int limit) const;
    QJsonObject importLegacyHealthBatch(const QString &payloadJson);
    QJsonObject importedHealthRecord(
        const QString &destinationId) const;
    QJsonObject importedHealthRecords(
        const QString &kind, int offset, int limit) const;

    // ─── Sync watermarks (for incremental phone sync) ────────────────────

    qint64 syncWatermark(const QString &category) const;
    bool setSyncWatermark(const QString &category, qint64 ackedTs);

    // ─── Maintenance ────────────────────────────────────────────────────

    bool pruneOlderThan(int days);
    qint64 databaseSizeBytes() const;

private:
    bool createTables();
    bool columnExists(const QString &table, const QString &column) const;
    bool writeSamplesInternal(const QVector<Sample> &samples,
                              const StepCounterState *state,
                              const QString *receiptId = nullptr);
    bool replayReceiptExists(const QString &journalId, bool *failed) const;
    bool exec(const char *sql);
    QJsonObject locallyEstimatedSleepSession(qint64 generatedAtMs) const;
    QJsonObject importWorkoutEnvelopeInternal(
        const QString &payloadJson, bool allowOversize,
        bool manageTransaction = true);
    QJsonObject importWorkoutV2Envelope(
        const QJsonObject &envelope, const QString &payloadJson);
    QString m_dbPath;
    sqlite3 *m_db;
    friend class TestDBusInterface;
};

#endif // HEALTHSTORE_H
