#ifndef WORKOUTCONTROLLER_H
#define WORKOUTCONTROLLER_H

#include <QObject>
#include <QJsonArray>
#include <QJsonObject>
#include <QMap>
#include <QSet>
#include <QTimer>
#include <QVector>

#include "healthstore.h"
#include "profilemodel.h"
#include "sensorcontroller.h"
#include "workouttrack.h"

class HealthMonitor;
class ProfileManager;
class SensorLeaseManager;
class SubsystemController;

class WorkoutController : public QObject
{
    Q_OBJECT

public:
    struct SamplingPolicy {
        bool heartRateRequired = true;
        bool gpsRequired = false;
        bool barometerRequired = false;
        int stepIntervalMs = 5000;
        int heartRateMovingMs = 1000;
        int heartRateStationaryMs = 1000;
        int gpsMovingMs = 15000;
        int gpsStationaryMs = 60000;
        int barometerMs = 600000;
        int leaseTtlMs = 60000;

        QJsonObject toJson() const;
    };

    WorkoutController(ProfileManager *profiles,
                      SubsystemController *subsystems,
                      SensorController *sensors,
                      SensorLeaseManager *leases,
                      HealthMonitor *health,
                      HealthStore *store,
                      QObject *parent = nullptr);
    ~WorkoutController() override;

    bool startWorkout(const QString &workoutType);
    bool pauseWorkout();
    bool resumeWorkout();
    bool stopWorkout();
    // Reports a workout cut short by a restart as "resuming" until recover()
    // runs, which has to wait for the sensors.
    void expectRecovery();
    bool recover(qint64 nowMs = 0);
    void setWakeLockDirectory(const QString &directory)
    {
        m_wakeLockDirectory = directory;
    }

    enum class HeartRateUse { None, Paused, Running };
    // Whether the workout records heart rate all the time, as a chest strap
    // does. Changes with workoutStateChanged.
    HeartRateUse continuousHeartRate() const;
    // A reading of the chest strap. It counts instead of the watch's own
    // sensor until none has come for a while.
    void addStrapHeartRate(int bpm, qint64 timestampMs);

    bool active() const { return m_active; }
    bool paused() const { return m_paused; }
    QString stateJson(bool withLists = true) const;
    QJsonObject state() const;
    // The power profiles worth offering for a workout, best known first, with
    // the sensors each one runs: {id, name, description, heart_rate_ms, gps_ms}.
    QJsonArray profileChoices() const;

signals:
    void starting();
    void workoutStateChanged(const QString &stateJson);
    void workoutActiveChanged(bool active, const QString &workoutType);

private slots:
    void onHeartbeat();
    void onPauseGraceElapsed();
    void onLeaseExpired(const QString &leaseId, const QString &sensorName);
    void onStartVerificationTick();
    void onRequirementsApplied(const QString &owner);
    void onSubsystemTransitionFailed(const QString &subsystem,
                                     const QString &reason);
    void onLeaseStateChanged();
    void onBackendChanged(const QString &backendName);

private:
    enum class StartPhase {
        Idle,
        ProfileRequirementsPending,
        LeaseVerificationPending
    };

    struct SourceCursor {
        bool accepted = false;
        bool restored = false;
        quint64 backendGeneration = 0;
        quint64 sessionMarker = 0;
        quint64 sequence = 0;
        qint64 sourceTimestampMs = 0;
    };

    QString profileForWorkout(const QString &workoutType) const;
    SamplingPolicy samplingPolicy(
        const QString &workoutType, const PowerProfile &profile) const;
    SensorConfig pausedSensorConfig() const;

    bool beginProfileTransaction(
        const PowerProfile &profile, const QString &reason);
    bool commitProfileTransaction();
    bool advanceStartTransition();
    bool requiredLeasesVerified() const;
    QSet<QString> requiredStartSensors() const;
    bool completeVerifiedStart();
    void failStartVerification(const QString &reason);
    QString startPhaseName() const;
    bool stopOverdue() const;
    QJsonObject unfinishedState() const;
    bool restoreProfileTransaction(bool force = false);
    bool acquireActiveLeases();
    bool acquireLease(const QString &sensorName, int intervalMs,
                      bool required);
    bool releaseHighPowerLeases();
    bool releaseAllLeases();
    void applySensorConfig(const SensorConfig &config, bool workoutActive);
    bool renewAndAdjustLeases();
    void updateMotionState(bool moving, qint64 nowMs);

