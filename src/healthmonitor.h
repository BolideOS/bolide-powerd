#ifndef HEALTHMONITOR_H
#define HEALTHMONITOR_H

#include <QObject>
#include <QFileSystemWatcher>
#include <QTimer>
#include <QVector>
#include <QMap>
#include <QList>
#include <QJsonObject>
#include <time.h>
#include "healthstore.h"
#include "sensorcontroller.h"
#include "sensorleasemanager.h"
#include "profilemodel.h"
#include "activityclassifier.h"

class QSocketNotifier;
class BatteryMonitor;

// ─── Health settings (user intent, persisted independently of profiles) ─────

struct HealthMetricConfig {
    bool enabled = false;
    // Minimum acceptable sensor mode — profiles can go higher but not lower
    // when health tracking is enabled for this metric.
    // HR: Low=30min, Medium=5min, High=1min
    SensorMode minimumMode = SensorMode::Low;
    QString samplingMode = QStringLiteral("profile");
    int cadenceSeconds = 0;
    // Worn/charging gate: skip this metric's periodic burst while the watch
    // is on the charger (the cheapest "not worn" proxy we have). Default
    // false preserves existing behaviour exactly.
    bool skipWhenCharging = false;
};

struct HealthActivityConfig {
    bool enabled = true;
    bool diagnostics = false;
    int accelerometerIntervalMs = 40;
    int burstDurationMs = 10000;
    int activeHeartRateCadenceSeconds = 60;
    int recheckSeconds = 600;
    double activeDeviationMg = 150.0;
    double quietDeviationMg = 60.0;
    double activeRatio = 0.25;
    double quietRatio = 0.75;
    int minimumActiveStreak = 4;
    int activeStepsPerMinute = 60;
    int activeMinutesRequired = 8;
    int fallbackWindowSteps = 900;
    int fallbackConsecutiveWindowSteps = 600;
    int freshStepEvidenceSeconds = 90;
    int probeMinimumSteps = 150;
    int renewalStepsPerMinute = 40;
    int renewalWindowMinutes = 3;
    int renewalMinutesRequired = 2;
    int lowStepsPerMinute = 20;
    int lowBinsToExit = 3;
    int activeHoldSeconds = 300;
    int cooldownSeconds = 300;
    int maxProbesPerHour = 4;
    int lowBatteryPercent = 20;
    // Sleep-movement logging: a short accelerometer burst piggybacked on the
    // already-held periodic HR wake, reduced on-device to a movement count —
    // never raw samples to disk. Default true per the explicit feature ask;
    // disable to recover the handful of seconds of extra wake time per tick.
    bool sleepMovementEnabled = true;
    int movementBurstDurationMs = 3000;
};

struct HealthSettings {
    HealthSettings();

    bool enabled = false;                       // master switch
    HealthMetricConfig heartRate;               // background HR monitoring
    HealthMetricConfig steps;                   // cumulative step counter
    HealthMetricConfig hrv;                     // HRV analysis
    HealthMetricConfig spo2;                    // SpO2 periodic
    HealthActivityConfig activity;
    int retentionDays = 30;                     // how long to keep data

    QJsonObject toJson() const;
    static HealthSettings fromJson(const QJsonObject &obj);
    static bool parseJson(const QByteArray &json, HealthSettings &settings,
                          QString &fault);
    bool usesMinuteHeartRateBurst() const;

    // Given a profile's SensorConfig, return the effective config with
    // health minimums enforced. Does NOT modify the profile — returns a copy.
    SensorConfig effectiveSensorConfig(const SensorConfig &profileConfig,
                                       bool workoutActive = false) const;
};
Q_DECLARE_METATYPE(HealthSettings)

// ─── HealthMonitor — burst sampling engine ─────────────────────────────────

class HealthMonitor : public QObject
{
    Q_OBJECT

public:
    explicit HealthMonitor(HealthStore *store, SensorController *sensors,
                           const QString &configDir, QObject *parent = nullptr);
    explicit HealthMonitor(HealthStore *store, SensorController *sensors,
                           SensorLeaseManager *sensorLeases,
                           const QString &configDir, QObject *parent = nullptr);
    ~HealthMonitor() override;
    void start();

