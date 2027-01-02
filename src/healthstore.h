#ifndef HEALTHSTORE_H
#define HEALTHSTORE_H

#include <QObject>
#include <QString>
#include <QVector>
#include <QDateTime>
#include <QJsonArray>
#include <QJsonObject>
#include <sqlite3.h>
#include <functional>
#include <limits>

class HealthStore : public QObject
{
    Q_OBJECT

public:
    explicit HealthStore(const QString &dbPath, QObject *parent = nullptr);
    ~HealthStore();

    // How long samples are kept, to be set before open().
    void setRetentionDays(int days) { m_retentionDays = days; }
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

    // The same steps the watch shows, for every local calendar day from the
    // one that contains fromTs to today: [{date, steps}]. Starts with the first
    // whole day that has step data; after it a day without any is 0.
    QJsonArray dailySteps(qint64 fromTs) const;

    // Heart rate in the order it was measured, one sample per timestamp.
    QVector<Sample> heartRatePage(qint64 fromTs, qint64 toTs,
                                  int limit) const;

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
    // Finished workouts by the time they were stored and then by id, from
    // fromMs to toMs. Of those stored at fromMs only the ones past afterId.
    // Ends when the visitor returns false.
    struct StoredWorkout {
        qint64 storedMs = 0;
        QString id;
        QJsonObject state;
    };
    void visitStoredWorkouts(
        qint64 fromMs, const QString &afterId, qint64 toMs,
        const std::function<bool(const StoredWorkout &)> &visitor) const;
    static constexpr int MAX_WORKOUT_READ_RESULTS = 1000;
    static constexpr int MAX_WORKOUT_SAMPLE_PAGE_RESULTS = 500;
    QJsonObject workoutDetails(
        const QString &sessionId,
        int maxResults = MAX_WORKOUT_READ_RESULTS) const;
    QJsonArray queryWorkoutSamples(const QString &sessionId,
                                   const QString &metric,
                                   int maxResults = 120) const;
    // A few kilobytes of figures and short series for one workout.
    QJsonObject workoutSummary(const QString &sessionId) const;
    // The same from any thread, over a read-only connection of its own.
    static QJsonObject readWorkoutSummary(const QString &dbPath,
                                          const QString &sessionId);
    QString databasePath() const { return m_dbPath; }
    QJsonObject importWorkoutEnvelope(const QString &payloadJson);
    QJsonObject workoutSamplesPage(
        const QString &sessionId, int offset, int limit) const;
    QJsonObject importLegacyHealthBatch(const QString &payloadJson);
    QJsonObject importedHealthRecord(
        const QString &destinationId) const;
    QJsonObject importedHealthRecords(
        const QString &kind, int offset, int limit) const;

    // ─── Sync watermarks (MCU history import) ────────────────────────────

    qint64 syncWatermark(const QString &category) const;
    bool setSyncWatermark(const QString &category, qint64 ackedTs);

    // ─── What the phone may not have yet ─────────────────────────────────

    // Everything of a category ("hr", "steps" or "workout_sessions") from
    // fromMs on; of the workouts stored at fromMs only those after afterId.
    // Each write notes its oldest row in the same transaction. Those notes are
    // kept apart until the next unsent(), so that a write in the middle of a
    // sync neither gets lost nor undoes what the phone has acknowledged.
    static constexpr qint64 kAllSent = std::numeric_limits<qint64>::max();
    struct Unsent {
        qint64 fromMs = kAllSent;
        QString afterId;
    };
    // False when the database cannot be used.
    bool unsent(const QString &category, Unsent &unsent);
    bool noteUnsent(const QString &category, qint64 fromMs);
    // The phone has everything that unsent() gave before this.
    bool settleUnsent(const QString &category, const Unsent &next);
    // In another time zone than before the days have other totals: all of them
    // are unsent again.
    bool noteStepsZone(const QString &zone);

    // ─── MCU history ─────────────────────────────────────────────────────

    // Applies one successful pull of the sensor-hub MCU history (kind "act",
    // "hr" or "sleep") for [fromMs, toMs) in one transaction. The samples
    // (source "mcu_hist") replace what an earlier pull imported for the range.
    // An "act" pull also relabels the steps rows other sources wrote for the
    // same range ("steps_superseded") and the BAND windows it fully covers
    // ("steps_gap_resolved"), so the daily total counts each step once. An
    // empty pull changes nothing: it cannot tell silence from a lost history.
    // A "sleep" pull also updates the nights the minutes belong to.
    struct McuRangeResult {
        bool ok = false;
        int inserted = 0;
        int superseded = 0;
        int gapsResolved = 0;
    };
    McuRangeResult importMcuRange(const QString &kind, qint64 fromMs,
                                  qint64 toMs, const QVector<Sample> &samples);

    // ─── Maintenance ────────────────────────────────────────────────────

    // Whole local days, so the oldest one that is left stays complete.
    bool pruneOlderThan(int days);
    qint64 databaseSizeBytes() const;

private:
    bool createTables();
    bool takeOver();
    bool noteFirstStep();
    bool noteUnsentSamples(const QVector<Sample> &samples);
    bool runUpdate(const char *sql,
                   const std::function<void(sqlite3_stmt *)> &bind);
    bool columnExists(const QString &table, const QString &column) const;
    bool writeSamplesInternal(const QVector<Sample> &samples,
                              const StepCounterState *state,
                              const QString *receiptId = nullptr);
    bool replayReceiptExists(const QString &journalId, bool *failed) const;
    bool insertSampleRows(const QVector<Sample> &samples);
    // Turns the sensor hub's minutes of sleep into one "sleep_session" record
    // per night, from the day of the oldest changed minute on (0: all). A
    // night that goes on replaces what was stored of it.
    bool storeSleepNights(qint64 changedMs);
    bool storeFirstSleepNights();
    bool exec(const char *sql);
    QJsonObject locallyEstimatedSleepSession(qint64 generatedAtMs) const;
    QJsonObject importWorkoutEnvelopeInternal(
        const QString &payloadJson, bool allowOversize,
        bool manageTransaction = true);
    QJsonObject importWorkoutV2Envelope(
        const QJsonObject &envelope, const QString &payloadJson);
    QString m_dbPath;
    int m_retentionDays = 30;
    sqlite3 *m_db;
    friend class TestDBusInterface;
};

#endif // HEALTHSTORE_H