    void collectMetrics(qint64 nowMs);
    void collectStepMetric(const SensorController::SensorReading &reading,
                           qint64 nowMs);
    void collectHeartRateMetric(
        const SensorController::SensorReading &reading, qint64 nowMs);
    void addToHeartRateStats(double bpm, qint64 timestampMs);
    HealthStore::Sample recordHeartRate(
        double bpm, qint64 timestampMs, const QString &source);
    bool strapInUse(qint64 nowMs) const;
    void collectGpsMetric(
        const SensorController::SensorReading &reading, qint64 nowMs);
    void collectBarometerMetric(
        const SensorController::SensorReading &reading, qint64 nowMs);
    bool acceptFreshReading(
        const QString &sensorName,
        const SensorController::SensorReading &reading,
        SourceCursor *cursor);
    void addToMetric(const QString &name, double amount);
    void appendSample(const HealthStore::Sample &sample);
    bool flushSamples();

    bool persistState();
    bool persistTransition(const QString &status, bool active, bool paused);
    void recordFault(const QString &component, const QString &reason);
    bool rollbackStart(const QString &reason);
    bool retryStopTransition();
    bool finalizeStopped(const QString &status, const QString &reason);
    bool finalizeStale(const QJsonObject &state, qint64 nowMs);
    bool restoreRecoveryState(const QJsonObject &state, qint64 nowMs);

    qint64 elapsedMs(qint64 nowMs) const;
    QJsonObject stateForClient(bool withLists = true) const;
    QJsonArray heartRateHistory() const;
    QJsonArray stepHistory() const;
    QJsonArray gpsHistory() const;
    QJsonArray barometerHistory() const;
    QJsonArray recentWorkouts() const;
    QJsonObject appliedState() const;
    void publishState(bool force);
    void syncWakeLock();
    void releaseWakeLock();

    QString m_wakeLockDirectory;
    bool m_wakeLockHeld = false;

    QString m_sessionId;
    QString m_workoutType;
    QString m_profileId;
    QString m_previousProfileId;
    bool m_active;
    bool m_paused;
    bool m_recoveryPending = false;
    StartPhase m_startPhase;
    bool m_profileRequirementsVerified;
    bool m_completingResume;
    qint64 m_startTimestampMs;
    qint64 m_pauseTimestampMs;
    qint64 m_elapsedBeforeResumeMs;
    qint64 m_resumeTimestampMs;
    qint64 m_lastHeartbeatMs;
    qint64 m_lastPersistedMs;
    qint64 m_lastPublishedMs;
    qint64 m_lastMovementMs;
    qint64 m_lastStepCounter;
    qint64 m_lastStepSourceTs;
    qint64 m_lastStepSequence;
    quint64 m_lastHeartRateBackendGeneration;
    quint64 m_lastHeartRateSessionMarker;
    quint64 m_lastHeartRateSequence;
    qint64 m_lastHeartRateMs;
    qint64 m_lastStrapHeartRateMs = 0;
    WorkoutTrack m_track;
    SourceCursor m_gpsCursor;
    SourceCursor m_barometerCursor;
    bool m_gpsVerified;
    bool m_barometerVerified;
    QString m_gpsSource;
    QString m_barometerSource;
    bool m_moving;
    int m_pauseGraceMs;
    qint64 m_recoveryMaxAgeMs;

    ProfileManager *m_profiles;
    SubsystemController *m_subsystems;
    SensorController *m_sensors;
    SensorLeaseManager *m_leases;
    HealthMonitor *m_health;
    HealthStore *m_store;

    SamplingPolicy m_policy;
    QMap<QString, QString> m_leaseIds;
    QJsonObject m_faults;
    QJsonObject m_metrics;
    QJsonObject m_state;
    QVector<HealthStore::Sample> m_pendingSamples;
    QTimer m_heartbeatTimer;
    QTimer m_pauseGraceTimer;
    QTimer m_startVerificationTimer;
    qint64 m_startVerificationDeadlineMs;
    qint64 m_lastStartLeaseRenewalMs;
    bool m_advancingStart;
    int m_startVerificationTimeoutMs;

    static const QString kWorkoutCaller;
    static constexpr int HEARTBEAT_INTERVAL_MS = 5000;
    static constexpr int PERSIST_INTERVAL_MS = 30000;
    static constexpr int PUBLISH_INTERVAL_MS = 5000;
    static constexpr int DEFAULT_PAUSE_GRACE_MS = 10000;
    static constexpr int START_VERIFICATION_POLL_MS = 250;
    static constexpr int DEFAULT_START_VERIFICATION_TIMEOUT_MS =
        150000;
    static constexpr int MAX_PENDING_SAMPLES = 2048;
    static constexpr qint64 DEFAULT_RECOVERY_MAX_AGE_MS =
        30 * 60 * 1000;
    // Outlives a few missed heartbeats, but not a dead daemon.
    static constexpr int WAKE_LOCK_TIMEOUT_MS = 30000;
    static constexpr int STOP_LIMIT_MS = 60000;

    friend class TestWorkoutController;
};

#endif // WORKOUTCONTROLLER_H
