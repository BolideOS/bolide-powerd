#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusError>
#include <QDir>
#include <QProcess>
#include <QDateTime>
#include <QDebug>
#include <QTimer>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <glob.h>
#include <linux/input.h>
#include <memory>
#include <sys/ioctl.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>
#include "profilemanager.h"
#include "dbusinterface.h"
#include "batterymonitor.h"
#include "sensorcontroller.h"
#include "sensorcontrollerrouter.h"
#include "sensorleasemanager.h"
#include "audioleasemanager.h"
#include "wakeleasemanager.h"
#include "subsystemcontroller.h"
#include "subsystempolicy.h"
#include "radiocontroller.h"
#include "radiosyncscheduler.h"
#include "bandcontroller.h"
#include "systemcontroller.h"
#include "automationengine.h"
#include "healthstore.h"
#include "healthmonitor.h"
#include "bandstepsimport.h"
#include "mcuhistorysync.h"
#include "heartratestrap.h"
#include "workoutcontroller.h"
#include "userlifecyclecontroller.h"
#include "phonehealth.h"
#include "buscaller.h"
#include "bluetoothactivity.h"
#include "pairingwindow.h"
#include "phonesearch.h"
#include "phonesync.h"
#include "clocksettingswatcher.h"
#include "displaybrightness.h"
#include "mcecompatibilitybridge.h"
#include "renderdisplaybackend.h"
#include "displaycontroller.h"
#include "unixsignalnotifier.h"
#include "physicalinputreader.h"
#include "buttonactions.h"
#include "monotonic.h"
#include "kernelwakelock.h"
#include "common.h"

namespace {

bool eventTypesContain(const unsigned char *types, int type)
{
    return types[type / 8] & (1U << (type % 8));
}

std::vector<int> assignableKeys(int fd)
{
    std::vector<int> result;
    unsigned char keys[(KEY_MAX + 8) / 8] = {};
    if (::ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keys)), keys) < 0)
        return result;
    for (int code = 0; code <= KEY_MAX; ++code) {
        if (eventTypesContain(keys, code) && ButtonActions::assignable(code))
            result.push_back(code);
    }
    return result;
}

void holdForPhysicalInput()
{
    QString error;
    if (!KernelWakeLock::acquire(
            QStringLiteral("/sys/power"),
            QByteArrayLiteral("bolide_native_input"), 2000, &error))
        qWarning() << "Physical input suspend hold failed:" << error;
}

std::vector<PhysicalWakeInput> openPhysicalWakeInputs()
{
    std::vector<PhysicalWakeInput> result;
    glob_t matches = {};
    if (glob("/dev/input/event*", 0, nullptr, &matches) != 0) {
        qWarning() << "Cannot enumerate physical wake inputs";
        globfree(&matches);
        return result;
    }

    for (size_t i = 0; i < matches.gl_pathc; ++i) {
        const char *path = matches.gl_pathv[i];
        int fd = ::open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            fd = ::open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) {
            qWarning() << "Cannot open physical wake input" << path
                       << strerror(errno);
            continue;
        }

        unsigned char types[(EV_MAX + 7) / 8] = {};
        if (::ioctl(fd, EVIOCGBIT(0, sizeof(types)), types) < 0) {
            qWarning() << "Cannot query physical wake input" << path
                       << strerror(errno);
            ::close(fd);
            continue;
        }
        const bool keyDevice = eventTypesContain(types, EV_KEY);
        const bool pointerDevice =
            eventTypesContain(types, EV_REL) ||
            eventTypesContain(types, EV_ABS);
        if (!keyDevice) {
            ::close(fd);
            continue;
        }

        char name[160] = {};
        if (::ioctl(fd, EVIOCGNAME(sizeof(name)), name) >= 0)
            qInfo() << "Monitoring physical wake input" << path << name;
        else
            qInfo() << "Monitoring physical wake input" << path;
        int clockId = CLOCK_MONOTONIC;
        const bool monotonicTimestamp =
            ::ioctl(fd, EVIOCSCLOCKID, &clockId) == 0;
        if (!monotonicTimestamp) {
            qWarning() << "Physical wake input uses read-time timestamps"
                       << path << strerror(errno);
        }
        result.push_back({fd, monotonicTimestamp, !pointerDevice});
        if (pointerDevice) {
            // Readers only see ABS_MT_SLOT when it changes, so start from
            // the device's current slot.
            input_absinfo slot = {};
            if (::ioctl(fd, EVIOCGABS(ABS_MT_SLOT), &slot) == 0)
                result.back().mtSlot = slot.value;
        } else {
            result.back().assignableKeys = assignableKeys(fd);
        }
    }
    globfree(&matches);
    return result;
}

} // namespace

