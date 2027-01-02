#include "dbusinterface.h"
#include "audioleasemanager.h"
#include "wakeleasemanager.h"
#include "radiosyncscheduler.h"
#include "bandcontroller.h"
#include "profilemodel.h"
#include "subsystemcontroller.h"
#include "subsystempolicy.h"
#include "workoutcontroller.h"
#include "userlifecyclecontroller.h"
#include "displaycontroller.h"
#include "systemcontroller.h"
#include "buttonactions.h"
#include "heartratestrap.h"
#include "phonehealth.h"
#include "phonesync.h"
#include "mcuhistorysync.h"
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QJsonParseError>
#include <QDBusMessage>
#include <QDBusConnection>
#include <QDateTime>
#include <QDebug>
#include <QThreadPool>

static const QString kOnlySync =
    QStringLiteral("only for the running phone sync");

DBusInterface::DBusInterface(ProfileManager *pm, BatteryMonitor *bm,
                             HealthMonitor *hm, HealthStore *hs,
                             SensorLeaseManager *sensorLeases,
                             SubsystemController *subsystems,
                             WorkoutController *workout,
                             UserLifecycleController *lifecycle,
                             DisplayController *display,
                             SystemController *system,
                             AudioLeaseManager *audioLeases,
                             WakeLeaseManager *wakeLeases,
                             RadioSyncScheduler *radioSync,
                             RadioSyncScheduler *radioOffSchedule,
                             BandController *band)
    : QDBusAbstractAdaptor(pm)
    , m_profileManager(pm)
    , m_batteryMonitor(bm)
    , m_healthMonitor(hm)
    , m_healthStore(hs)
    , m_sensorLeases(sensorLeases)
    , m_subsystems(subsystems)
    , m_workoutController(workout)
    , m_lifecycleController(lifecycle)
    , m_displayController(display)
    , m_systemController(system)
    , m_audioLeases(audioLeases)
    , m_wakeLeases(wakeLeases)
    , m_radioSync(radioSync)
    , m_radioOffSchedule(radioOffSchedule)
    , m_band(band)
{
    // Connect ProfileManager signals to D-Bus signals
    connect(m_profileManager, &ProfileManager::activeProfileChanged,
            this, &DBusInterface::onProfileManagerActiveProfileChanged);
    connect(m_profileManager, &ProfileManager::profilesChanged,
            this, &DBusInterface::onProfileManagerProfilesChanged);

    // Forward battery health changes
    if (m_batteryMonitor) {
        connect(m_batteryMonitor, &BatteryMonitor::healthChanged, this, [this]() {
            emit BatteryHealthChanged(
                m_batteryMonitor->healthPercent(),
                m_batteryMonitor->learnedCapacityMah(),
                m_batteryMonitor->designCapacityMah());
        });
        connect(m_batteryMonitor, &BatteryMonitor::chargeLimitChanged,
                this, &DBusInterface::ChargeLimitChanged);
    }

    if (m_radioSync) {
        connect(m_radioSync, &RadioSyncScheduler::scheduleChanged,
                this, &DBusInterface::RadioSyncScheduleChanged);
    }

    if (m_radioOffSchedule) {
        connect(m_radioOffSchedule, &RadioSyncScheduler::scheduleChanged,
                this, &DBusInterface::RadioOffScheduleChanged);
    }

    if (m_band) {
        connect(m_band, &BandController::changed,
                this, &DBusInterface::BandScheduleChanged);
    }

    // Forward health monitor signals
    if (m_healthMonitor) {
        connect(m_healthMonitor, &HealthMonitor::healthDataUpdated,
                this, &DBusInterface::HealthDataUpdated);
        connect(m_healthMonitor, &HealthMonitor::settingsChanged,
                this, [this](const HealthSettings &) {
            // Clients edit the saved settings, not the profile-limited copy.
            emit HealthSettingsChanged(
                compactJson(m_healthMonitor->settings().toJson()));
        });
    }
    if (m_workoutController) {
        connect(m_workoutController,
                &WorkoutController::workoutStateChanged,
                this, &DBusInterface::WorkoutStateChanged);
        connect(m_workoutController,
                &WorkoutController::workoutActiveChanged,
                this, [this](bool active, const QString &type) {
            if (active) {
                const QJsonObject state =
                    m_workoutController->state();
                emit WorkoutStarted(
                    type, state.value(QStringLiteral("profile_id")).toString());
            } else {
                emit WorkoutStopped();
            }
        });
    }
    if (m_displayController) {
        connect(
            m_displayController, &DisplayController::stateChanged,
            this, [this](const QJsonObject &state) {
                emit DisplayStateChanged(compactJson(state));
            });
        connect(
            m_displayController,
            &DisplayController::operationFinished,
            this, &DBusInterface::onDisplayOperationFinished);
    }
}

QString DBusInterface::GetProfiles()
{
    if (m_cachedProfilesJson.isEmpty()) {
        QJsonArray profilesArray;
        const QList<PowerProfile> profiles = m_profileManager->profiles();
        for (const PowerProfile &profile : profiles) {
            profilesArray.append(profile.toJson());
        }
        QJsonDocument doc(profilesArray);
        m_cachedProfilesJson = QString::fromUtf8(doc.toJson(QJsonDocument::Compact));
    }
    return m_cachedProfilesJson;
}

QString DBusInterface::GetActiveProfile()
{
    return m_profileManager->activeProfileId();
}

bool DBusInterface::SetActiveProfile(const QString &id)
{
    if (m_lifecycleController)
        m_lifecycleController->setDemand(
            QStringLiteral("settings"), true, 30);
    if (id.isEmpty()) {
        qWarning() << "SetActiveProfile: empty profile ID";
        return false;
    }
    if (m_workoutController && m_workoutController->active() &&
        m_profileManager->activeProfileId() != id) {
        qWarning() << "SetActiveProfile: active workout owns profile selection";
        return false;
    }
    
    const PowerProfile profile = m_profileManager->profile(id);
    if (!profile.isValid()) {
        qWarning() << "SetActiveProfile: profile not found:" << id;
        return false;
    }

    if (m_subsystems &&
        !m_subsystems->requestRequirements(
            QStringLiteral("profile"),
            profileSubsystemRequirements(profile),
            QStringLiteral("D-Bus profile switch ") + id)) {
        m_subsystems->cancelPendingRequirements(
            QStringLiteral("profile"),
            QStringLiteral("D-Bus profile switch rejected"));
        qWarning() << "SetActiveProfile: subsystem transaction failed for" << id;
        return false;
    }

    bool success = m_profileManager->setActiveProfile(id);
    if (success) {
        m_profileManager->saveProfiles();
    } else if (m_subsystems) {
        m_subsystems->requestRequirements(
            QStringLiteral("profile"),
            profileSubsystemRequirements(
                m_profileManager->activeProfile()),
            QStringLiteral("D-Bus profile switch rollback"));
    }
    return success;
}

QString DBusInterface::GetProfile(const QString &id)
{
    if (id.isEmpty()) {
        qWarning() << "GetProfile: empty profile ID";
        return QString();
    }
    
    PowerProfile profile = m_profileManager->profile(id);
    if (!profile.isValid()) {
        qWarning() << "GetProfile: profile not found:" << id;
        return QString();
    }
    
    QJsonDocument doc(profile.toJson());
    return QString::fromUtf8(doc.toJson(QJsonDocument::Compact));
}

