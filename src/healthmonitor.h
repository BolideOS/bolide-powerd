#ifndef HEALTHMONITOR_H
#define HEALTHMONITOR_H

#include <QObject>
#include <QFileSystemWatcher>
#include <QTimer>
#include <QVector>
#include <QJsonObject>
#include <time.h>
#include "healthstore.h"
#include "sensorcontroller.h"
#include "sensorleasemanager.h"
#include "profilemodel.h"

class QSocketNotifier;

// ─── Health settings (user intent, persisted independently of profiles) ─────

struct HealthMetricConfig {
    bool enabled = false;
    // Minimum acceptable sensor mode — profiles can go higher but not lower
    // when health tracking is enabled for this metric.
    // HR: Low=30min, Medium=5min, High=1min
    SensorMode minimumMode = SensorMode::Low;
    QString samplingMode = QStringLiteral("profile");
    int cadenceSeconds = 0;
};

struct HealthSettings {
    HealthSettings();

    bool enabled = false;                       // master switch
    HealthMetricConfig heartRate;               // background HR monitoring
    HealthMetricConfig steps;                   // cumulative step counter
    HealthMetricConfig hrv;                     // HRV analysis
    HealthMetricConfig spo2;                    // SpO2 periodic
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
    void stop();

    // Settings
    HealthSettings settings() const { return m_settings; }
    bool setSettings(const HealthSettings &settings);

    // Called when active profile changes — recalculate effective sensor config
    void onProfileChanged(const SensorConfig &profileSensorConfig);

    // Workout integration — during workout, health monitor defers to
    // the workout profile's sensor config (higher priority)
    void setWorkoutActive(bool active);
    QJsonObject diagnostics() const;

signals:
    // Emitted when health settings change effective sensor requirements.
    // main.cpp connects this to re-apply sensor config.
    void effectiveSensorConfigChanged(const SensorConfig &effective);

    // Emitted when new health data is available (for UI refresh)
    void healthDataUpdated(const QString &metric);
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

private:
    void loadSettings();
    void applySettings(const HealthSettings &settings);
    QString settingsPath() const;
    void refreshSettingsWatch();
    void reloadSettings();

    void scheduleSampling();
    void scheduleHeartRateSampling();
    void scheduleStepSampling();
    void stopSampling();
    void stopHeartRateSampling();
    void stopStepSampling();

    // Collect sensor readings and buffer them.
    void collectHeartRateSample();
    void collectStepSample();
    void startHeartRateBurst();
    void beginHeartRateAttempt();
    void finishHeartRateAttempt(bool success, const QString &reason);
    void startMinuteHeartRateAlarm();
    void stopMinuteHeartRateAlarm();
    void armMinuteHeartRateAlarm(qint64 deadlineMs);
    void failMinuteHeartRateAlarm(const QString &fault);
    bool acquireMinuteHeartRateWake();
    void releaseMinuteHeartRateWake();
    void onMinuteHeartRateAlarm();
    void onMinuteHeartRateReading(const SensorController::SensorReading &reading);
    void recordHeartRateMiss(const QString &reason);
    bool acceptHeartRateReading(const SensorController::SensorReading &reading);
    bool ensureStepLease();
    void loadStepCounterState();

    void flushBuffer();
    void ensureFlushTimer();

    HealthStore *m_store;
    SensorController *m_sensors;
    SensorLeaseManager *m_sensorLeases;
    QString m_configDir;

    HealthSettings m_settings;
    QFileSystemWatcher m_settingsWatcher;
    QTimer m_settingsReloadTimer;
    QString m_settingsReloadFault;
    SensorConfig m_profileSensorConfig;  // what the profile wants

    // Sampling state
    QTimer *m_sampleTimer;      // fires at the sampling interval
    QTimer *m_stepTimer;        // cumulative step counter check
    QTimer *m_stepWakeTimer;    // read the cumulative counter after a visible wake
    QTimer *m_flushTimer;       // fires to batch-write buffered samples to DB
    QTimer *m_heartRatePollTimer;
    QTimer *m_heartRateRetryTimer;
    QVector<HealthStore::Sample> m_sampleBuffer;

    bool m_screenOn;
    bool m_workoutActive;
    bool m_running;

    // Step tracking
    qint64 m_lastStepCount;
    qint64 m_lastStepTs;
    QString m_lastStepDay;
    QString m_stepSource;
    QString m_stepLeaseId;
    QString m_stepLastFault;
    bool m_stepStateDirty;

    QString m_heartRateLeaseId;
    qint64 m_heartRateAttemptStartedMs;
    QString m_heartRateLastFault;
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
    QSocketNotifier *m_minuteHeartRateNotifier = nullptr;
    qint64 m_nextMinuteHeartRateMs = 0;
    qint64 m_minuteHeartRateDeadlineMs = 0;
    QString m_minuteHeartRateFault;
    QString m_wakeLockDirectory = QStringLiteral("/sys/power");
    bool m_minuteHeartRateWakeHeld = false;

    friend class TestHealthMonitor;
};

#endif // HEALTHMONITOR_H