    // Flushed: everything is in SQLite. Journaled: SQLite failed but the
    // pending data was saved to the config-dir journal and is replayed at the
    // next start(). Failed: nothing durable could be written; data is still
    // held in memory only and the caller must report the failure.
    enum class StopResult { Flushed, Journaled, Failed };
    StopResult stop();

    // Settings
    // The persisted, user-edited settings. The active profile's policy is
    // layered on top without ever being written back to disk.
    HealthSettings settings() const { return m_userSettings; }
    // Saved settings with the active profile's policy applied.
    HealthSettings effectiveSettings() const { return m_settings; }
    bool setSettings(const HealthSettings &settings);
    // Set while the saved settings could not be read.
    QString settingsReloadFault() const { return m_settingsReloadFault; }

    // The active profile may switch background heart-rate or step logging off.
    // This is applied over the saved settings and never persisted.
    void setProfilePolicy(bool heartRateAllowed, bool stepsAllowed);
    bool profileAllowsHeartRate() const { return m_profileHeartRateAllowed; }
    bool profileAllowsSteps() const { return m_profileStepsAllowed; }

    // Called when active profile changes — recalculate effective sensor config
    void onProfileChanged(const SensorConfig &profileSensorConfig);

    // Workout integration — during workout, health monitor defers to
    // the workout profile's sensor config (higher priority)
    void setWorkoutActive(bool active);
    void setBatteryState(int level, bool charging);
    void setBatteryMonitor(BatteryMonitor *batteryMonitor);
    QJsonObject diagnostics() const;

signals:
    // Emitted when health settings change effective sensor requirements.
    // main.cpp connects this to re-apply sensor config.
    void effectiveSensorConfigChanged(const SensorConfig &effective);

    // Emitted when new health data is available (for UI refresh)
    void healthDataUpdated(const QString &metric);
    // Samples reached the store.
    void samplesStored();
    void settingsChanged(const HealthSettings &settings);

public slots:
    // Called when display state changes (from MCE signal)
    void onDisplayStateChanged(const QString &state);

private slots:
    void onSampleTimer();
    void onStepTimer();
    void onFlushTimer();
    void onHeartRatePoll();
    void onHeartRateRetry();
    void onActivityBurstTimeout();
    void onMovementBurstTimeout();
    void onActivityLeaseExpired(
        const QString &leaseId, const QString &sensorName);
    void onStepCountReadingAvailable(
        const SensorController::SensorReading &reading);
    void onAccelerometerReadingAvailable(
        const SensorController::SensorReading &reading);

private:
    void loadSettings();
    void applySettings(const HealthSettings &userSettings);
    HealthSettings withProfilePolicy(const HealthSettings &settings) const;
    void configureActivityClassifier();
    QString settingsPath() const;
    void refreshSettingsWatch();
    void reloadSettings();

    void scheduleSampling();
    void scheduleHeartRateSampling();
    void scheduleStepSampling();
    bool stepRecoveryCoalescedWithHeartRate() const;
    bool adaptiveHealthEnabled() const;
    bool isFastHeartRatePending() const;
    bool stillHeartRateBackoffApplies(bool stepsRead) const;
    bool offWristHeartRateBackoffApplies(bool stepsRead) const;
    int currentHeartRateCadenceMs() const;
    int currentHeartRateAttemptMs() const;
    void recordActivitySteps(qint64 nowMs, qint64 delta);
    bool continueAdaptiveActivity(qint64 nowMs);
    bool stepActivityIsStrong(qint64 nowMs, int *activeBins = nullptr,
                              int *totalSteps = nullptr) const;
    bool stepActivityRenewable(qint64 nowMs, int *renewalBins = nullptr) const;
    bool stepActivityEvidenceFresh(qint64 nowMs) const;
    bool stepActivityNeedsProbe(qint64 nowMs) const;
    bool activityProbeAllowed(qint64 nowMs) const;
    bool startActivityBurst();
    void finishActivityBurst(const QString &fault = QString());
    void stopActivityBurst();
    bool startMovementBurst();
    void finishMovementBurst(const QString &fault = QString());
    void stopMovementBurst();
    void recordMovementSample(
        const ActivityClassifier::Result &result, const QString &fault);
    // Consumption telemetry: a single cheap sample at each existing wake —
    // charge_counter delta, wake source, and whether HR/movement ran — never
    // a reason for a new wakeup by itself.
    void recordConsumptionSample(const QString &wakeSource);
    void useAdaptiveHeartRate(bool active, const QString &reason);
    void stopSampling();
    void stopHeartRateSampling();
    void stopStepSampling();