bool DBusInterface::UpdateProfile(const QString &profileJson)
{
    if (m_lifecycleController)
        m_lifecycleController->setDemand(
            QStringLiteral("settings"), true, 30);
    if (profileJson.isEmpty()) {
        qWarning() << "UpdateProfile: empty JSON";
        return false;
    }
    
    QJsonParseError parseError;
    QJsonDocument doc = QJsonDocument::fromJson(profileJson.toUtf8(), &parseError);
    
    if (parseError.error != QJsonParseError::NoError) {
        qWarning() << "UpdateProfile: JSON parse error:" << parseError.errorString();
        return false;
    }
    
    if (!doc.isObject()) {
        qWarning() << "UpdateProfile: JSON is not an object";
        return false;
    }
    
    PowerProfile profile = PowerProfile::fromJson(doc.object());
    if (!profile.isValid()) {
        qWarning() << "UpdateProfile: invalid profile data";
        return false;
    }

    const bool active = m_profileManager->activeProfileId().compare(
        profile.id, Qt::CaseInsensitive) == 0;
    if (active && m_subsystems &&
        !m_subsystems->requestRequirements(
            QStringLiteral("profile"),
            profileSubsystemRequirements(profile),
            QStringLiteral("D-Bus active profile update ") + profile.id)) {
        m_subsystems->cancelPendingRequirements(
            QStringLiteral("profile"),
            QStringLiteral("D-Bus active profile update rejected"));
        qWarning() << "UpdateProfile: subsystem transaction failed for"
                   << profile.id;
        return false;
    }

    const bool success = m_profileManager->updateProfile(profile);
    if (success) {
        m_profileManager->saveProfiles();
    } else if (active && m_subsystems) {
        m_subsystems->requestRequirements(
            QStringLiteral("profile"),
            profileSubsystemRequirements(
                m_profileManager->activeProfile()),
            QStringLiteral("D-Bus active profile update rollback"));
    }
    return success;
}

QString DBusInterface::AddProfile(const QString &profileJson)
{
    if (profileJson.isEmpty()) {
        qWarning() << "AddProfile: empty JSON";
        return QString();
    }
    
    QJsonParseError parseError;
    QJsonDocument doc = QJsonDocument::fromJson(profileJson.toUtf8(), &parseError);
    
    if (parseError.error != QJsonParseError::NoError) {
        qWarning() << "AddProfile: JSON parse error:" << parseError.errorString();
        return QString();
    }
    
    if (!doc.isObject()) {
        qWarning() << "AddProfile: JSON is not an object";
        return QString();
    }
    
    PowerProfile profile = PowerProfile::fromJson(doc.object());
    
    // ID will be auto-generated if empty
    bool success = m_profileManager->addProfile(profile);
    if (!success) {
        qWarning() << "AddProfile: failed to add profile";
        return QString();
    }
    
    m_profileManager->saveProfiles();
    
    // Find the newly added profile to get the (possibly auto-generated) ID
    QList<PowerProfile> allProfiles = m_profileManager->profiles();
    if (!allProfiles.isEmpty()) {
        return allProfiles.last().id;
    }
    return profile.id;
}

bool DBusInterface::DeleteProfile(const QString &id)
{
    if (id.isEmpty()) {
        qWarning() << "DeleteProfile: empty profile ID";
        return false;
    }
    
    bool success = m_profileManager->deleteProfile(id);
    if (success) {
        m_profileManager->saveProfiles();
    }
    return success;
}

bool DBusInterface::StartWorkout(const QString &workoutType)
{
    return m_workoutController &&
        m_workoutController->startWorkout(workoutType);
}

bool DBusInterface::PauseWorkout()
{
    return m_workoutController &&
        m_workoutController->pauseWorkout();
}

bool DBusInterface::ResumeWorkout()
{
    return m_workoutController &&
        m_workoutController->resumeWorkout();
}

bool DBusInterface::StopWorkout()
{
    if (!m_workoutController)
        return false;
    // Once the end is saved the workout is over for the caller; the sensors
    // and the previous profile follow on their own.
    return m_workoutController->stopWorkout() ||
        m_workoutController->state().value(QStringLiteral("status"))
                .toString() == QLatin1String("stopping");
}

QString DBusInterface::GetWorkoutState()
{
    return m_workoutController
        ? m_workoutController->stateJson()
        : QString::fromLatin1(
            "{\"active\":false,\"paused\":false,\"status\":\"idle\","
            "\"source\":\"powerd\",\"persistence_authoritative\":true}");
}

QString DBusInterface::GetWorkoutLiveState()
{
    return m_workoutController ? m_workoutController->stateJson(false)
                               : GetWorkoutState();
}

QString DBusInterface::GetRecentWorkouts(int limit)
{
    QJsonArray workouts;
    const int boundedLimit = qBound(1, limit, 500);
    if (m_healthStore) {
        const bool wasOpen = m_healthStore->isOpen();
        if (wasOpen || m_healthStore->open()) {
            workouts = m_healthStore->recentWorkouts(boundedLimit);
            if (!wasOpen)
                m_healthStore->close();
        } else {
            qWarning() << "GetRecentWorkouts: health store unavailable";
        }
    }
    return QString::fromUtf8(
        QJsonDocument(workouts).toJson(QJsonDocument::Compact));
}

QString DBusInterface::GetWorkout(const QString &sessionId)
{
    QJsonObject reply;
    if (!m_healthStore) {
        reply[QStringLiteral("found")] = false;
        reply[QStringLiteral("error")] =
            QStringLiteral("health_store_unavailable");
        reply[QStringLiteral("retryable")] = true;
        reply[QStringLiteral("truncated")] = false;
        reply[QStringLiteral("max_results")] =
            HealthStore::MAX_WORKOUT_READ_RESULTS;
    } else {
        const bool wasOpen = m_healthStore->isOpen();
        if (wasOpen || m_healthStore->open()) {
            reply = m_healthStore->workoutDetails(sessionId);
            if (!wasOpen)
                m_healthStore->close();
        } else {
            reply[QStringLiteral("found")] = false;
            reply[QStringLiteral("error")] =
                QStringLiteral("health_store_unavailable");
            reply[QStringLiteral("retryable")] = true;
            reply[QStringLiteral("truncated")] = false;
            reply[QStringLiteral("max_results")] =
                HealthStore::MAX_WORKOUT_READ_RESULTS;
        }
    }
    return QString::fromUtf8(
        QJsonDocument(reply).toJson(QJsonDocument::Compact));
}

