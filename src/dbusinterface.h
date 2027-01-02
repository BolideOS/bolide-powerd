#ifndef DBUSINTERFACE_H
#define DBUSINTERFACE_H

#include <QObject>
#include <QString>
#include <QMap>
#include <QVector>
#include <QDBusAbstractAdaptor>
#include <QDBusConnection>
#include <QDBusMessage>

#include <functional>
#include "profilemanager.h"
#include "batterymonitor.h"
#include "healthmonitor.h"
#include "healthstore.h"
#include "sensorleasemanager.h"
#include "common.h"

class SubsystemController;
class AudioLeaseManager;
class WakeLeaseManager;
class WorkoutController;
class UserLifecycleController;
class DisplayController;
class SystemController;
class RadioSyncScheduler;
class BandController;
class ButtonActions;
class HeartRateStrap;
class McuHistorySync;
class PhoneHealth;
class PhoneSync;

class DBusInterface : public QDBusAbstractAdaptor
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", POWERD_INTERFACE)

public:
    explicit DBusInterface(ProfileManager *pm, BatteryMonitor *bm,
                           HealthMonitor *hm = nullptr, HealthStore *hs = nullptr,
                           SensorLeaseManager *sensorLeases = nullptr,
                           SubsystemController *subsystems = nullptr,
                           WorkoutController *workout = nullptr,
                           UserLifecycleController *lifecycle = nullptr,
                           DisplayController *display = nullptr,
                           SystemController *system = nullptr,
                           AudioLeaseManager *audioLeases = nullptr,
                           WakeLeaseManager *wakeLeases = nullptr,
                           RadioSyncScheduler *radioSync = nullptr,
                           RadioSyncScheduler *radioOffSchedule = nullptr,
                           BandController *band = nullptr);

    // Lets a health summary request start a rate-limited pull of the MCU
    // history, and relays its imports as HealthDataUpdated.
    void setMcuHistorySync(McuHistorySync *sync);
    void setHeartRateStrap(HeartRateStrap *strap);
    void setButtonActions(ButtonActions *buttons);
    // Which callers may pair a phone, and which is the sync service itself.
    using CallerCheck = std::function<bool(const QString &caller)>;
    void setPhoneSync(PhoneSync *sync, PhoneHealth *health,
                      CallerCheck isUser, CallerCheck isSyncService);