    // Collect sensor readings and buffer them.
    void collectHeartRateSample();
    void collectStepSample();
    void acceptStepReading(
        const SensorController::SensorReading &reading,
        bool commitImmediately);
    void startHeartRateBurst();
    void beginHeartRateAttempt();
    void finishHeartRateAttempt(bool success, const QString &reason);
    void startTenMinuteHeartRateAlarm();
    void startMinuteHeartRateAlarm();
    void startHeartRateAlarm(int intervalMs, bool periodicBurst);
    void stopMinuteHeartRateAlarm();
    void armMinuteHeartRateAlarm(qint64 deadlineMs);
    void failMinuteHeartRateAlarm(const QString &fault);
    bool acquireHeartRateWake();
    void releaseHeartRateWake();
    void onMinuteHeartRateAlarm();
    void processMinuteHeartRateAlarm();
    void onMinuteHeartRateReading(const SensorController::SensorReading &reading);
    void recordHeartRateMiss(const QString &reason);
    bool acceptHeartRateReading(const SensorController::SensorReading &reading);
    bool ensureStepLease();
    void loadStepCounterState();

    bool flushBuffer();
    void flushIfDue();
    bool reserveSampleSlots(int count);
    QString newJournalPath() const;
    bool resolvePendingJournals();
    bool writePendingJournal();
    void ensureFlushTimer();

    HealthStore *m_store;
    SensorController *m_sensors;
    SensorLeaseManager *m_sensorLeases;
    BatteryMonitor *m_batteryMonitor;
    QString m_configDir;

    HealthSettings m_settings;      // effective: saved settings + profile policy
    HealthSettings m_userSettings;  // as saved by the user
    bool m_profileHeartRateAllowed = true;
    bool m_profileStepsAllowed = true;
    QFileSystemWatcher m_settingsWatcher;
    QTimer m_settingsReloadTimer;
    QString m_settingsReloadFault;
    SensorConfig m_profileSensorConfig;  // what the profile wants

    // Sampling state
    QTimer *m_sampleTimer;      // fires at the sampling interval
    QTimer *m_stepTimer;        // cumulative step counter check
    QTimer *m_stepWakeTimer;    // read the cumulative counter after a visible wake
    QTimer *m_flushTimer;       // coarse backstop; does not wake from suspend
    QTimer *m_heartRatePollTimer;
    QTimer *m_heartRateRetryTimer;
    QTimer *m_activityBurstTimer;
    QVector<HealthStore::Sample> m_sampleBuffer;
    QString m_persistenceFault;
    int m_flushFailureCount = 0;
    qint64 m_lastSuccessfulFlushMs = 0;
    qint64 m_rejectedSampleCount = 0;
    bool m_journalBlocked = false;

    bool m_screenOn;
    bool m_workoutActive;
    bool m_running;

    // Step tracking
    qint64 m_lastStepCount;
    qint64 m_lastHardwareStepCount;
    qint64 m_lastStepTs;
    QString m_lastStepDay;
    QString m_stepSource;
    QString m_stepLeaseId;
    QString m_stepLastFault;
    QString m_stepBootId;
    QString m_currentStepBootId;
    bool m_stepStateDirty;
    qint64 m_lastStepRecoveryMs;