QString DBusInterface::GetWorkoutSummary(const QString &sessionId)
{
    // A few hours of GPS and heart rate take about a second to read, too long
    // for the thread that also switches the display.
    if (m_healthStore && calledFromDBus()) {
        const QDBusMessage request = dbusContext().message();
        if (!request.isReplyRequired())
            return QString();
        request.setDelayedReply(true);
        const QDBusConnection connection = dbusContext().connection();
        const QString path = m_healthStore->databasePath();
        QThreadPool::globalInstance()->start(
            [connection, request, path, sessionId]() {
            const QJsonObject summary =
                HealthStore::readWorkoutSummary(path, sessionId);
            connection.send(request.createReply(QString::fromUtf8(
                QJsonDocument(summary).toJson(QJsonDocument::Compact))));
        });
        return QString();
    }
    QJsonObject reply;
    reply[QStringLiteral("v")] = 1;
    reply[QStringLiteral("found")] = false;
    reply[QStringLiteral("session_id")] = sessionId;
    reply[QStringLiteral("error")] =
        QStringLiteral("health_store_unavailable");
    if (m_healthStore) {
        const bool wasOpen = m_healthStore->isOpen();
        if (wasOpen || m_healthStore->open()) {
            reply = m_healthStore->workoutSummary(sessionId);
            if (!wasOpen)
                m_healthStore->close();
        }
    }
    return QString::fromUtf8(
        QJsonDocument(reply).toJson(QJsonDocument::Compact));
}

QString DBusInterface::GetWorkoutSamples(
    const QString &sessionId, int offset, int limit)
{
    QJsonObject reply;
    if (!m_healthStore) {
        reply[QStringLiteral("found")] = false;
        reply[QStringLiteral("session_id")] = sessionId;
        reply[QStringLiteral("error")] =
            QStringLiteral("health_store_unavailable");
        reply[QStringLiteral("retryable")] = true;
        reply[QStringLiteral("offset")] = qMax(0, offset);
        reply[QStringLiteral("limit")] = qBound(1, limit, 500);
        reply[QStringLiteral("next_offset")] = qMax(0, offset);
        reply[QStringLiteral("samples")] = QJsonArray();
        reply[QStringLiteral("truncated")] = false;
    } else {
        const bool wasOpen = m_healthStore->isOpen();
        if (wasOpen || m_healthStore->open()) {
            reply = m_healthStore->workoutSamplesPage(
                sessionId, offset, limit);
            if (!wasOpen)
                m_healthStore->close();
        } else {
            reply[QStringLiteral("found")] = false;
            reply[QStringLiteral("session_id")] = sessionId;
            reply[QStringLiteral("error")] =
                QStringLiteral("health_store_unavailable");
            reply[QStringLiteral("retryable")] = true;
            reply[QStringLiteral("offset")] = qMax(0, offset);
            reply[QStringLiteral("limit")] = qBound(1, limit, 500);
            reply[QStringLiteral("next_offset")] = qMax(0, offset);
            reply[QStringLiteral("samples")] = QJsonArray();
            reply[QStringLiteral("truncated")] = false;
        }
    }
    return compactJson(reply);
}

QString DBusInterface::ImportWorkout(const QString &envelopeJson)
{
    if (!m_healthStore)
        return QString::fromLatin1(
            "{\"accepted\":false,\"retryable\":true,"
            "\"persistence_authoritative\":false,"
            "\"error\":\"health store unavailable\"}");
    const bool wasOpen = m_healthStore->isOpen();
    if (!wasOpen && !m_healthStore->open()) {
        QJsonObject reply;
        reply[QStringLiteral("accepted")] = false;
        reply[QStringLiteral("retryable")] = true;
        reply[QStringLiteral("persistence_authoritative")] = false;
        reply[QStringLiteral("error")] =
            QStringLiteral("health store unavailable");
        return QString::fromUtf8(
            QJsonDocument(reply).toJson(QJsonDocument::Compact));
    }
    const QJsonObject reply =
        m_healthStore->importWorkoutEnvelope(envelopeJson);
    if (!wasOpen)
        m_healthStore->close();
    return QString::fromUtf8(
        QJsonDocument(reply).toJson(QJsonDocument::Compact));
}

QString DBusInterface::GetWorkoutProfiles()
{
    QJsonObject workoutObj;
    const QMap<QString, QString> workoutProfiles = m_profileManager->workoutProfiles();
    
    for (auto it = workoutProfiles.constBegin(); it != workoutProfiles.constEnd(); ++it) {
        workoutObj[it.key()] = it.value();
    }
    
    QJsonDocument doc(workoutObj);
    return QString::fromUtf8(doc.toJson(QJsonDocument::Compact));
}

QString DBusInterface::GetWorkoutProfileChoices()
{
    return QString::fromUtf8(QJsonDocument(
        m_workoutController ? m_workoutController->profileChoices()
                            : QJsonArray()).toJson(QJsonDocument::Compact));
}

bool DBusInterface::SetWorkoutProfile(const QString &workoutType, const QString &profileId)
{
    if (m_lifecycleController)
        m_lifecycleController->setDemand(
            QStringLiteral("settings"), true, 30);
    if (workoutType.isEmpty()) {
        qWarning() << "SetWorkoutProfile: empty workout type";
        return false;
    }
    if (m_workoutController && m_workoutController->active()) {
        qWarning() << "SetWorkoutProfile: workout already active";
        return false;
    }
    
    bool success = m_profileManager->setWorkoutProfile(workoutType, profileId);
    if (success) {
        m_profileManager->saveProfiles();
    }
    return success;
}

QString DBusInterface::GetBatteryHistory(int hours)
{
    if (!m_batteryMonitor)
        return QStringLiteral("[]");

    QVector<BatteryMonitor::BatteryEntry> entries = m_batteryMonitor->history(hours);
    QJsonArray arr;
    for (const auto &e : entries) {
        QJsonObject obj;
        obj[QLatin1String("timestamp")] = e.timestamp;
        obj[QLatin1String("level")] = e.level;
        obj[QLatin1String("charging")] = e.charging;
        obj[QLatin1String("charger_connected")] = e.chargerConnected;
        obj[QLatin1String("screen_on")] = e.screenOn;
        obj[QLatin1String("workout_active")] = e.workoutActive;
        obj[QLatin1String("profile")] = e.activeProfile;
        arr.append(obj);
    }
    QJsonDocument doc(arr);
    return QString::fromUtf8(doc.toJson(QJsonDocument::Compact));
}

QString DBusInterface::GetBatteryPrediction()
{
    if (!m_batteryMonitor) {
        QJsonObject obj;
        obj[QLatin1String("hours_remaining")] = -1;
        obj[QLatin1String("confidence")] = QLatin1String("low");
        QJsonDocument doc(obj);
        return QString::fromUtf8(doc.toJson(QJsonDocument::Compact));
    }
    QJsonDocument doc(m_batteryMonitor->prediction());
    return QString::fromUtf8(doc.toJson(QJsonDocument::Compact));
}

QString DBusInterface::GetBatteryHealth()
{
    if (!m_batteryMonitor) {
        QJsonObject obj;
        obj[QLatin1String("health_percent")] = -1;
        obj[QLatin1String("confidence")] = QLatin1String("unavailable");
        QJsonDocument doc(obj);
        return QString::fromUtf8(doc.toJson(QJsonDocument::Compact));
    }
    QJsonDocument doc(m_batteryMonitor->healthInfo());
    return QString::fromUtf8(doc.toJson(QJsonDocument::Compact));
}