public Q_SLOTS:
    // Profile management
    QString GetProfiles();
    QString GetActiveProfile();
    bool SetActiveProfile(const QString &id);
    QString GetProfile(const QString &id);
    bool UpdateProfile(const QString &profileJson);
    QString AddProfile(const QString &profileJson);
    bool DeleteProfile(const QString &id);

    // Workout
    bool StartWorkout(const QString &workoutType);
    bool PauseWorkout();
    bool ResumeWorkout();
    bool StopWorkout();
    QString GetWorkoutState();
    QString GetWorkoutLiveState();
    QString GetRecentWorkouts(int limit);
    QString GetWorkout(const QString &sessionId);
    QString GetWorkoutSummary(const QString &sessionId);
    QString GetWorkoutSamples(
        const QString &sessionId, int offset, int limit);
    QString ImportWorkout(const QString &envelopeJson);
    QString GetWorkoutProfiles();
    QString GetWorkoutProfileChoices();
    bool SetWorkoutProfile(const QString &workoutType, const QString &profileId);

    // Battery telemetry
    QString GetBatteryHistory(int hours);
    QString GetBatteryPrediction();
    QString GetBatteryHealth();
    QString GetCurrentState();

    // Charge limit (battery protection)
    bool GetChargeLimitEnabled();
    int GetChargeLimitPercent();
    bool SetChargeLimitEnabled(bool enabled);
    bool SetChargeLimitPercent(int percent);

    // ── Health monitoring ─────────────────────────────────────────────
    QString GetHealthSettings();
    bool SetHealthSettings(const QString &settingsJson);
    QString GetHealthData(const QString &metric, qint64 fromTs, qint64 toTs);
    QString GetHealthDataAggregated(const QString &metric, qint64 fromTs,
                                    qint64 toTs, int bucketMinutes);
    QString GetHealthLatest(const QString &metric, int count);
    QString GetHealthSummary();

    // ── Sensor access coordination ─────────────────────────────────────
    // Called by fitness/health apps to ensure a sensor stays active at the
    // requested minimum sampling interval.  Powerd will not down-clock
    // or disable the sensor while at least one access grant is active.
    bool RequestSensorAccess(const QString &sensorName, int minIntervalMs);
    bool ReleaseSensorAccess(const QString &sensorName);
    QString AcquireSensorLease(const QString &sensorName, int minIntervalMs,
                               const QString &purpose, int ttlMs);
    bool RenewSensorLease(const QString &leaseId, int ttlMs);
    bool ReleaseSensorLease(const QString &leaseId);
    QString GetAvailableSensors();
    QString GetActiveSensorGrants();
    QString GetSensorDiagnostics();
    QString ImportLegacyHealthBatch(const QString &batchJson);
    QString GetImportedHealthRecord(const QString &destinationId);
    QString GetImportedHealthRecords(
        const QString &kind, int offset, int limit);

    // Display and user-input coordination
    QString GetDisplayState();
    QString SetDisplayPolicy(const QString &policyJson);
    QString RequestDisplayState(bool on);
    QString AcquireDisplayInputLease(
        const QString &purpose, int ttlMs);
    QString RenewDisplayInputLease(
        const QString &leaseId, int ttlMs);
    QString ReleaseDisplayInputLease(const QString &leaseId);
    bool RequestInteractionBoost(int durationMs);

    // On-demand audio subsystem (ADSP, pulseaudio, ngfd) leases
    QString AcquireAudioLease(const QString &purpose, int ttlMs);
    QString AcquireDetachedAudioLease(const QString &purpose, int ttlMs);
    QString RenewAudioLease(const QString &leaseId, int ttlMs);
    QString ReleaseAudioLease(const QString &leaseId);
    QString GetAudioLeaseState();

    // CPU wake leases: keep the system out of suspend, nothing else
    QString AcquireWakeLease(const QString &purpose, int ttlMs);
    QString RenewWakeLease(const QString &leaseId, int ttlMs);
    QString ReleaseWakeLease(const QString &leaseId);
    QString GetWakeLeaseState();

    // Scheduled radio sync: Bluetooth or Wi-Fi comes on at a set time and
    // every interval after it, then the idle shutdown turns it off again.
    QString GetRadioSyncSchedule();
    bool SetRadioSyncSchedule(const QString &radio, int intervalMinutes,
                              int startMinute);

    // Scheduled radio off: the reverse nudge, for a bedtime/off window (for
    // example "Bluetooth off from 23:00"). Like the sync schedule, this is a
    // one-shot nudge: it switches the radio off at the chosen time, but does
    // not block the user, a profile or the sync schedule from switching it
    // back on inside the window.
    QString GetRadioOffSchedule();
    bool SetRadioOffSchedule(const QString &radio, int intervalMinutes,
                             int startMinute);

    // Bedtime Power Saver (BAND): inside the bedtime window and once the
    // watch has been idle, the application processor is powered off and an
    // RTC alarm wakes the watch at the wake time. See the README for the
    // JSON schema, the request-file contract and the vetoes.
    QString GetBandSchedule();
    // Partial update of enabled, bedtime_minute, wake_minute,
    // min_battery_percent and heart_rate. False, with nothing changed, for
    // anything else.
    bool SetBandSchedule(const QString &json);
    // Manual entry: "manual[:<seconds>]", or "idle[:<seconds>]" to turn the
    // panel off first. Same vetoes as the schedule, except the window length
    // and the idle wait. Returns {"ok": bool, "detail": string}.
    QString EnterBand(const QString &reason);
    // Withdraws a pending request or an entry that has not been committed.
    bool CancelBand();

    // The user's Bluetooth chest strap: {address, name, state, bpm,
    // last_check}, as in HeartRateStrap::state(). {} without one.
    QString GetHeartRateStrap();
    // Uses this strap in workouts and tries it now. An empty address forgets
    // it. False when the address is wrong or could not be saved.
    bool SetHeartRateStrap(const QString &address, const QString &name);
    // Connects for a minute. False without a strap.
    bool CheckHeartRateStrap();

    // The buttons beside the power key and what each of them does.
    QString GetButtons();
    bool SetButtonAction(int code, const QString &action);

    // Sync with the phone. SyncNow turns Bluetooth on for it and returns
    // "started", "already_on", "running", "airplane" or "failed".
    QString SyncNow();
    // The same for five minutes in which a new phone can pair. A running sync
    // is ended for it.
    QString PairPhone();
    void CancelPairPhone();
    // {active, live, paused, airplane, pairing, starting, name, phone_known, apps, last_result,
    // last_ms, last_synced_ms}
    QString GetPhoneSyncState();
    // For the bolide-syncd that powerd started, and refused to anyone else:
    // what to do ({reason, opened, live, battery}), and how it ended.
    QString BeginPhoneSync();
    void FinishPhoneSync(const QString &result, const QStringList &apps);
    // Keeps the watch awake for an instant sync. Returns the battery level.
    int HoldPhoneSync(int ms);
    // Whether an instant sync waits for its phone. Advertising has to start
    // again after this and after PhoneSearchSlowed.
    void SetPhoneSearch(bool searching);
    // For bolide-syncd: Microcore's data messages and its acknowledgements.
    // An empty object for an unknown category.
    QString RequestPhoneHealth(const QString &category, qlonglong sinceMs);
    bool AcknowledgePhoneHealth(const QString &messageJson);

    // Screen inactivity timeout, in milliseconds, before the panel blanks
    // with no interaction leases held. See
    // DisplayController::inactivityTimeoutChoicesMs() for the allowed values.
    int GetDisplayTimeoutMs();
    bool SetDisplayTimeoutMs(int ms);
    QString GetDisplayTimeoutChoicesMs();