int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("bolide-powerd"));
    app.setApplicationVersion(QStringLiteral("0.1.0"));
    
    UnixSignalNotifier unixSignals(&app);
    if (!unixSignals.valid()) {
        qCritical().noquote()
            << "Failed to initialize shutdown signals:"
            << unixSignals.error();
        return 1;
    }
    QObject::connect(
        &unixSignals, &UnixSignalNotifier::shutdownRequested,
        &app, &QCoreApplication::quit);

    // Config directory: /home/ceres/.config/bolide-powerd/
    // Use HOME env, fallback to /home/ceres
    QString home = qEnvironmentVariable("HOME");
    if (home.isEmpty()) {
        home = QStringLiteral("/home/ceres");
    }
    QString configDir = home + QLatin1Char('/') + QLatin1String(POWERD_CONFIG_DIR);

    // Ensure config dir exists
    QDir dir;
    if (!dir.mkpath(configDir)) {
        qWarning() << "Failed to create config directory:" << configDir;
    }

    // Core components
    ProfileManager profileManager(configDir);
    if (!profileManager.loadProfiles()) {
        qWarning() << "Failed to load profiles, using defaults";
    }

    // Battery monitor
    BatteryMonitor batteryMonitor(configDir);
    batteryMonitor.start();
    if (qEnvironmentVariable("BOLIDE_POWERD_CHARGER_OBSERVER") != QLatin1String("0"))
        batteryMonitor.startChargerObserver();
    qInfo() << "Battery monitor started, level:" << batteryMonitor.level()
            << "% charging:" << batteryMonitor.charging();

    QString activeProfileId = profileManager.activeProfileId();
    PowerProfile activeProfile = profileManager.profile(activeProfileId);
    SubsystemController subsystems(&app);
    QObject::connect(
        &unixSignals, &UnixSignalNotifier::shutdownRequested,
        &subsystems, &SubsystemController::requestShutdown);

    // SensorFW discovery happens only after the required sensor bundle is
    // verified active. Without a bundle, the router remains explicitly
    // backend_not_ready rather than falling permanently back to Sysfs.
    SensorControllerRouter sensorRouter(&subsystems, &app);
    SensorController *sensorController = &sensorRouter;
    SensorLeaseManager sensorLeases(sensorController);
    sensorLeases.setSubsystemController(&subsystems);
    AudioLeaseManager audioLeases(&subsystems, &app);
    WakeLeaseManager wakeLeases(&app);

    RadioController radioController(&subsystems, &app);
    radioController.setAirplaneStatePath(
        configDir + QLatin1String("/airplane-mode"));
    qInfo() << "Radio controller initialized, BLE available:" << radioController.isBleAvailable()
            << "WiFi available:" << radioController.isWifiAvailable();

    std::unique_ptr<RendererDisplayBackend> nativeDisplayCandidate;
    if (qEnvironmentVariableIntValue("BOLIDE_NATIVE_DISPLAY") == 1)
        nativeDisplayCandidate = RendererDisplayBackend::prepareBeluga();
    RendererDisplayBackend *nativeDisplayBackend =
        nativeDisplayCandidate.get();
    auto displayBackend =
        selectDisplayBackend(std::move(nativeDisplayCandidate));
    DisplayController displayController(
        displayBackend.get(), &subsystems, &batteryMonitor, &app);
    displayController.setInactivityTimeoutStatePath(
        configDir + QLatin1String("/display-timeout.conf"));
    displayController.setWakeGestureStatePath(
        configDir + QLatin1String("/wake-gestures.conf"));
    subsystems.setTouchOwnedByDisplay(nativeDisplayBackend != nullptr);
    SystemController systemController(&app);
    qInfo() << "System controller initialized, systemd available:"
            << systemController.isSystemdAvailable();

    // Health monitoring
    QString healthDbPath = configDir + QLatin1String("/health.db");
    HealthStore healthStore(healthDbPath);
    HealthMonitor healthMonitor(&healthStore, sensorController, &sensorLeases, configDir);
    WorkoutController workoutController(
        &profileManager, &subsystems, sensorController, &sensorLeases,
        &healthMonitor, &healthStore);
    UserLifecycleController userLifecycle;
    ButtonActions buttonActions(configDir + QLatin1String("/buttons.json"));

    // Automation engine
    AutomationEngine automationEngine(&profileManager, &batteryMonitor);

    // Connect automation engine profile switch to setActiveProfile
    QObject::connect(&automationEngine, &AutomationEngine::profileSwitchRequested,
                     &automationEngine,
                     [&](const QString &profileId, const QString &reason) {
        qInfo() << "Automation switching to profile:" << profileId << "reason:" << reason;
        const QString previousProfileId = profileManager.activeProfileId();
        const PowerProfile nextProfile = profileManager.profile(profileId);
        if (nextProfile.id.isEmpty() ||
            !subsystems.requestRequirements(
                QStringLiteral("profile"),
                profileSubsystemRequirements(nextProfile),
                QStringLiteral("automation profile ") + profileId)) {
            if (!nextProfile.id.isEmpty()) {
                subsystems.cancelPendingRequirements(
                    QStringLiteral("profile"),
                    QStringLiteral("automation switch rejected"));
            }
            qWarning() << "Automation subsystem transaction failed for" << profileId;
            return;
        }
        if (!profileManager.setActiveProfile(profileId)) {
            subsystems.requestRequirements(
                QStringLiteral("profile"),
                profileSubsystemRequirements(
                    profileManager.profile(previousProfileId)),
                QStringLiteral("automation rollback"));
            return;
        }
        profileManager.saveProfiles();
    });

    // Let radio controller know about sleep mode changes
    QObject::connect(&automationEngine, &AutomationEngine::sleepModeChanged,
                     &radioController, &RadioController::setSleepMode);

    QObject::connect(&workoutController,
                     &WorkoutController::workoutActiveChanged,
                     &automationEngine,
                     [&](bool active, const QString &workoutType) {
        automationEngine.setExternalWorkoutState(active, workoutType);
        batteryMonitor.setWorkoutActive(active);
        userLifecycle.setDemand(
            QStringLiteral("workout"), active);
    });

    auto applyProfileConfiguration =
        [&](const PowerProfile &profile, const QString &reason,
            bool applySubsystemRequirements = true) {
        if (profile.id.isEmpty()) {
            qWarning() << "Cannot apply an invalid profile for" << reason;
            return false;
        }
        if (applySubsystemRequirements &&
            !subsystems.requestRequirements(
                QStringLiteral("profile"),
                profileSubsystemRequirements(profile),
                reason)) {
            qWarning() << "Profile subsystem transaction failed for"
                       << profile.id;
            return false;
        }

        healthMonitor.setProfilePolicy(
            profile.sampling.heart_rate.mode != ProfileSamplingMode::Off,
            profile.sampling.step_counter.mode != ProfileSamplingMode::Off);
        healthMonitor.onProfileChanged(profile.sensors);
        if (!radioController.applyConfig(profile.radios)) {
            qWarning() << "Failed to apply radio config for profile"
                       << profile.name;
        } else {
            qInfo() << "Applied radio config for profile" << profile.name;
        }
        displayController.applyProfilePolicy(
            profile.system, profile.id);
        if (!systemController.applyConfig(profile.system)) {
            qWarning() << "Failed to apply system config for profile"
                       << profile.name;
        } else {
            qInfo() << "Applied system config for profile" << profile.name;
        }
        if (!systemController.applyCpuConfig(profile.cpu)) {
            qWarning() << "Failed to apply CPU config for profile"
                       << profile.name;
        } else {
            qInfo() << "Applied CPU config for profile" << profile.name;
        }
        if (!systemController.applyProcessConfig(profile.processes)) {
            qWarning() << "Failed to apply process config for profile"
                       << profile.name;
        } else {
            qInfo() << "Applied process config for profile" << profile.name;
        }
        batteryMonitor.setActiveProfile(profile.id);
        return true;
    };

    QObject::connect(&profileManager, &ProfileManager::activeProfileChanged,
                     &userLifecycle,
                     [&](const QString &id, const QString &name) {
        qInfo() << "Active profile changed to:" << name << "(" << id << ")";
        userLifecycle.setActiveProfile(id);
        applyProfileConfiguration(
            profileManager.profile(id), QStringLiteral("profile ") + id);
    });

    QObject::connect(&profileManager, &ProfileManager::profilesChanged,
                     &userLifecycle,
                     [&]() {
        const PowerProfile active = profileManager.activeProfile();
        applyProfileConfiguration(
            active, QStringLiteral("active profile updated"));
    });

    // Connect controller error signals
    QObject::connect(sensorController, &SensorController::sensorError,
                     [](const QString &sensor, const QString &error) {
        qWarning() << "Sensor error:" << sensor << "-" << error;
    });

    QObject::connect(&radioController, &RadioController::radioError,
                     [](const QString &radio, const QString &error) {
        qWarning() << "Radio error:" << radio << "-" << error;
    });

    QObject::connect(&systemController, &SystemController::systemError,
                     [](const QString &component, const QString &error) {
        qWarning() << "System error:" << component << "-" << error;
    });

    QObject::connect(
        &displayController, &DisplayController::displayStateChanged,
        &systemController, &SystemController::onDisplayStateChanged);
    // On the single online core a wake takes over a second; boost before
    // the renderer works, not after its first frame.
    QObject::connect(
        &displayController, &DisplayController::displayOnRequested,
        &systemController, &SystemController::triggerScreenBoost);
    QObject::connect(
        &workoutController, &WorkoutController::starting,
        &systemController, [&]() {
        systemController.requestInteractionBoost(5000);
    });
    QObject::connect(
        &displayController, &DisplayController::displayStateChanged,
        &batteryMonitor, &BatteryMonitor::onDisplayStateChanged);
    QObject::connect(
        &displayController, &DisplayController::displayStateChanged,
        &healthMonitor, &HealthMonitor::onDisplayStateChanged);
    auto applyLifecycleDisplayState = [&](const QString &state) {
        const bool reassertOff =
            state.trimmed().toLower() != QLatin1String("off") &&
            userLifecycle.reassertDisplayOffForWeekStop();
        userLifecycle.setDisplayState(state);
        if (reassertOff)
            displayController.requestDisplayState(false);
    };
    QObject::connect(
        &displayController, &DisplayController::displayStateChanged,
        &userLifecycle, applyLifecycleDisplayState);
    QObject::connect(
        &displayController, &DisplayController::displayKnownChanged,
        &userLifecycle,
        [&](bool known) {
            if (known) {
                applyLifecycleDisplayState(displayController.displayState());
            }
        });
    QObject::connect(
        &displayController, &DisplayController::stateChanged,
        &userLifecycle,
        [&](const QJsonObject &state) {
        userLifecycle.setDisplayInputDemand(
            state.value(QStringLiteral("interactive_display_demand")).toBool());
    });
    displayController.start();

    // When health monitor changes effective sensor config, re-apply it
    QObject::connect(&healthMonitor, &HealthMonitor::effectiveSensorConfigChanged,
                     &sensorLeases,
                     [&sensorLeases](const SensorConfig &effective) {
        sensorLeases.applyProfileConfig(effective);
    });

    QObject::connect(&healthMonitor, &HealthMonitor::settingsChanged,
                     &subsystems,
                     [&](const HealthSettings &settings) {
        if (!subsystems.requestRequirements(
                QStringLiteral("health"),
                healthSubsystemRequirements(settings),
                QStringLiteral("health settings"))) {
            qWarning() << "Failed to apply subsystem requirements for"
                       << "updated health settings";
        }
    });
    auto updateLifecycleSubsystemDemands = [&]() {
        const bool bluetooth = radioController.bleNeedsSession();
        const bool wifi =
            subsystems.isActive(QStringLiteral("wifi"));
        const bool modem =
            subsystems.isActive(QStringLiteral("modem"));
        userLifecycle.setDemand(QStringLiteral("audio"),
            subsystems.isActive(QStringLiteral("audio")));
        userLifecycle.setDemand(
            QStringLiteral("communication"),
            bluetooth || wifi || modem);
        userLifecycle.setDemand(QStringLiteral("pairing"), bluetooth);
    };
    QObject::connect(
        &subsystems, &SubsystemController::subsystemStateChanged,
        &userLifecycle,
        [&](const QString &subsystem, const QString &,
            const QString &) {
        if (subsystem == QLatin1String("audio") ||
            subsystem == QLatin1String("bluetooth") ||
            subsystem == QLatin1String("wifi")) {
            updateLifecycleSubsystemDemands();
        }
    });
    QObject::connect(
        &subsystems, &SubsystemController::transitionStateChanged,
        &userLifecycle,
        [&](bool, const QString &) {
        updateLifecycleSubsystemDemands();
    });

    // Publish a truthful startup state before the asynchronous subsystem
    // reconciliation begins. D-Bus callers see initialized=false and
    // transitioning=true instead of timing out behind systemctl work.
    workoutController.expectRecovery();
    bool workoutRecoveryAttempted = false;
    QObject::connect(
        &subsystems, &SubsystemController::initializationComplete,
        &workoutController,
        [&](bool success) {
        if (!success || workoutRecoveryAttempted)
            return;
        workoutRecoveryAttempted = true;
        workoutController.recover(
            QDateTime::currentMSecsSinceEpoch());
    });
    if (!activeProfile.id.isEmpty()) {
        healthMonitor.setProfilePolicy(
            activeProfile.sampling.heart_rate.mode !=
                ProfileSamplingMode::Off,
            activeProfile.sampling.step_counter.mode !=
                ProfileSamplingMode::Off);
        subsystems.requestRequirements(
            QStringLiteral("profile"),
            profileSubsystemRequirements(activeProfile),
            QStringLiteral("initial profile"));
    }
    subsystems.requestRequirements(
        QStringLiteral("health"),
        healthSubsystemRequirements(healthMonitor.effectiveSettings()),
        QStringLiteral("background health"));
    auto applyTiltToWake = [&]() {
        const bool tilt = displayController.wakeGestureEnabled(
            DisplayController::WakeGesture::Tilt);
        subsystems.requestRequirements(
            QStringLiteral("wake-gesture"),
            tilt ? QSet<QString>{QStringLiteral("sensors")}
                 : QSet<QString>(),
            QStringLiteral("tilt to wake"));
        sensorRouter.setWristTilt(tilt);
    };
    QObject::connect(
        &displayController, &DisplayController::wakeGesturesChanged,
        &sensorRouter, applyTiltToWake);
    // Does nothing while the sensor runs, and restarts one that was lost.
    QObject::connect(
        &displayController, &DisplayController::displayStateChanged,
        &sensorRouter, [&](const QString &state) {
        if (state == QLatin1String("off") &&
            displayController.wakeGestureEnabled(
                DisplayController::WakeGesture::Tilt))
            sensorRouter.setWristTilt(true);
    });
    if (displayController.wakeGestureEnabled(
            DisplayController::WakeGesture::Tilt))
        applyTiltToWake();

    QDBusConnection bus = QDBusConnection::systemBus();
    if (!bus.isConnected()) {
        qCritical() << "Cannot connect to system D-Bus:" << bus.lastError().message();
        return 1;
    }
    audioLeases.setBusConnection(bus);
    audioLeases.setWakeLockDirectory(QStringLiteral("/sys/power"));
    // Backstop for clients that keep renewing a lease nobody is using.
    audioLeases.setActivityHelper(
        QStringLiteral("/usr/libexec/bolide-audio-activity"));
    wakeLeases.setBusConnection(bus);
    wakeLeases.setWakeLockDirectory(QStringLiteral("/sys/power"));
    workoutController.setWakeLockDirectory(QStringLiteral("/sys/power"));

    // bolide-syncd runs for the length of a sync with the phone.
    PhoneSync phoneSync(&radioController, &subsystems,
                        configDir + QLatin1String("/phone-sync.json"), &app);
    // "--wait" keeps systemctl until the service has ended, so a service that
    // cannot start or crashes is noticed at once.
    const auto systemctl = [&app](const QStringList &arguments,
                                  std::function<void()> ended) {
        auto *process = new QProcess(&app);
        QObject::connect(process, &QProcess::stateChanged, process,
                         [process, ended](QProcess::ProcessState state) {
            if (state != QProcess::NotRunning)
                return;
            process->deleteLater();
            if (ended)
                ended();
        });
        process->start(QStringLiteral("/bin/systemctl"), arguments);
    };
    const QString syncUnit = QStringLiteral("bolide-syncd.service");
    PairingWindow pairing(QDBusConnection::systemBus());
    PhoneSearch phoneSearch(
        QStringLiteral("/sys/kernel/debug/bluetooth/hci0"));
    phoneSearch.setWakeLockDirectory(QStringLiteral("/sys/power"));
    phoneSync.setService({
        [systemctl, syncUnit](std::function<void()> ended) {
            systemctl({QStringLiteral("start"), QStringLiteral("--wait"),
                       syncUnit}, std::move(ended));
        },
        [systemctl, syncUnit] {
            systemctl({QStringLiteral("stop"), QStringLiteral("--no-block"),
                       syncUnit}, nullptr);
        },
        [&pairing](int seconds, std::function<void()> failed) {
            pairing.open(seconds, std::move(failed));
        },
        [&pairing] { pairing.close(); },
        [&phoneSearch](bool often, int limitMs) {
            if (often)
                phoneSearch.setFast(limitMs);
            else
                phoneSearch.setSlow();
        },
        [&phoneSearch](bool may) { phoneSearch.setPhoneMayBeFast(may); }});
    const auto bluetoothActivity =
        [&app, &audioLeases, home](RadioIdleWatch::Report report) {
        if (audioLeases.leaseCount() > 0)
            report(HelperProbe::Activity::Active);
        else
            probeBluetooth(
                &app, QStringLiteral("/usr/libexec/bolide-bluetooth-activity"),
                home + QStringLiteral("/.local/share/bolide-syncd/state.json"),
                std::move(report));
    };
    phoneSync.setProbe(bluetoothActivity);
    phoneSync.setWakeLockDirectory(QStringLiteral("/sys/power"));
    // The idle watch takes over whatever the sync leaves on.
    QObject::connect(&phoneSync, &PhoneSync::finished, &radioController,
                     [&radioController] {
        radioController.bleIdle().activityMayHaveChanged();
    });
    // Either kind of sync keeps the user's session up: notifications go to it.
    bool radioSyncWindow = false;
    const auto updateSyncDemand = [&] {
        userLifecycle.setDemand(QStringLiteral("sync"),
                                radioSyncWindow || phoneSync.active());
    };
    QObject::connect(&radioController, &RadioController::syncWindowChanged,
                     &userLifecycle, [&](bool active) {
        radioSyncWindow = active;
        updateSyncDemand();
    });
    QObject::connect(&phoneSync, &PhoneSync::changed, &userLifecycle, [&] {
        updateSyncDemand();
        updateLifecycleSubsystemDemands();
    });
    PhoneHealth phoneHealth(&healthStore);

    // A radio the user switched on does not stay on for good: with nothing
    // connected or scanning (and, for Bluetooth, no audio lease) it goes off
    // again.
    radioController.bleIdle().setBusyGuard(
        [&audioLeases, &phoneSync] {
        return audioLeases.leaseCount() > 0 || phoneSync.active();
    });
    radioController.bleIdle().setWakeLockDirectory(
        QStringLiteral("/sys/power"));
    // Two minutes, as when it is idle. A strap or a workout holds it in any case.
    radioController.bleIdle().setMostUnclear(8);
    radioController.bleIdle().setProbe(bluetoothActivity);
    radioController.wifiIdle().setWakeLockDirectory(
        QStringLiteral("/sys/power"));
    radioController.wifiIdle().setHelper(
        QStringLiteral("/usr/libexec/bolide-wifi-activity"));
    // The speaker drops its link a little after the sound ends.
    QObject::connect(&audioLeases, &AudioLeaseManager::leasesChanged,
                     &radioController, [&audioLeases, &radioController] {
        if (audioLeases.leaseCount() == 0)
            radioController.bleIdle().activityMayHaveChanged();
    });

    // Bluetooth or Wi-Fi comes on at the times the user scheduled, so the
    // watch can sync. It goes off when the phone sync is done or, for Wi-Fi,
    // through the idle shutdown above.
    RadioSyncScheduler radioSync(
        configDir + QLatin1String("/radio-sync.json"), &app);
    radioSync.setStarter([&radioController, &phoneSync](const QString &radio) {
        return radio == QLatin1String("bluetooth")
            ? phoneSync.request(QStringLiteral("scheduled"))
            : radioController.startScheduledSync(radio);
    });
    radioSync.setInstantAllowed();
    radioSync.start();
    const auto updateLive = [&radioSync, &phoneSync] {
        phoneSync.setLive(
            radioSync.schedule(QStringLiteral("bluetooth")).intervalMinutes ==
            RadioSyncScheduler::INSTANT);
    };
    QObject::connect(&radioSync, &RadioSyncScheduler::scheduleChanged,
                     &phoneSync, updateLive);

    // The reverse of the above: Bluetooth or Wi-Fi goes off at the chosen
    // time (for example overnight), the same way the sync schedule nudges a
    // radio on. It is a one-shot nudge, not a lock: the user, a profile or
    // the sync schedule above can still switch the radio back on inside the
    // window, same as the idle shutdown can undo a scheduled sync.
    RadioSyncScheduler radioOffSchedule(
        configDir + QLatin1String("/radio-off-schedule.json"), &app);
    radioOffSchedule.setStarter([&radioController](const QString &radio) {
        if (radioController.airplaneMode())
            return QStringLiteral("airplane");
        const bool ble = radio == QLatin1String("bluetooth");
        const bool alreadyOff =
            ble ? !radioController.bleRequested()
                : !radioController.wifiRequested();
        const bool ok = ble ? radioController.setBleState(false)
                            : radioController.setWifiState(false);
        if (!ok)
            return QStringLiteral("failed");
        return alreadyOff ? QStringLiteral("already_off")
                          : QStringLiteral("started");
    });
    radioOffSchedule.start();

    // Bedtime Power Saver: inside the user's bedtime window, once the watch
    // has been idle, the root helper powers the AP off until an RTC alarm.
    // It only listens to events the daemon already has (queued, so display
    // wake and off do no extra work) and arms nothing while it is disabled.
    TimedAlarmWatcher bandAlarms(QDBusConnection::systemBus(), &app);
    BandController band(
        BandController::Paths{configDir + QLatin1String("/band-schedule.json")},
        &app);
    BandController::Probes bandProbes;
    bandProbes.displayOn = [&displayController] {
        return displayController.displayState() != QLatin1String("off");
    };
    bandProbes.leaseActive = [&userLifecycle, &displayController] {
        // A lit screen is vetoed as display_on, and is where the user asks for
        // BAND from: its UI demand is not also an activity. "settings" only
        // bridges a profile write.
        QStringList ignored{QStringLiteral("settings")};
        if (displayController.displayState() != QLatin1String("off"))
            ignored << QStringLiteral("ui");
        return userLifecycle.nonAlarmLeaseActive(ignored);
    };
    bandProbes.chargerPresent = [&batteryMonitor] {
        return batteryMonitor.chargerConnected();
    };
    bandProbes.batteryPercent = [&batteryMonitor] {
        return batteryMonitor.level();
    };
    bandProbes.alarm = [&bandAlarms](qint64 nowEpoch) {
        return bandAlarms.info(nowEpoch);
    };
    band.setProbes(bandProbes);
    band.setBlanker([&displayController] {
        displayController.requestDisplayState(false);
    });
    const auto bandChanged = [&band] { band.onEnvironmentChanged(); };
    QObject::connect(&displayController, &DisplayController::displayStateChanged,
                     &band, bandChanged, Qt::QueuedConnection);
    QObject::connect(&displayController, &DisplayController::displayKnownChanged,
                     &band, bandChanged, Qt::QueuedConnection);
    QObject::connect(&userLifecycle, &UserLifecycleController::demandsChanged,
                     &band, bandChanged, Qt::QueuedConnection);
    QObject::connect(&batteryMonitor, &BatteryMonitor::levelChanged,
                     &band, bandChanged, Qt::QueuedConnection);
    QObject::connect(&batteryMonitor, &BatteryMonitor::chargerConnectedChanged,
                     &band, bandChanged, Qt::QueuedConnection);
    QObject::connect(&bandAlarms, &TimedAlarmWatcher::changed,
                     &band, bandChanged, Qt::QueuedConnection);
    bandAlarms.start();
    band.start();
    const auto updateYield = [&] {
        phoneSync.setYield(
            band.state() == BandController::State::Entering
                ? QStringLiteral("band")
            : !batteryMonitor.chargerConnected() && batteryMonitor.level() >= 0 &&
                    batteryMonitor.level() <
                        healthMonitor.settings().activity.lowBatteryPercent
                ? QStringLiteral("low_battery") : QString());
    };
    QObject::connect(&band, &BandController::changed, &phoneSync, updateYield);
    QObject::connect(&batteryMonitor, &BatteryMonitor::levelChanged,
                     &phoneSync, updateYield);
    QObject::connect(&batteryMonitor, &BatteryMonitor::chargerConnectedChanged,
                     &phoneSync, updateYield);
    QObject::connect(&displayController, &DisplayController::displayStateChanged,
                     &phoneSync, [&phoneSync](const QString &state) {
        if (state == QLatin1String("on"))
            phoneSync.wake();
    });

    // The alarms above notice a new time by themselves, but not a new zone.
    ClockSettingsWatcher clockSettings(bus);
    QObject::connect(&clockSettings, &ClockSettingsWatcher::changed,
                     &radioSync, &RadioSyncScheduler::reschedule);
    QObject::connect(&clockSettings, &ClockSettingsWatcher::changed,
                     &radioOffSchedule, &RadioSyncScheduler::reschedule);
    QObject::connect(&clockSettings, &ClockSettingsWatcher::changed,
                     &band, bandChanged);

    DBusInterface dbusIface(&profileManager, &batteryMonitor, &healthMonitor,
                            &healthStore, &sensorLeases, &subsystems,
                            &workoutController, &userLifecycle,
                            &displayController, &systemController,
                            &audioLeases, &wakeLeases, &radioSync,
                            &radioOffSchedule, &band);
    dbusIface.setButtonActions(&buttonActions);
    QObject::connect(&phoneSearch, &PhoneSearch::slowed,
                     &dbusIface, &DBusInterface::PhoneSearchSlowed);
    dbusIface.setPhoneSync(
        &phoneSync, &phoneHealth,
        [bus](const QString &caller) {
            return BusCaller::isUser(bus, caller, "ceres");
        },
        [bus](const QString &caller) {
            return BusCaller::isUnit(
                bus, caller, QStringLiteral("/org/freedesktop/systemd1/unit/"
                                            "bolide_2dsyncd_2eservice"));
        });

    // Relay battery changes to D-Bus signal (must be after dbusIface construction)
    QObject::connect(&batteryMonitor, &BatteryMonitor::significantChange,
                     &dbusIface,
                     [&dbusIface, &healthMonitor](int level, bool charging) {
        qInfo() << "Battery significant change: level=" << level << "% charging=" << charging;
        healthMonitor.setBatteryState(level, charging);
        emit dbusIface.BatteryLevelChanged(level, charging);
    });

    DisplayBrightness displayBrightness;
    std::unique_ptr<MceCompatibilityBridge> mceCompatibility;
    if (nativeDisplayBackend) {
        mceCompatibility = std::make_unique<MceCompatibilityBridge>(
            bus, &displayController, &batteryMonitor, &radioController,
            &app);
        mceCompatibility->setBrightness(&displayBrightness);
        auto *bridge = mceCompatibility.get();
        QObject::connect(
            nativeDisplayBackend,
            &DisplayBackend::availabilityChanged,
            bridge,
            [bridge, &app](bool available) {
                if (available) {
                    if (!bridge->start())
                        QCoreApplication::exit(1);
                } else {
                    bridge->stop();
                }
            });
    }

    if (!bus.registerService(QLatin1String(POWERD_SERVICE))) {
        qCritical() << "Failed to register D-Bus service:" << bus.lastError().message();
        return 1;
    }

    if (nativeDisplayBackend)
        nativeDisplayBackend->start();

    if (!bus.registerObject(QLatin1String(POWERD_PATH), &profileManager,
            QDBusConnection::ExportAdaptors)) {
        qCritical() << "Failed to register D-Bus object:" << bus.lastError().message();
        bus.unregisterService(QLatin1String(POWERD_SERVICE));
        return 1;
    }

    // Apply only non-subsystem controller state here. Bundle transitions are
    // already queued above and finish on worker threads.
    if (!activeProfile.id.isEmpty()) {
        qInfo() << "Applying initial profile:" << activeProfile.name;
        if (!applyProfileConfiguration(
                activeProfile, QStringLiteral("initial profile"), false)) {
            qWarning() << "Initial profile subsystem transaction failed";
        }
        userLifecycle.setActiveProfile(profileManager.activeProfileId());
    }

    updateYield();
    updateLive();

    qInfo() << "bolide-powerd started";
    qInfo() << "Active profile:" << profileManager.activeProfileId();
    qInfo() << "Total profiles:" << profileManager.profiles().size();
    qInfo() << "Battery level:" << batteryMonitor.level() << "%";

    // Start health monitoring
    healthMonitor.setBatteryMonitor(&batteryMonitor);
    healthMonitor.setBatteryState(
        batteryMonitor.level(), batteryMonitor.charging());
    healthMonitor.start();

    // Accounts for the steps of any Power Saver (BAND) window that ended at
    // this boot. Deferred so the wake path is untouched; idempotent. The
    // exit hook records its window 30-50 s after boot, so a second pass
    // catches a window written after the first one ran.
    auto importBandWindows = [&healthStore]() {
        const QString windowLog = qEnvironmentVariable(
            "BOLIDE_BAND_WINDOWS_LOG",
            QStringLiteral("/var/lib/bolide-power-saver/band-windows.log"));
        const auto r = BandStepsImport::importFile(
            healthStore, windowLog, QDateTime::currentSecsSinceEpoch());
        if (r.windows > 0 || r.rejected > 0) {
            qInfo() << "BandStepsImport: windows" << r.windows
                    << "applied" << r.applied
                    << "already" << r.alreadyApplied
                    << "deferred" << r.deferred
                    << "rejected" << r.rejected
                    << "failed" << r.failed;
        }
    };
    QTimer::singleShot(45000, &app, importBandWindows);
    QTimer::singleShot(180000, &app, importBandWindows);

    // Pulls the MCU's own step, heart-rate and sleep history, which covers the
    // time the AP was suspended or off. Held back until the BAND exit hook
    // (which talks to the MCU for 30-50 s after boot) is done, then driven by
    // the display turning on and by health summary requests, rate limited so
    // an idle watch does no extra work.
    McuHistorySync mcuHistory(&healthStore);
    mcuHistory.setEnabled(false);
    // Not while unreadable settings leave what to record unknown: a pull
    // then would skip everything for good.
    mcuHistory.setGate([&band, &healthMonitor] {
        return band.state() != BandController::State::Entering &&
               healthMonitor.settingsReloadFault().isEmpty();
    });
    // The user's saved choice, not the power profile's: the MCU records on
    // its own, and BAND has a heart-rate switch of its own.
    mcuHistory.setKindFilter([&band, &healthMonitor](const QString &kind) {
        const HealthSettings saved = healthMonitor.settings();
        if (kind == QLatin1String("act"))
            return saved.enabled && saved.steps.enabled;
        if (kind == QLatin1String("hr"))
            return (saved.enabled && saved.heartRate.enabled) ||
                   band.policy().heartRate;
        return saved.enabled;
    });
    QObject::connect(&healthMonitor, &HealthMonitor::settingsChanged,
                     &mcuHistory, [&mcuHistory] { mcuHistory.applyKindFilter(); });
    QObject::connect(&band, &BandController::changed, &mcuHistory,
                     [&band, &mcuHistory] {
        if (band.state() == BandController::State::Entering)
            mcuHistory.abort();
    });
    dbusIface.setMcuHistorySync(&mcuHistory);
    const auto newHealthData = [&phoneSync] {
        phoneSync.noteHealthData(false);
    };
    QObject::connect(&healthMonitor, &HealthMonitor::samplesStored,
                     &phoneSync, newHealthData);
    QObject::connect(&mcuHistory, &McuHistorySync::dataImported,
                     &phoneSync, newHealthData);
    QObject::connect(&workoutController,
                     &WorkoutController::workoutActiveChanged, &phoneSync,
                     [&phoneSync](bool active) {
        if (!active)
            phoneSync.noteHealthData(true);
    });

    HeartRateStrap strap(&subsystems,
                         configDir + QStringLiteral("/heart-rate-strap.json"),
                         bus);
    QObject::connect(&strap, &HeartRateStrap::reading,
                     &workoutController, &WorkoutController::addStrapHeartRate);
    const auto updateStrap = [&strap, &workoutController] {
        using Use = WorkoutController::HeartRateUse;
        const Use use = workoutController.continuousHeartRate();
        strap.setWorkout(use == Use::Running ? HeartRateStrap::Workout::Running
                         : use == Use::Paused ? HeartRateStrap::Workout::Paused
                                              : HeartRateStrap::Workout::None);
    };
    QObject::connect(&workoutController,
                     &WorkoutController::workoutStateChanged,
                     &strap, updateStrap);
    updateStrap();
    dbusIface.setHeartRateStrap(&strap);

    QObject::connect(&displayController, &DisplayController::displayStateChanged,
                     &mcuHistory, [&mcuHistory](const QString &state) {
        if (state != QLatin1String("off"))
            mcuHistory.requestSync(QStringLiteral("display"));
    });
    QTimer::singleShot(150000, &app, [&mcuHistory] {
        mcuHistory.setEnabled(true);
        mcuHistory.requestSync(QStringLiteral("boot"));
    });
    // A lifted wrist or a tap lights a dark panel if the user wants that, and
    // never turns a lit one off. Callable from any thread.
    const auto wakeByGesture = [&userLifecycle, &displayController,
                                nativeDisplayBackend](
                                   DisplayController::WakeGesture gesture,
                                   qint64 timestampNs) {
        if (!displayController.wakeGestureEnabled(gesture))
            return;
        holdForPhysicalInput();
        QMetaObject::invokeMethod(
            &userLifecycle,
            [&userLifecycle, &displayController, nativeDisplayBackend,
             gesture, timestampNs]() {
                if (!displayController.handleWakeGesture(
                        gesture, timestampNs, monotonicNanoseconds()))
                    return;
                userLifecycle.notePhysicalWakeInput();
                userLifecycle.handleSystemWake(
                    nativeDisplayBackend && displayController.available());
            },
            Qt::QueuedConnection);
    };
    QObject::connect(
        &sensorRouter, &SensorController::wristTilted, &userLifecycle,
        [wakeByGesture]() {
            wakeByGesture(DisplayController::WakeGesture::Tilt,
                          monotonicNanoseconds());
        });
    // Physical buttons control wake/toggle. Pointer devices extend the current
    // on-screen interaction window, and wake a dark panel with tap to wake.
    MceCompatibilityBridge *mceBridge = mceCompatibility.get();
    int wakeInputStopPipe[2] = {-1, -1};
    std::thread wakeInputThread;
    if (::pipe2(wakeInputStopPipe, O_CLOEXEC) < 0) {
        qWarning() << "Cannot create physical wake stop pipe:"
                   << strerror(errno);
    } else {
        wakeInputThread = std::thread([&userLifecycle, &displayController,
                                       &buttonActions,
                                       mceBridge, wakeByGesture,
                                       &wakeInputStopPipe,
                                       nativeDisplayBackend]() {
            runPhysicalInputReader(
                wakeInputStopPipe[0], QStringLiteral("/dev/input"),
                [&buttonActions]() {
                    auto inputs = openPhysicalWakeInputs();
                    QList<int> buttons;
                    for (const auto &input : inputs) {
                        for (const int key : input.assignableKeys)
                            buttons.append(key);
                    }
                    QMetaObject::invokeMethod(
                        &buttonActions,
                        [&buttonActions, buttons]() {
                            buttonActions.setAvailable(buttons);
                        },
                        Qt::QueuedConnection);
                    return inputs;
                },
                [&](PhysicalWakeInput &input, const input_event &event) {
                    if (!input.physicalButton) {
                        if (event.type != EV_SYN &&
                            event.type != EV_ABS &&
                            event.type != EV_REL &&
                            event.type != EV_KEY)
                            return;
                        const qint64 timestampNs =
                            input.monotonicTimestamp
                                ? static_cast<qint64>(event.input_event_sec) *
                                      1000000000LL +
                                      static_cast<qint64>(event.input_event_usec) *
                                          1000
                                : monotonicNanoseconds();
                        if (isTapWakeKey(event)) {
                            liftStuckContacts(input);
                            wakeByGesture(
                                DisplayController::WakeGesture::Tap,
                                timestampNs);
                        }
                        // Contact edges bypass the throttle: a stationary
                        // held finger emits no further events, so the display
                        // must learn about the press and the lift directly.
                        if (updateTouchContact(input, event)) {
                            input.lastInteractionNs = timestampNs;
                            const bool contactDown = input.contactDown;
                            if (contactDown) {
                                wakeByGesture(
                                    DisplayController::WakeGesture::Tap,
                                    timestampNs);
                            }
                            QMetaObject::invokeMethod(
                                &displayController,
                                [&displayController, contactDown]() {
                                    displayController.noteTouchContact(
                                        contactDown);
                                },
                                Qt::QueuedConnection);
                            return;
                        }
                        if (timestampNs -
                                input.lastInteractionNs <
                            250000000LL)
                            return;
                        input.lastInteractionNs = timestampNs;
                        QMetaObject::invokeMethod(
                            &displayController,
                            [&displayController]() {
                                displayController.noteUserInteraction();
                            },
                            Qt::QueuedConnection);
                        return;
                    }
                    if (event.type == EV_KEY && event.value == 1) {
                        const qint64 timestampNs =
                            input.monotonicTimestamp
                                ? static_cast<qint64>(event.input_event_sec) *
                                      1000000000LL +
                                      static_cast<qint64>(event.input_event_usec) *
                                          1000
                                : monotonicNanoseconds();
                        // Beluga's sensor hub raises this key for a lifted
                        // wrist. It is no button and must not toggle.
                        if (event.code == KEY_F11) {
                            wakeByGesture(
                                DisplayController::WakeGesture::Tilt,
                                timestampNs);
                            return;
                        }
                        // Cover the reader-to-Qt handoff without touching
                        // QObject state from this input thread.
                        if (nativeDisplayBackend)
                            holdForPhysicalInput();
                        QMetaObject::invokeMethod(
                            &userLifecycle,
                            [&userLifecycle, &displayController,
                             &buttonActions, mceBridge,
                             nativeDisplayBackend,
                             code = event.code, timestampNs]() {
                                const bool opens =
                                    ButtonActions::assignable(code) &&
                                    buttonActions.action(code) !=
                                        ButtonActions::Screen;
                                if (opens && buttonActions.action(code) ==
                                                 ButtonActions::None)
                                    return;
                                const qint64 nowNs = monotonicNanoseconds();
                                const bool wakes = opens
                                    ? displayController.wakeForButton(
                                          timestampNs, nowNs)
                                    : displayController
                                          .handlePhysicalButtonInput(
                                              timestampNs, nowNs);
                                // A press also quiets a ringing alarm. One
                                // that blanks reports that by itself.
                                if (mceBridge && (wakes || opens))
                                    mceBridge->notePhysicalWakeInput();
                                if (wakes) {
                                    userLifecycle.notePhysicalWakeInput();
                                    userLifecycle.handleSystemWake(
                                        nativeDisplayBackend &&
                                        displayController.available());
                                }
                                if (opens)
                                    buttonActions.press(code, wakes);
                            },
                            Qt::QueuedConnection);
                    }
                });
        });
    }

    // Start automation after everything is wired up
    updateLifecycleSubsystemDemands();
    userLifecycle.start();
    automationEngine.start();

    int ret = app.exec();
    unixSignals.close();
    if (wakeInputThread.joinable()) {
        const char stop = 1;
        ssize_t written;
        do {
            written = ::write(wakeInputStopPipe[1], &stop, sizeof(stop));
        } while (written < 0 && errno == EINTR);
        if (written != sizeof(stop)) {
            qCritical() << "Physical input stop notification failed:"
                        << strerror(errno);
            ::close(wakeInputStopPipe[1]);
            wakeInputStopPipe[1] = -1;
        }
        wakeInputThread.join();
    }
    if (wakeInputStopPipe[0] >= 0)
        ::close(wakeInputStopPipe[0]);
    if (wakeInputStopPipe[1] >= 0)
        ::close(wakeInputStopPipe[1]);

    // Cleanup
    automationEngine.stop();
    radioController.stop();
    const auto healthStop = healthMonitor.stop();
    if (healthStop != HealthMonitor::StopResult::Flushed) {
        ret = 1;
        if (healthStop == HealthMonitor::StopResult::Journaled)
            qWarning() << "Health shutdown degraded: pending data journaled";
        else
            qCritical() << "Health shutdown failed: pending data is not durable";
    }
    batteryMonitor.stop();
    if (mceCompatibility)
        mceCompatibility->stop();

    bus.unregisterObject(QLatin1String(POWERD_PATH));
    bus.unregisterService(QLatin1String(POWERD_SERVICE));

    // Save profiles on exit
    if (!profileManager.saveProfiles()) {
        qWarning() << "Failed to save profiles on exit";
    }

    qInfo() << "bolide-powerd stopped";
    return ret;
}