QString DBusInterface::GetCurrentState()
{
    QJsonObject state;
    state[QLatin1String("active_profile")] = m_profileManager->activeProfileId();

    QJsonObject battery;
    if (m_batteryMonitor) {
        battery[QLatin1String("level")] = m_batteryMonitor->level();
        battery[QLatin1String("charging")] = m_batteryMonitor->charging();
        battery[QLatin1String("charger_connected")] =
            m_batteryMonitor->chargerConnected();
        battery[QLatin1String("health_percent")] = m_batteryMonitor->healthPercent();
        battery[QLatin1String("learned_capacity_mah")] = m_batteryMonitor->learnedCapacityMah();
        battery[QLatin1String("design_capacity_mah")] = m_batteryMonitor->designCapacityMah();
        battery[QLatin1String("cycle_count")] = m_batteryMonitor->cycleCount();
        battery[QLatin1String("health_confidence")] = m_batteryMonitor->healthConfidence();
        battery[QLatin1String("hardware_revision")] = m_batteryMonitor->hardwareRevision();
        battery[QLatin1String("capacity_source")] = m_batteryMonitor->capacitySource();
        battery[QLatin1String("charge_limit_enabled")] = m_batteryMonitor->chargeLimitEnabled();
        battery[QLatin1String("charge_limit_percent")] = m_batteryMonitor->chargeLimitPercent();
        battery[QLatin1String("charging_paused")] = m_batteryMonitor->chargingPaused();
        const QJsonObject observer = m_batteryMonitor->chargerObservationDiagnostics();
        if (!observer.isEmpty())
            battery[QLatin1String("charger_observer")] = observer;
    }
    state[QLatin1String("battery")] = battery;

    if (m_workoutController) {
        const QJsonObject workout = m_workoutController->state();
        state[QLatin1String("workout")] = workout;
        state[QLatin1String("workout_active")] =
            workout.value(QStringLiteral("active")).toBool();
        state[QLatin1String("workout_type")] =
            workout.value(QStringLiteral("workout_type")).toString();
    }
    if (m_lifecycleController)
        state[QLatin1String("user_lifecycle")] =
            m_lifecycleController->diagnostics();
    if (m_healthMonitor)
        state[QLatin1String("health")] = m_healthMonitor->diagnostics();
    if (m_sensorLeases)
        state[QLatin1String("sensors")] = m_sensorLeases->diagnostics();
    if (m_subsystems)
        state[QLatin1String("subsystems")] = m_subsystems->diagnostics();
    if (m_audioLeases)
        state[QLatin1String("audio_lease")] = m_audioLeases->diagnostics();
    if (m_wakeLeases)
        state[QLatin1String("wake_lease")] = m_wakeLeases->diagnostics();
    if (m_displayController)
        state[QLatin1String("display")] =
            m_displayController->diagnostics();
    if (m_radioSync)
        state[QLatin1String("radio_sync")] = m_radioSync->diagnostics();
    if (m_radioOffSchedule)
        state[QLatin1String("radio_off_schedule")] =
            m_radioOffSchedule->diagnostics();

    QJsonDocument doc(state);
    return QString::fromUtf8(doc.toJson(QJsonDocument::Compact));
}

void DBusInterface::setMcuHistorySync(McuHistorySync *sync)
{
    m_mcuSync = sync;
    if (m_mcuSync)
        connect(m_mcuSync, &McuHistorySync::dataImported,
                this, [this](const QString &metric) {
            emit HealthDataUpdated(metric == QLatin1String("mcu_sleep")
                                       ? QStringLiteral("sleep") : metric);
        });
}

void DBusInterface::setButtonActions(ButtonActions *buttons)
{
    m_buttons = buttons;
    if (!m_buttons)
        return;
    connect(buttons, &ButtonActions::changed,
            this, &DBusInterface::ButtonsChanged);
    connect(buttons, &ButtonActions::pressed,
            this, &DBusInterface::ButtonPressed);
}

void DBusInterface::setHeartRateStrap(HeartRateStrap *strap)
{
    m_strap = strap;
    if (m_strap)
        connect(m_strap, &HeartRateStrap::changed,
                this, &DBusInterface::HeartRateStrapChanged);
}

void DBusInterface::setPhoneSync(PhoneSync *sync, PhoneHealth *health,
                                 CallerCheck isUser, CallerCheck isSyncService)
{
    m_isUser = std::move(isUser);
    m_isSyncService = std::move(isSyncService);
    m_phoneSync = sync;
    m_phoneHealth = health;
    if (m_phoneSync) {
        connect(m_phoneSync, &PhoneSync::changed,
                this, &DBusInterface::PhoneSyncChanged);
        connect(m_phoneSync, &PhoneSync::healthChanged,
                this, &DBusInterface::PhoneHealthChanged);
    }
}

void DBusInterface::onProfileManagerActiveProfileChanged(const QString &id, const QString &name)
{
    emit ActiveProfileChanged(id, name);
}

void DBusInterface::onProfileManagerProfilesChanged()
{
    m_cachedProfilesJson.clear();  // Invalidate cache
    emit ProfilesChanged();
}

// ═══════════════════════════════════════════════════════════════════════════
// Sensor access coordination
// ═══════════════════════════════════════════════════════════════════════════

bool DBusInterface::RequestSensorAccess(const QString &sensorName, int minIntervalMs)
{
    if (sensorName.isEmpty() || minIntervalMs <= 0) {
        qWarning() << "RequestSensorAccess: invalid parameters:" << sensorName << minIntervalMs;
        return false;
    }

    if (!m_sensorLeases) {
        qWarning() << "RequestSensorAccess: lease manager unavailable";
        return false;
    }

    const QString caller = requestCaller();
    const QString leaseId = m_sensorLeases->acquireLease(
        caller, QStringLiteral("legacy-request"), sensorName,
        minIntervalMs, 30 * 60 * 1000);
    if (leaseId.isEmpty())
        return false;

    const QString key = caller + QLatin1Char('\n') + sensorName.trimmed().toLower();
    m_legacyLeaseIds[key].append(leaseId);
    const int effective = m_sensorLeases->effectiveInterval(sensorName);

    qInfo() << "Sensor access granted:" << sensorName
            << "interval:" << minIntervalMs << "ms"
            << "effective:" << effective << "ms"
            << "caller:" << caller;

    emit SensorAccessGranted(sensorName, effective);
    return true;
}

bool DBusInterface::ReleaseSensorAccess(const QString &sensorName)
{
    if (sensorName.isEmpty()) {
        qWarning() << "ReleaseSensorAccess: empty sensor name";
        return false;
    }

    if (!m_sensorLeases) {
        qWarning() << "ReleaseSensorAccess: lease manager unavailable";
        return false;
    }

    const QString caller = requestCaller();
    const QString key = caller + QLatin1Char('\n') + sensorName.trimmed().toLower();
    auto it = m_legacyLeaseIds.find(key);
    if (it == m_legacyLeaseIds.end() || it->isEmpty()) {
        qWarning() << "ReleaseSensorAccess: no active grants for:" << sensorName;
        return false;
    }

    const QString leaseId = it->takeLast();
    if (it->isEmpty())
        m_legacyLeaseIds.erase(it);

    if (!m_sensorLeases->releaseLease(leaseId, caller))
        return false;
    emit SensorAccessReleased(sensorName);
    return true;
}