    QString m_activityLeaseId;
    bool m_activityBurstActive;
    // Sleep-movement burst: independent of the adaptive-activity engine
    // above, piggybacked on the periodic HR wake only.
    QString m_movementLeaseId;
    bool m_movementBurstActive = false;
    ActivityClassifier m_movementClassifier;
    QTimer *m_movementBurstTimer = nullptr;
    qint64 m_movementBurstStartedMs = 0;
    int m_movementBurstCount = 0;
    QString m_movementFault;
    // Consumption telemetry: charge_counter deltas sampled only at existing
    // wakes, never a new one.
    qint64 m_lastConsumptionChargeCounterUah = -1;
    qint64 m_wakeCount = 0;
    // Why the latest HR wake did/didn't attempt a reading, persisted into the
    // consumption sample so still/off-wrist backoff skips (which otherwise
    // leave no row in health.db) are diagnosable after the fact.
    QString m_lastHeartRateWakeOutcome;
    bool m_adaptiveHeartRateActive;
    bool m_pendingAdaptiveActivation;
    qint64 m_nextActivityCheckMs;
    QString m_activityFault;
    ActivityClassifier m_activityClassifier;
    ActivityClassifier::Result m_lastActivityResult;
    qint64 m_activityBurstStartedMs;
    qint64 m_activityWakeMsTotal;
    int m_activityBurstCount;
    int m_lastActivityBurstDurationMs;
    int m_adaptiveHrBurstCount;
    qint64 m_adaptiveHrWakeStartedMs;
    qint64 m_adaptiveHrWakeMsTotal;
    QMap<qint64, int> m_activityStepBins;
    qint64 m_lastActivityStepEvidenceMs;
    // Still back-off: boot-time of the last successful HR burst, the outcome
    // of the latest burst, and steps counted since that success.
    qint64 m_lastHeartRateSuccessBootMs;
    bool m_lastHeartRateBurstSucceeded;
    qint64 m_stepsSinceHeartRateSuccess;
    int m_stillHeartRateSkipCount;
    // Off-wrist back-off: consecutive confirmed no-contact bursts, when the
    // latest one ended, and steps counted since then.
    int m_consecutiveNoContactMisses;
    qint64 m_lastNoContactBootMs;
    qint64 m_stepsSinceNoContactMiss;
    int m_offWristHeartRateSkipCount;
    qint64 m_lastEvaluatedStepBinMs;
    int m_lowActivityBins;
    qint64 m_adaptiveActiveUntilMs;
    qint64 m_adaptiveCooldownUntilMs;
    QList<qint64> m_activityProbeTimesMs;
    int m_batteryLevel;
    bool m_charging;

    QString m_heartRateLeaseId;
    qint64 m_heartRateAttemptStartedMs;
    QString m_heartRateLastFault;
    SensorController::SensorReading m_heartRateLastAttemptReading;
    int m_heartRateAttempt;
    bool m_heartRateBurstActive;
    qint64 m_lastHeartRateSourceTs;
    quint64 m_lastHeartRateBackendGeneration;
    quint64 m_lastHeartRateSessionMarker;
    quint64 m_lastHeartRateSequence;
    int m_lastHeartRateQuality;
    int m_heartRateMissCount;
    int m_heartRateDuplicateCount;

    clockid_t m_minuteHeartRateClock = CLOCK_BOOTTIME_ALARM;
    int m_minuteHeartRateFd = -1;
    int m_minuteHeartRateEpollFd = -1;
    bool m_heartRateWakeDeliveryGuarded = false;
    QSocketNotifier *m_minuteHeartRateNotifier = nullptr;
    qint64 m_nextMinuteHeartRateMs = 0;
    qint64 m_minuteHeartRateDeadlineMs = 0;
    QString m_minuteHeartRateFault;
    QString m_wakeLockDirectory = QStringLiteral("/sys/power");
    bool m_minuteHeartRateWakeHeld = false;
    int m_healthWakeIntervalMs = 0;
    // True while m_healthWakeIntervalMs reflects the periodic (ten-minute
    // class) HR wake cadence rather than the adaptive minute-burst mode.
    // Tracked explicitly so the cadence itself can be reconfigured without
    // losing the mode distinction that several call sites rely on.
    bool m_periodicBurstMode = false;
    qint64 m_lastHeartRateWakeOverdueMs = 0;

    friend class TestHealthMonitor;
    friend class TestWorkoutController;
};

#endif // HEALTHMONITOR_H