Q_SIGNALS:
    void ActiveProfileChanged(const QString &id, const QString &name);
    void ProfilesChanged();
    void WorkoutStarted(const QString &workoutType, const QString &profileId);
    void WorkoutStopped();
    void WorkoutStateChanged(const QString &stateJson);
    void BatteryLevelChanged(int level, bool charging);
    void BatteryHealthChanged(int healthPercent, int learnedMah, int designMah);
    void ChargeLimitChanged(bool enabled, int percent);
    void SensorAccessGranted(const QString &sensorName, int effectiveIntervalMs);
    void SensorAccessReleased(const QString &sensorName);
    void HealthSettingsChanged(const QString &settingsJson);
    void HealthDataUpdated(const QString &metric);
    void DisplayStateChanged(const QString &stateJson);
    void RadioSyncScheduleChanged();
    void RadioOffScheduleChanged();
    void BandScheduleChanged();
    void HeartRateStrapChanged();
    void ButtonsChanged();
    // `woke`: the press lit the screen.
    void ButtonPressed(int code, const QString &action, bool woke);
    void PhoneSyncChanged();
    void PhoneHealthChanged(bool urgent);
    void PhoneSearchSlowed();
    void DisplayTimeoutChanged(int ms);

private Q_SLOTS:
    void onProfileManagerActiveProfileChanged(const QString &id, const QString &name);
    void onProfileManagerProfilesChanged();
    void onDisplayOperationFinished(
        quint64 operationId, const QJsonObject &result);

private:
    struct PendingDisplayReply {
        PendingDisplayReply()
            : connection(QString())
        {
        }

        PendingDisplayReply(
            const QDBusConnection &replyConnection,
            const QDBusMessage &replyRequest)
            : connection(replyConnection)
            , request(replyRequest)
        {
        }

        QDBusConnection connection;
        QDBusMessage request;
    };

    ProfileManager *m_profileManager;
    BatteryMonitor *m_batteryMonitor;
    HealthMonitor *m_healthMonitor;
    HealthStore *m_healthStore;
    SensorLeaseManager *m_sensorLeases;
    SubsystemController *m_subsystems;
    WorkoutController *m_workoutController;
    UserLifecycleController *m_lifecycleController;
    DisplayController *m_displayController;
    SystemController *m_systemController;
    AudioLeaseManager *m_audioLeases;
    WakeLeaseManager *m_wakeLeases;
    RadioSyncScheduler *m_radioSync;
    RadioSyncScheduler *m_radioOffSchedule;
    BandController *m_band;
    McuHistorySync *m_mcuSync = nullptr;
    HeartRateStrap *m_strap = nullptr;
    ButtonActions *m_buttons = nullptr;
    PhoneSync *m_phoneSync = nullptr;
    PhoneHealth *m_phoneHealth = nullptr;
    CallerCheck m_isUser;
    CallerCheck m_isSyncService;
    QHash<quint64, PendingDisplayReply> m_pendingDisplayReplies;
    QString m_cachedProfilesJson;  // Invalidated on ProfilesChanged

    // ── Sensor access tracking ─────────────────────────────────────────
    QMap<QString, QStringList> m_legacyLeaseIds;
    const QDBusContext &dbusContext() const;
    bool calledFromDBus() const;
    QString requestCaller() const;
    bool servesPhoneSync();
    bool mayPairPhone();
    void refusePhoneSync(const QString &why);
    QString beginDisplayOperation(quint64 operationId);
    QString compactJson(const QJsonObject &object) const;
    QString audioLeaseUnavailable() const;
    QString wakeLeaseUnavailable() const;
};

#endif // DBUSINTERFACE_H