QString DBusInterface::GetAvailableSensors()
{
    QJsonArray available = m_sensorLeases
        ? m_sensorLeases->diagnostics()
            .value(QStringLiteral("available_sensors")).toArray()
        : QJsonArray();
    QJsonArray arr;
    for (const QJsonValue &value : available) {
        const QString sensorName = value.toString();
        QJsonObject object;
        object[QLatin1String("name")] = sensorName;
        object[QLatin1String("active_grants")] = m_sensorLeases
            ? m_sensorLeases->leaseCount(sensorName) : 0;
        object[QLatin1String("effective_interval_ms")] = m_sensorLeases
            ? m_sensorLeases->effectiveInterval(sensorName) : 0;
        arr.append(object);
    }
    QJsonDocument doc(arr);
    return QString::fromUtf8(doc.toJson(QJsonDocument::Compact));
}

QString DBusInterface::GetActiveSensorGrants()
{
    const QJsonArray leases = m_sensorLeases
        ? m_sensorLeases->diagnostics().value(QStringLiteral("leases")).toArray()
        : QJsonArray();
    QJsonObject grouped;
    for (const QJsonValue &value : leases) {
        const QJsonObject lease = value.toObject();
        const QString sensorName = lease.value(QStringLiteral("sensor")).toString();
        QJsonObject sensorObject = grouped.value(sensorName).toObject();
        QJsonArray sensorLeases =
            sensorObject.value(QStringLiteral("leases")).toArray();
        QJsonArray intervals =
            sensorObject.value(QStringLiteral("intervals")).toArray();
        sensorLeases.append(lease);
        intervals.append(lease.value(QStringLiteral("interval_ms")));
        sensorObject[QStringLiteral("leases")] = sensorLeases;
        sensorObject[QStringLiteral("intervals")] = intervals;
        sensorObject[QStringLiteral("grant_count")] = sensorLeases.size();
        sensorObject[QStringLiteral("effective_interval_ms")] = m_sensorLeases
            ? m_sensorLeases->effectiveInterval(sensorName) : 0;
        grouped[sensorName] = sensorObject;
    }
    QJsonDocument doc(grouped);
    return QString::fromUtf8(doc.toJson(QJsonDocument::Compact));
}

QString DBusInterface::AcquireSensorLease(const QString &sensorName,
                                          int minIntervalMs,
                                          const QString &purpose,
                                          int ttlMs)
{
    if (!m_sensorLeases)
        return QString();
    return m_sensorLeases->acquireLease(
        requestCaller(), purpose, sensorName, minIntervalMs, ttlMs);
}

bool DBusInterface::RenewSensorLease(const QString &leaseId, int ttlMs)
{
    return m_sensorLeases &&
        m_sensorLeases->renewLease(leaseId, ttlMs, requestCaller());
}

bool DBusInterface::ReleaseSensorLease(const QString &leaseId)
{
    return m_sensorLeases &&
        m_sensorLeases->releaseLease(leaseId, requestCaller());
}

QString DBusInterface::GetSensorDiagnostics()
{
    QJsonObject result = m_sensorLeases
        ? m_sensorLeases->diagnostics() : QJsonObject();
    if (m_healthMonitor)
        result[QStringLiteral("health")] = m_healthMonitor->diagnostics();
    if (m_subsystems)
        result[QStringLiteral("subsystems")] = m_subsystems->diagnostics();
    if (m_audioLeases)
        result[QStringLiteral("audio_lease")] = m_audioLeases->diagnostics();
    QJsonDocument doc(result);
    return QString::fromUtf8(doc.toJson(QJsonDocument::Compact));
}

QString DBusInterface::ImportLegacyHealthBatch(
    const QString &batchJson)
{
    if (!m_healthStore) {
        return compactJson(QJsonObject{
            {QStringLiteral("accepted"), false},
            {QStringLiteral("persistence_authoritative"), false},
            {QStringLiteral("retryable"), true},
            {QStringLiteral("error"),
             QStringLiteral("health store unavailable")},
            {QStringLiteral("copied_count"), 0},
            {QStringLiteral("skipped_count"), 0},
            {QStringLiteral("failed_count"), 1}});
    }
    const bool wasOpen = m_healthStore->isOpen();
    if (!wasOpen && !m_healthStore->open()) {
        return compactJson(QJsonObject{
            {QStringLiteral("accepted"), false},
            {QStringLiteral("persistence_authoritative"), false},
            {QStringLiteral("retryable"), true},
            {QStringLiteral("error"),
             QStringLiteral("health store unavailable")},
            {QStringLiteral("copied_count"), 0},
            {QStringLiteral("skipped_count"), 0},
            {QStringLiteral("failed_count"), 1}});
    }
    const QJsonObject result =
        m_healthStore->importLegacyHealthBatch(batchJson);
    if (!wasOpen)
        m_healthStore->close();
    return compactJson(result);
}

QString DBusInterface::GetImportedHealthRecord(
    const QString &destinationId)
{
    if (!m_healthStore) {
        return compactJson(QJsonObject{
            {QStringLiteral("found"), false},
            {QStringLiteral("retryable"), true},
            {QStringLiteral("error"),
             QStringLiteral("health store unavailable")}});
    }
    const bool wasOpen = m_healthStore->isOpen();
    if (!wasOpen && !m_healthStore->open()) {
        return compactJson(QJsonObject{
            {QStringLiteral("found"), false},
            {QStringLiteral("retryable"), true},
            {QStringLiteral("error"),
             QStringLiteral("health store unavailable")}});
    }
    const QJsonObject result =
        m_healthStore->importedHealthRecord(destinationId);
    if (!wasOpen)
        m_healthStore->close();
    return compactJson(result);
}

QString DBusInterface::GetImportedHealthRecords(
    const QString &kind, int offset, int limit)
{
    if (!m_healthStore) {
        return compactJson(QJsonObject{
            {QStringLiteral("found"), false},
            {QStringLiteral("kind"), kind},
            {QStringLiteral("retryable"), true},
            {QStringLiteral("error"),
             QStringLiteral("health store unavailable")}});
    }
    const bool wasOpen = m_healthStore->isOpen();
    if (!wasOpen && !m_healthStore->open()) {
        return compactJson(QJsonObject{
            {QStringLiteral("found"), false},
            {QStringLiteral("kind"), kind},
            {QStringLiteral("retryable"), true},
            {QStringLiteral("error"),
             QStringLiteral("health store unavailable")}});
    }
    const QJsonObject result =
        m_healthStore->importedHealthRecords(kind, offset, limit);
    if (!wasOpen)
        m_healthStore->close();
    return compactJson(result);
}

QString DBusInterface::GetDisplayState()
{
    if (!m_displayController) {
        return compactJson(QJsonObject{
            {QStringLiteral("generation"), 0},
            {QStringLiteral("state_status"),
             QStringLiteral("unknown")},
            {QStringLiteral("fault"),
             QStringLiteral("display-controller-unavailable")}});
    }
    return m_displayController->stateJson();
}

