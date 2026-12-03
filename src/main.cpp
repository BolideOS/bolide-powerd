#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusError>
#include <QDir>
#include <QDateTime>
#include <QDebug>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <glob.h>
#include <linux/input.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <thread>
#include <unistd.h>
#include <vector>
#include "profilemanager.h"
#include "dbusinterface.h"
#include "batterymonitor.h"
#include "sensorcontroller.h"
#include "sensorcontrollerrouter.h"
#include "sensorleasemanager.h"
#include "subsystemcontroller.h"
#include "subsystempolicy.h"
#include "radiocontroller.h"
#include "systemcontroller.h"
#include "automationengine.h"
#include "healthstore.h"
#include "healthmonitor.h"
#include "workoutcontroller.h"
#include "userlifecyclecontroller.h"
#include "microcoresync.h"
#include "renderdisplaybackend.h"
#include "displaycontroller.h"
#include "unixsignalnotifier.h"
#include "common.h"

namespace {

bool eventTypesContain(const unsigned char *types, int type)
{
    return types[type / 8] & (1U << (type % 8));
}

std::vector<int> openPhysicalWakeInputs()
{
    std::vector<int> result;
    glob_t matches = {};
    if (glob("/dev/input/event*", 0, nullptr, &matches) != 0) {
        qWarning() << "Cannot enumerate physical wake inputs";
        globfree(&matches);
        return result;
    }

    for (size_t i = 0; i < matches.gl_pathc; ++i) {
        const char *path = matches.gl_pathv[i];
        int fd = ::open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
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
        if (!keyDevice || pointerDevice) {
            ::close(fd);
            continue;
        }

        char name[160] = {};
        if (::ioctl(fd, EVIOCGNAME(sizeof(name)), name) >= 0)
            qInfo() << "Monitoring physical wake input" << path << name;
        else
            qInfo() << "Monitoring physical wake input" << path;
        result.push_back(fd);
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
    if (qEnvironmentVariable("BOLIDE_POWERD_CHARGER_OBSERVER") == QLatin1String("1"))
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

    RadioController radioController(&subsystems, &app);
    qInfo() << "Radio controller initialized, BLE available:" << radioController.isBleAvailable()
            << "WiFi available:" << radioController.isWifiAvailable();

    const auto displayBackend = selectDisplayBackend();
    DisplayController displayController(
        displayBackend.get(), &subsystems, &batteryMonitor, &app);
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

    // Automation engine
    AutomationEngine automationEngine(&profileManager, &batteryMonitor);

    // Connect automation engine profile switch to setActiveProfile
    QObject::connect(&automationEngine, &AutomationEngine::profileSwitchRequested,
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
                     [&](const QString &id, const QString &name) {
        qInfo() << "Active profile changed to:" << name << "(" << id << ")";
        userLifecycle.setActiveProfile(id);
        applyProfileConfiguration(
            profileManager.profile(id), QStringLiteral("profile ") + id);
    });

    QObject::connect(&profileManager, &ProfileManager::profilesChanged,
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
        applyLifecycleDisplayState);
    QObject::connect(
        &displayController, &DisplayController::displayKnownChanged,
        [&](bool known) {
            if (known) {
                applyLifecycleDisplayState(displayController.displayState());
            }
        });
    QObject::connect(
        &displayController, &DisplayController::stateChanged,
        [&](const QJsonObject &state) {
        userLifecycle.setDisplayInputDemand(
            state.value(QStringLiteral("interactive_display_demand")).toBool());
    });
    displayController.start();

    // When health monitor changes effective sensor config, re-apply it
    QObject::connect(&healthMonitor, &HealthMonitor::effectiveSensorConfigChanged,
                     [&sensorLeases](const SensorConfig &effective) {
        sensorLeases.applyProfileConfig(effective);
    });

    QObject::connect(&healthMonitor, &HealthMonitor::settingsChanged,
                     [&](const HealthSettings &settings) {
        if (!subsystems.requestRequirements(
                QStringLiteral("health"),
                healthSubsystemRequirements(settings),
                QStringLiteral("health settings"))) {
            qWarning() << "Failed to apply subsystem requirements for"
                       << "updated health settings";
        }
    });
    QObject::connect(&radioController,
                     &RadioController::syncWindowChanged,
                     [&](bool active) {
        userLifecycle.setDemand(QStringLiteral("sync"), active);
    });
    auto updateLifecycleSubsystemDemands = [&]() {
        const bool bluetooth =
            subsystems.isActive(QStringLiteral("bluetooth"));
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
        [&](bool, const QString &) {
        updateLifecycleSubsystemDemands();
    });

    // Publish a truthful startup state before the asynchronous subsystem
    // reconciliation begins. D-Bus callers see initialized=false and
    // transitioning=true instead of timing out behind systemctl work.
    bool workoutRecoveryAttempted = false;
    QObject::connect(
        &subsystems, &SubsystemController::initializationComplete,
        [&](bool success) {
        if (!success || workoutRecoveryAttempted)
            return;
        workoutRecoveryAttempted = true;
        workoutController.recover(
            QDateTime::currentMSecsSinceEpoch());
    });
    if (!activeProfile.id.isEmpty()) {
        subsystems.requestRequirements(
            QStringLiteral("profile"),
            profileSubsystemRequirements(activeProfile),
            QStringLiteral("initial profile"));
    }
    subsystems.requestRequirements(
        QStringLiteral("health"),
        healthSubsystemRequirements(healthMonitor.settings()),
        QStringLiteral("background health"));

    QDBusConnection bus = QDBusConnection::systemBus();
    if (!bus.isConnected()) {
        qCritical() << "Cannot connect to system D-Bus:" << bus.lastError().message();
        return 1;
    }

    DBusInterface dbusIface(&profileManager, &batteryMonitor, &healthMonitor,
                            &healthStore, &sensorLeases, &subsystems,
                            &workoutController, &userLifecycle,
                            &displayController, &systemController);

    // Relay battery changes to D-Bus signal (must be after dbusIface construction)
    QObject::connect(&batteryMonitor, &BatteryMonitor::significantChange,
                     [&dbusIface, &healthMonitor](int level, bool charging) {
        qInfo() << "Battery significant change: level=" << level << "% charging=" << charging;
        healthMonitor.setBatteryState(level, charging);
        emit dbusIface.BatteryLevelChanged(level, charging);
    });

    if (!bus.registerService(QLatin1String(POWERD_SERVICE))) {
        qCritical() << "Failed to register D-Bus service:" << bus.lastError().message();
        return 1;
    }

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

    qInfo() << "bolide-powerd started";
    qInfo() << "Active profile:" << profileManager.activeProfileId();
    qInfo() << "Total profiles:" << profileManager.profiles().size();
    qInfo() << "Battery level:" << batteryMonitor.level() << "%";

    // Start health monitoring
    healthMonitor.setBatteryMonitor(&batteryMonitor);
    healthMonitor.setBatteryState(
        batteryMonitor.level(), batteryMonitor.charging());
    healthMonitor.start();

    // ── Microcore phone-companion GATT server ──────────────────────────────
    // Constructed lazily so a Week profile never probes the Bluetooth adapter.
    MicrocoreSync microcoreSync(&healthStore, &batteryMonitor, configDir);
    QObject::connect(&microcoreSync, &MicrocoreSync::syncCompleted,
                     &radioController, &RadioController::syncCompleted);
    bool microcoreStarted = false;
    auto applyBleGate = [&]() {
        const PowerProfile p =
            profileManager.profile(profileManager.activeProfileId());
        const bool bleAllowed =
            p.radios.ble.state == RadioState::On &&
            subsystems.isActive(QStringLiteral("bluetooth"));
        if (!bleAllowed) {
            microcoreSync.setBleAllowed(false);
            if (microcoreStarted) {
                microcoreSync.stop();
                microcoreStarted = false;
            }
            return;
        }
        if (!microcoreStarted) {
            microcoreStarted = microcoreSync.start();
            if (!microcoreStarted) {
                qWarning() << "MicrocoreSync: failed to start for active"
                           << "Bluetooth window";
                return;
            }
        }
        microcoreSync.setBleAllowed(true);
    };
    applyBleGate();

    QObject::connect(&profileManager, &ProfileManager::activeProfileChanged,
                     applyBleGate);
    QObject::connect(&profileManager, &ProfileManager::profilesChanged,
                     applyBleGate);
    QObject::connect(&subsystems,
                     &SubsystemController::subsystemStateChanged,
                     [&](const QString &subsystem, const QString &,
                         const QString &) {
        if (subsystem == QLatin1String("bluetooth"))
            applyBleGate();
    });

    // MCE receives all physical key devices, including qpnp_pon and gpio_keys.
    // Monitor the same pure-key set so a Week wake is promoted before the
    // display-off policy can rebound a physical button press. Exclude touch
    // devices with EV_ABS/EV_REL to avoid reading their high-frequency stream.
    std::vector<int> wakeInputFds = openPhysicalWakeInputs();
    int wakeInputStopPipe[2] = {-1, -1};
    std::atomic<bool> wakeInputRunning(false);
    std::thread wakeInputThread;
    if (wakeInputFds.empty()) {
        qCritical() << "Cannot observe any physical wake key input";
    } else if (::pipe2(wakeInputStopPipe, O_CLOEXEC) < 0) {
        qWarning() << "Cannot create physical wake stop pipe:"
                   << strerror(errno);
    } else {
        wakeInputRunning.store(true);
        wakeInputThread = std::thread([&userLifecycle, &wakeInputFds,
                                       &wakeInputRunning,
                                       &wakeInputStopPipe]() {
            std::vector<pollfd> fds;
            fds.reserve(wakeInputFds.size() + 1);
            for (int fd : wakeInputFds)
                fds.push_back({fd, POLLIN, 0});
            fds.push_back({wakeInputStopPipe[0], POLLIN, 0});
            const size_t stopIndex = fds.size() - 1;
            while (wakeInputRunning.load()) {
                const int ready = ::poll(
                    fds.data(), fds.size(), -1);
                if (ready < 0) {
                    if (errno == EINTR)
                        continue;
                    qWarning() << "Physical wake input poll failed:"
                               << strerror(errno);
                    break;
                }
                if (fds[stopIndex].revents & POLLIN)
                    break;
                for (size_t i = 0; i < wakeInputFds.size(); ++i) {
                    if (!(fds[i].revents & POLLIN))
                        continue;
                    input_event event;
                    const ssize_t bytes =
                        ::read(wakeInputFds[i], &event, sizeof(event));
                    if (bytes != static_cast<ssize_t>(sizeof(event))) {
                        if (bytes < 0 && errno != EINTR)
                            qWarning()
                                << "Physical wake input read failed:"
                                << strerror(errno);
                        continue;
                    }
                    if (event.type == EV_KEY && event.value == 1) {
                        // MCE's display signal can arrive before the queued
                        // lifecycle callback. Do not blank a real key wake.
                        userLifecycle.notePhysicalWakeInput();
                        QMetaObject::invokeMethod(
                            &userLifecycle,
                            [&userLifecycle]() {
                                userLifecycle.handleSystemWake();
                            },
                            Qt::QueuedConnection);
                    }
                }
            }
        });
    }

    // Start automation after everything is wired up
    updateLifecycleSubsystemDemands();
    userLifecycle.start();
    automationEngine.start();

    int ret = app.exec();
    unixSignals.close();
    if (wakeInputThread.joinable()) {
        wakeInputRunning.store(false);
        const char stop = 1;
        ::write(wakeInputStopPipe[1], &stop, sizeof(stop));
        wakeInputThread.join();
    }
    if (wakeInputStopPipe[0] >= 0)
        ::close(wakeInputStopPipe[0]);
    if (wakeInputStopPipe[1] >= 0)
        ::close(wakeInputStopPipe[1]);
    for (int wakeInputFd : wakeInputFds)
        ::close(wakeInputFd);

    // Cleanup
    automationEngine.stop();
    healthMonitor.stop();
    batteryMonitor.stop();
    
    bus.unregisterObject(QLatin1String(POWERD_PATH));
    bus.unregisterService(QLatin1String(POWERD_SERVICE));

    // Save profiles on exit
    if (!profileManager.saveProfiles()) {
        qWarning() << "Failed to save profiles on exit";
    }

    qInfo() << "bolide-powerd stopped";
    return ret;
}