QString DBusInterface::SetDisplayPolicy(const QString &policyJson)
{
    if (policyJson.toUtf8().size() > 64 * 1024) {
        return compactJson(QJsonObject{
            {QStringLiteral("outcome"),
             QStringLiteral("rejected")},
            {QStringLiteral("retryable"), false},
            {QStringLiteral("error"),
             QStringLiteral("display policy JSON is too large")}});
    }
    QJsonParseError parseError;
    const QJsonDocument document =
        QJsonDocument::fromJson(
            policyJson.toUtf8(), &parseError);
    if (parseError.error != QJsonParseError::NoError ||
        !document.isObject()) {
        return compactJson(QJsonObject{
            {QStringLiteral("outcome"),
             QStringLiteral("rejected")},
            {QStringLiteral("error"),
             QStringLiteral("display policy JSON is invalid")}});
    }
    if (!m_displayController) {
        return compactJson(QJsonObject{
            {QStringLiteral("outcome"),
             QStringLiteral("unknown")},
            {QStringLiteral("error"),
             QStringLiteral("display controller unavailable")},
            {QStringLiteral("retryable"), true}});
    }
    return beginDisplayOperation(
        m_displayController->setPolicy(document.object()));
}

QString DBusInterface::RequestDisplayState(bool on)
{
    if (!m_displayController) {
        return compactJson(QJsonObject{
            {QStringLiteral("outcome"),
             QStringLiteral("unknown")},
            {QStringLiteral("error"),
             QStringLiteral("display controller unavailable")},
            {QStringLiteral("retryable"), true}});
    }
    return beginDisplayOperation(
        m_displayController->requestDisplayState(on));
}

QString DBusInterface::AcquireDisplayInputLease(
    const QString &purpose, int ttlMs)
{
    if (!m_displayController) {
        return compactJson(QJsonObject{
            {QStringLiteral("outcome"),
             QStringLiteral("unknown")},
            {QStringLiteral("error"),
             QStringLiteral("display controller unavailable")},
            {QStringLiteral("retryable"), true}});
    }
    return beginDisplayOperation(
        m_displayController->acquireInputLease(
            requestCaller(), purpose, ttlMs));
}

QString DBusInterface::RenewDisplayInputLease(
    const QString &leaseId, int ttlMs)
{
    if (!m_displayController) {
        return compactJson(QJsonObject{
            {QStringLiteral("outcome"),
             QStringLiteral("unknown")},
            {QStringLiteral("error"),
             QStringLiteral("display controller unavailable")},
            {QStringLiteral("retryable"), true}});
    }
    return beginDisplayOperation(
        m_displayController->renewInputLease(
            requestCaller(), leaseId, ttlMs));
}

QString DBusInterface::ReleaseDisplayInputLease(
    const QString &leaseId)
{
    if (!m_displayController) {
        return compactJson(QJsonObject{
            {QStringLiteral("outcome"),
             QStringLiteral("unknown")},
            {QStringLiteral("error"),
             QStringLiteral("display controller unavailable")},
            {QStringLiteral("retryable"), true}});
    }
    return beginDisplayOperation(
        m_displayController->releaseInputLease(
            requestCaller(), leaseId));
}

bool DBusInterface::RequestInteractionBoost(int durationMs)
{
    return m_systemController &&
        m_systemController->requestInteractionBoost(durationMs);
}

QString DBusInterface::AcquireAudioLease(
    const QString &purpose, int ttlMs)
{
    if (!m_audioLeases)
        return audioLeaseUnavailable();
    return compactJson(
        m_audioLeases->acquire(requestCaller(), purpose, ttlMs));
}

QString DBusInterface::AcquireDetachedAudioLease(
    const QString &purpose, int ttlMs)
{
    if (!m_audioLeases)
        return audioLeaseUnavailable();
    return compactJson(
        m_audioLeases->acquireDetached(requestCaller(), purpose, ttlMs));
}

QString DBusInterface::RenewAudioLease(
    const QString &leaseId, int ttlMs)
{
    if (!m_audioLeases)
        return audioLeaseUnavailable();
    return compactJson(
        m_audioLeases->renew(requestCaller(), leaseId, ttlMs));
}

QString DBusInterface::ReleaseAudioLease(const QString &leaseId)
{
    if (!m_audioLeases)
        return audioLeaseUnavailable();
    return compactJson(
        m_audioLeases->release(requestCaller(), leaseId));
}

QString DBusInterface::GetAudioLeaseState()
{
    if (!m_audioLeases) {
        return compactJson(QJsonObject{
            {QStringLiteral("active"), false},
            {QStringLiteral("audioState"), QStringLiteral("unknown")},
            {QStringLiteral("audioReason"),
             QStringLiteral("audio-lease-unavailable")},
            {QStringLiteral("audioReady"), false},
            {QStringLiteral("leases"), QJsonArray()}});
    }
    return compactJson(m_audioLeases->leaseState());
}

QString DBusInterface::audioLeaseUnavailable() const
{
    return compactJson(QJsonObject{
        {QStringLiteral("ok"), false},
        {QStringLiteral("leaseId"), QString()},
        {QStringLiteral("ttlMs"), 0},
        {QStringLiteral("state"), QStringLiteral("unknown")},
        {QStringLiteral("reason"),
         QStringLiteral("audio-lease-unavailable")}});
}

QString DBusInterface::AcquireWakeLease(
    const QString &purpose, int ttlMs)
{
    if (!m_wakeLeases)
        return wakeLeaseUnavailable();
    return compactJson(
        m_wakeLeases->acquire(requestCaller(), purpose, ttlMs));
}

QString DBusInterface::RenewWakeLease(
    const QString &leaseId, int ttlMs)
{
    if (!m_wakeLeases)
        return wakeLeaseUnavailable();
    return compactJson(
        m_wakeLeases->renew(requestCaller(), leaseId, ttlMs));
}

QString DBusInterface::ReleaseWakeLease(const QString &leaseId)
{
    if (!m_wakeLeases)
        return wakeLeaseUnavailable();
    return compactJson(
        m_wakeLeases->release(requestCaller(), leaseId));
}

QString DBusInterface::GetWakeLeaseState()
{
    if (!m_wakeLeases) {
        return compactJson(QJsonObject{
            {QStringLiteral("active"), false},
            {QStringLiteral("leases"), QJsonArray()}});
    }
    return compactJson(m_wakeLeases->leaseState());
}

QString DBusInterface::GetRadioSyncSchedule()
{
    if (!m_radioSync)
        return QStringLiteral("{}");
    return compactJson(m_radioSync->toJson());
}

bool DBusInterface::SetRadioSyncSchedule(
    const QString &radio, int intervalMinutes, int startMinute)
{
    if (!m_radioSync)
        return false;
    if (m_lifecycleController)
        m_lifecycleController->setDemand(
            QStringLiteral("settings"), true, 30);
    return m_radioSync->setSchedule(radio, intervalMinutes, startMinute);
}

QString DBusInterface::GetRadioOffSchedule()
{
    if (!m_radioOffSchedule)
        return QStringLiteral("{}");
    return compactJson(m_radioOffSchedule->toJson());
}

bool DBusInterface::SetRadioOffSchedule(
    const QString &radio, int intervalMinutes, int startMinute)
{
    if (!m_radioOffSchedule)
        return false;
    if (m_lifecycleController)
        m_lifecycleController->setDemand(
            QStringLiteral("settings"), true, 30);
    return m_radioOffSchedule->setSchedule(
        radio, intervalMinutes, startMinute);
}

QString DBusInterface::GetBandSchedule()
{
    if (!m_band)
        return QStringLiteral("{\"available\":false}");
    return compactJson(m_band->toJson());
}

bool DBusInterface::SetBandSchedule(const QString &json)
{
    if (!m_band)
        return false;
    if (m_lifecycleController)
        m_lifecycleController->setDemand(
            QStringLiteral("settings"), true, 30);
    return m_band->setSchedule(json);
}

QString DBusInterface::EnterBand(const QString &reason)
{
    if (!m_band)
        return compactJson(QJsonObject{
            {QStringLiteral("ok"), false},
            {QStringLiteral("detail"), QStringLiteral("unavailable")}});
    return compactJson(m_band->enterBand(reason));
}

bool DBusInterface::CancelBand()
{
    return m_band && m_band->cancel();
}

QString DBusInterface::GetButtons()
{
    return m_buttons ? m_buttons->toJson() : QStringLiteral("[]");
}

bool DBusInterface::SetButtonAction(int code, const QString &action)
{
    return m_buttons && m_buttons->setAction(code, action);
}

QString DBusInterface::GetHeartRateStrap()
{
    return compactJson(m_strap ? m_strap->state() : QJsonObject());
}

bool DBusInterface::SetHeartRateStrap(const QString &address,
                                      const QString &name)
{
    if (!m_strap)
        return false;
    if (m_lifecycleController)
        m_lifecycleController->setDemand(
            QStringLiteral("settings"), true, 30);
    return m_strap->setStrap(address, name);
}

bool DBusInterface::CheckHeartRateStrap()
{
    return m_strap && m_strap->check();
}

QString DBusInterface::SyncNow()
{
    return m_phoneSync ? m_phoneSync->request(QStringLiteral("manual"))
                       : QStringLiteral("failed");
}

QString DBusInterface::PairPhone()
{
    return mayPairPhone() ? m_phoneSync->request(QStringLiteral("pairing"))
                          : QStringLiteral("failed");
}

void DBusInterface::CancelPairPhone()
{
    if (mayPairPhone())
        m_phoneSync->cancelPairing();
}

bool DBusInterface::mayPairPhone()
{
    if (m_phoneSync && m_isUser(requestCaller()))
        return true;
    refusePhoneSync(QStringLiteral("only for the user of the watch"));
    return false;
}

QString DBusInterface::GetPhoneSyncState()
{
    return compactJson(m_phoneSync ? m_phoneSync->toJson() : QJsonObject());
}

QString DBusInterface::BeginPhoneSync()
{
    const QString caller = requestCaller();
    QJsonObject terms = m_phoneSync && m_isSyncService(caller)
        ? m_phoneSync->begin(caller) : QJsonObject();
    if (terms.isEmpty()) {
        refusePhoneSync(kOnlySync);
        return QString();
    }
    terms.insert(QStringLiteral("battery"), m_batteryMonitor->level());
    return compactJson(terms);
}

void DBusInterface::FinishPhoneSync(const QString &result,
                                    const QStringList &apps)
{
    if (servesPhoneSync())
        m_phoneSync->finish(requestCaller(), result, apps);
}

int DBusInterface::HoldPhoneSync(int ms)
{
    if (servesPhoneSync())
        m_phoneSync->hold(ms);
    return m_batteryMonitor->level();
}

void DBusInterface::SetPhoneSearch(bool searching)
{
    if (servesPhoneSync())
        m_phoneSync->setSearching(searching);
}

QString DBusInterface::RequestPhoneHealth(const QString &category,
                                          qlonglong sinceMs)
{
    return servesPhoneSync()
        ? compactJson(m_phoneHealth->request(category, sinceMs)) : QString();
}

bool DBusInterface::AcknowledgePhoneHealth(const QString &messageJson)
{
    constexpr int maxLength = 4096;
    return servesPhoneSync() && messageJson.size() <= maxLength &&
        m_phoneHealth->acknowledge(
            QJsonDocument::fromJson(messageJson.toUtf8()).object());
}

bool DBusInterface::servesPhoneSync()
{
    if (m_phoneSync && m_phoneSync->servedBy(requestCaller()))
        return true;
    refusePhoneSync(kOnlySync);
    return false;
}

void DBusInterface::refusePhoneSync(const QString &why)
{
    if (calledFromDBus())
        dbusContext().sendErrorReply(QDBusError::AccessDenied, why);
}

int DBusInterface::GetDisplayTimeoutMs()
{
    if (!m_displayController)
        return 7000;
    return m_displayController->inactivityTimeoutMs();
}

bool DBusInterface::SetDisplayTimeoutMs(int ms)
{
    if (!m_displayController)
        return false;
    if (!m_displayController->setInactivityTimeoutMs(ms))
        return false;
    emit DisplayTimeoutChanged(ms);
    return true;
}

QString DBusInterface::GetDisplayTimeoutChoicesMs()
{
    QJsonArray choices;
    for (int ms : DisplayController::inactivityTimeoutChoicesMs())
        choices.append(ms);
    return compactJson(QJsonObject{{QStringLiteral("choices"), choices}});
}

QString DBusInterface::wakeLeaseUnavailable() const
{
    return compactJson(QJsonObject{
        {QStringLiteral("ok"), false},
        {QStringLiteral("leaseId"), QString()},
        {QStringLiteral("ttlMs"), 0},
        {QStringLiteral("reason"),
         QStringLiteral("wake-lease-unavailable")}});
}

void DBusInterface::onDisplayOperationFinished(
    quint64 operationId, const QJsonObject &result)
{
    const auto it = m_pendingDisplayReplies.constFind(operationId);
    if (it == m_pendingDisplayReplies.constEnd())
        return;
    const PendingDisplayReply pending = it.value();
    m_pendingDisplayReplies.erase(it);
    if (!pending.connection.isConnected() ||
        !pending.connection.send(
            pending.request.createReply(compactJson(result)))) {
        qWarning() << "DBusInterface: failed to send display operation reply"
                   << operationId
                   << pending.connection.lastError().message();
    }
}

QString DBusInterface::beginDisplayOperation(
    quint64 operationId)
{
    if (operationId == 0) {
        return compactJson(QJsonObject{
            {QStringLiteral("outcome"),
             QStringLiteral("rejected")},
            {QStringLiteral("error"),
             QStringLiteral("display operation could not be queued")}});
    }
    if (calledFromDBus()) {
        const QDBusContext &context = dbusContext();
        const QDBusConnection connection = context.connection();
        const QDBusMessage request = context.message();
        if (!connection.isConnected() ||
            request.type() != QDBusMessage::MethodCallMessage) {
            qWarning() << "DBusInterface: incomplete D-Bus context for"
                       << "display operation" << operationId;
            return compactJson(QJsonObject{
                {QStringLiteral("outcome"),
                 QStringLiteral("unknown")},
                {QStringLiteral("error"),
                 QStringLiteral("display D-Bus context unavailable")},
                {QStringLiteral("retryable"), true}});
        }
        if (request.isReplyRequired()) {
            request.setDelayedReply(true);
            m_pendingDisplayReplies.insert(
                operationId, PendingDisplayReply(connection, request));
        }
        return QString();
    }
    return compactJson(QJsonObject{
        {QStringLiteral("outcome"), QStringLiteral("unknown")},
        {QStringLiteral("operation_id"),
         static_cast<double>(operationId)},
        {QStringLiteral("state"),
         m_displayController->state()},
        {QStringLiteral("error"),
         QStringLiteral("display operation pending")},
        {QStringLiteral("retryable"), true}});
}

QString DBusInterface::compactJson(
    const QJsonObject &object) const
{
    return QString::fromUtf8(
        QJsonDocument(object).toJson(QJsonDocument::Compact));
}

QString DBusInterface::requestCaller() const
{
    if (calledFromDBus())
        return dbusContext().message().service();
    return QStringLiteral("local-direct");
}

const QDBusContext &DBusInterface::dbusContext() const
{
    return m_profileManager->dbusContext();
}

bool DBusInterface::calledFromDBus() const
{
    return m_profileManager &&
        m_profileManager->dbusContext().calledFromDBus();
}

// ─── Charge limit ───────────────────────────────────────────────────────────

bool DBusInterface::GetChargeLimitEnabled()
{
    return m_batteryMonitor ? m_batteryMonitor->chargeLimitEnabled() : false;
}

int DBusInterface::GetChargeLimitPercent()
{
    return m_batteryMonitor ? m_batteryMonitor->chargeLimitPercent() : 90;
}

bool DBusInterface::SetChargeLimitEnabled(bool enabled)
{
    if (m_lifecycleController)
        m_lifecycleController->setDemand(
            QStringLiteral("settings"), true, 30);
    if (!m_batteryMonitor) return false;
    m_batteryMonitor->setChargeLimitEnabled(enabled);
    return true;
}

bool DBusInterface::SetChargeLimitPercent(int percent)
{
    if (m_lifecycleController)
        m_lifecycleController->setDemand(
            QStringLiteral("settings"), true, 30);
    if (!m_batteryMonitor) return false;
    if (percent < 50 || percent > 100) return false;
    m_batteryMonitor->setChargeLimitPercent(percent);
    return true;
}

// ═══ Health monitoring ═══

QString DBusInterface::GetHealthSettings()
{
    if (!m_healthMonitor) return QStringLiteral("{}");
    QJsonDocument doc(m_healthMonitor->settings().toJson());
    return QString::fromUtf8(doc.toJson(QJsonDocument::Compact));
}

bool DBusInterface::SetHealthSettings(const QString &settingsJson)
{
    if (!m_healthMonitor) return false;
    HealthSettings settings = m_healthMonitor->settings();
    QString fault;
    if (!HealthSettings::parseJson(settingsJson.toUtf8(), settings, fault)) {
        qWarning() << "SetHealthSettings:" << fault;
        return false;
    }
    if (m_lifecycleController)
        m_lifecycleController->setDemand(
            QStringLiteral("settings"), true, 30);
    return m_healthMonitor->setSettings(settings);
}

QString DBusInterface::GetHealthData(const QString &metric, qint64 fromTs, qint64 toTs)
{
    if (!m_healthStore) return QStringLiteral("[]");

    // Open DB for reading, query, close
    bool wasOpen = m_healthStore->isOpen();
    if (!wasOpen) m_healthStore->open();

    QJsonArray data = m_healthStore->querySamples(metric, fromTs, toTs);

    if (!wasOpen) m_healthStore->close();

    QJsonDocument doc(data);
    return QString::fromUtf8(doc.toJson(QJsonDocument::Compact));
}

QString DBusInterface::GetHealthDataAggregated(const QString &metric, qint64 fromTs,
                                               qint64 toTs, int bucketMinutes)
{
    if (!m_healthStore) return QStringLiteral("[]");
    if (bucketMinutes < 1) bucketMinutes = 60;

    bool wasOpen = m_healthStore->isOpen();
    if (!wasOpen) m_healthStore->open();

    QJsonArray data = m_healthStore->queryAggregated(metric, fromTs, toTs, bucketMinutes);

    if (!wasOpen) m_healthStore->close();

    QJsonDocument doc(data);
    return QString::fromUtf8(doc.toJson(QJsonDocument::Compact));
}

QString DBusInterface::GetHealthLatest(const QString &metric, int count)
{
    if (!m_healthStore) return QStringLiteral("[]");
    if (count < 1) count = 1;
    if (count > 100) count = 100;

    bool wasOpen = m_healthStore->isOpen();
    if (!wasOpen) m_healthStore->open();

    QJsonArray data = m_healthStore->queryLatest(metric, count);

    if (!wasOpen) m_healthStore->close();

    QJsonDocument doc(data);
    return QString::fromUtf8(doc.toJson(QJsonDocument::Compact));
}

QString DBusInterface::GetHealthSummary()
{
    // The MCU history is pulled asynchronously (rate limited); the summary
    // below is what is stored now and HealthDataUpdated follows the import.
    if (m_mcuSync)
        m_mcuSync->requestSync(QStringLiteral("summary"));

    if (!m_healthStore) {
        return compactJson(QJsonObject{
            {QStringLiteral("version"), 1},
            {QStringLiteral("available"), false},
            {QStringLiteral("error"),
             QStringLiteral("health store unavailable")}});
    }

    const bool wasOpen = m_healthStore->isOpen();
    if (!wasOpen && !m_healthStore->open()) {
        return compactJson(QJsonObject{
            {QStringLiteral("version"), 1},
            {QStringLiteral("available"), false},
            {QStringLiteral("error"),
             QStringLiteral("health store unavailable")}});
    }

    const qint64 generatedAtMs =
        QDateTime::currentMSecsSinceEpoch();
    const QDate today = QDate::currentDate();
    const qint64 fromTs =
        QDateTime(today, QTime(0, 0)).toMSecsSinceEpoch();
    const qint64 toTs =
        QDateTime(today.addDays(1), QTime(0, 0))
            .toMSecsSinceEpoch();
    QJsonObject result = m_healthStore->dailyHealthSummary(
        fromTs, toTs, generatedAtMs);
    result[QStringLiteral("day")] =
        today.toString(Qt::ISODate);

    if (m_healthMonitor) {
        const QJsonObject health =
            m_healthMonitor->diagnostics();
        QJsonObject activity =
            result.value(QStringLiteral("activity"))
                .toObject();
        activity[QStringLiteral("state")] =
            health.value(
                QStringLiteral("activity_state"))
                .toString(QStringLiteral("unknown"));
        activity[QStringLiteral("confidence")] =
            health.value(
                QStringLiteral("activity_confidence"))
                .toDouble(0.0);
        activity[QStringLiteral("adaptive_hr_active")] =
            health.value(
                QStringLiteral("adaptive_hr_active"))
                .toBool(false);
        activity[QStringLiteral("burst_active")] =
            health.value(
                QStringLiteral("activity_burst_active"))
                .toBool(false);
        activity[QStringLiteral("fault")] =
            health.value(
                QStringLiteral("activity_fault"))
                .toString();
        result[QStringLiteral("activity")] = activity;
    }

    if (!wasOpen)
        m_healthStore->close();
    return compactJson(result);
}
