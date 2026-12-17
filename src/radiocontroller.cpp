#include "radiocontroller.h"
#include "kernelwakelock.h"
#include "monotonic.h"
#include "subsystemcontroller.h"
#include <QDBusConnection>
#include <QDBusReply>
#include <QDBusError>
#include <QDebug>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QPointer>
#include <QSaveFile>

namespace {
const QByteArray kBleWakeLockName = QByteArrayLiteral("bolide_ble_idle");
// Slack past the idle deadline, so the lock never lapses before it.
constexpr qint64 kBleWakeLockMarginMs = 2000;
// After a cue (an audio lease ended) the radio is watched this long even if
// still in use, since a speaker drops its link a little after the sound ends.
constexpr qint64 kBleKickHoldMs = 40 * 1000;

qint64 nowMs()
{
    return monotonicNanoseconds() / 1000000;
}
}

// qBound() binds these by reference, so C++14 needs a definition.
constexpr int RadioController::DEFAULT_BLE_IDLE_TIMEOUT_MS;
constexpr int RadioController::DEFAULT_BLE_IDLE_POLL_MS;

RadioController::RadioController(QObject *parent)
    : RadioController(nullptr, parent)
{
}

RadioController::RadioController(SubsystemController *subsystems,
                                 QObject *parent)
    : QObject(parent)
    , m_subsystems(subsystems)
    , m_bluezAdapter(nullptr)
    , m_bluezProperties(nullptr)
    , m_connmanManager(nullptr)
    , m_connmanTechnology(nullptr)
    , m_connmanBtTechnology(nullptr)
    , m_neardManager(nullptr)
    , m_syncTimer(new QTimer(this))
    , m_syncWindowTimer(new QTimer(this))
    , m_sleepMode(false)
    , m_bluezAvailable(false)
    , m_connmanAvailable(false)
    , m_neardAvailable(false)
    , m_manualBleRequested(false)
    , m_manualWifiRequested(false)
    , m_syncRequirementRequested(false)
    , m_syncWindowActive(false)
{
    qDebug() << "RadioController: Initializing radio control subsystem";
    
    if (!m_subsystems) {
        QDBusConnection systemBus = QDBusConnection::systemBus();

        m_bluezAdapter = new QDBusInterface(
            "org.bluez",
            "/org/bluez/hci0",
            "org.bluez.Adapter1",
            systemBus,
            this
        );
        m_bluezProperties = new QDBusInterface(
            "org.bluez",
            "/org/bluez/hci0",
            "org.freedesktop.DBus.Properties",
            systemBus,
            this
        );

        if (m_bluezAdapter->isValid() && m_bluezProperties->isValid()) {
            m_bluezAvailable = true;
            qDebug() << "RadioController: BlueZ adapter available";
        } else {
            qWarning() << "RadioController: BlueZ not available:"
                       << m_bluezAdapter->lastError().message();
        }

        m_connmanManager = new QDBusInterface(
            "net.connman",
            "/",
            "net.connman.Manager",
            systemBus,
            this
        );
        if (m_connmanManager->isValid()) {
            m_connmanAvailable = true;
            qDebug() << "RadioController: ConnMan available";
            m_connmanTechnology = new QDBusInterface(
                "net.connman",
                "/net/connman/technology/wifi",
                "net.connman.Technology",
                systemBus,
                this
            );
            if (!m_connmanTechnology->isValid()) {
                qWarning()
                    << "RadioController: WiFi technology interface not available";
            }
            m_connmanBtTechnology = new QDBusInterface(
                "net.connman",
                "/net/connman/technology/bluetooth",
                "net.connman.Technology",
                systemBus,
                this
            );
            if (!m_connmanBtTechnology->isValid()) {
                qWarning()
                    << "RadioController: Bluetooth technology interface not available";
            }
        } else {
            qWarning() << "RadioController: ConnMan not available:"
                       << m_connmanManager->lastError().message();
        }

        m_neardManager = new QDBusInterface(
            "org.neard",
            "/",
            "org.neard.Manager",
            systemBus,
            this
        );
        if (m_neardManager->isValid()) {
            m_neardAvailable = true;
            qDebug() << "RadioController: Neard (NFC) available";
        } else {
            qDebug() << "RadioController: Neard not available (NFC not supported)";
        }
    }
    
    // Connect sync timer
    m_syncTimer->setTimerType(Qt::CoarseTimer);
    connect(m_syncTimer, &QTimer::timeout, this, &RadioController::onSyncTimer);
    m_bleIdleTimer.setTimerType(Qt::CoarseTimer);
    m_bleIdleTimer.setInterval(m_bleIdlePollMs);
    connect(&m_bleIdleTimer, &QTimer::timeout,
            this, &RadioController::pollBleIdle);
    m_syncWindowTimer->setSingleShot(true);
    m_syncWindowTimer->setTimerType(Qt::CoarseTimer);
    connect(m_syncWindowTimer, &QTimer::timeout,
            this, &RadioController::endSyncWindow);
    if (m_subsystems) {
        connect(m_subsystems, &SubsystemController::subsystemStateChanged,
                this, &RadioController::onSubsystemStateChanged);
        connect(m_subsystems, &SubsystemController::transitionFailed,
                this, [this](const QString &subsystem,
                             const QString &reason) {
            if (m_syncRequirementRequested &&
                subsystem == m_syncSubsystem) {
                m_lastSyncError = reason;
                emit radioError(QStringLiteral("sync"), reason);
            }
        });
    }
}

RadioController::~RadioController()
{
    stop();
}

void RadioController::stop()
{
    stopSyncSchedule();
    if (m_subsystems &&
        (m_manualBleRequested || m_manualWifiRequested)) {
        m_subsystems->requestRequirements(
            QStringLiteral("radio-manual"), QSet<QString>(),
            QStringLiteral("radio controller shutdown"));
    }
    m_manualBleRequested = false;
    m_manualWifiRequested = false;
    syncBleIdleWatch(false);
}

bool RadioController::applyConfig(const RadioConfig &config)
{
    qDebug() << "RadioController: Applying radio configuration";
    
    m_currentConfig = config;
    m_profileConfig = config;
    if (m_airplaneMode) {
        stopSyncSchedule();
        m_syncSubsystem.clear();
        return true;
    }
    setupSyncSchedule(config.ble, config.wifi);
    return true;
}

void RadioController::setAirplaneStatePath(const QString &path)
{
    m_airplaneStatePath = path;
    QFile file(path);
    const bool stored = file.open(QIODevice::ReadOnly) &&
        file.readAll().trimmed() == "1";
    if (stored == m_airplaneMode)
        return;
    m_airplaneMode = stored;
    applyAirplaneDenial();
}

void RadioController::persistAirplaneMode() const
{
    if (m_airplaneStatePath.isEmpty())
        return;
    QDir().mkpath(QFileInfo(m_airplaneStatePath).absolutePath());
    QSaveFile file(m_airplaneStatePath);
    if (!file.open(QIODevice::WriteOnly)) {
        qWarning().noquote() << "Airplane mode state open failed for"
                             << m_airplaneStatePath << ":"
                             << file.errorString();
        return;
    }
    file.write(m_airplaneMode ? "1\n" : "0\n");
    if (!file.commit()) {
        qWarning().noquote() << "Airplane mode state write failed for"
                             << m_airplaneStatePath << ":"
                             << file.errorString();
    }
}

void RadioController::applyAirplaneDenial()
{
    if (!m_subsystems)
        return;
    const QSet<QString> denied = m_airplaneMode
        ? QSet<QString>{QStringLiteral("wifi"), QStringLiteral("bluetooth"),
                        QStringLiteral("modem")}
        : QSet<QString>();
    m_subsystems->setDeniedSubsystems(denied, QStringLiteral("radio-manual"));
}

bool RadioController::setAirplaneMode(bool enabled)
{
    const bool changed = m_airplaneMode != enabled;
    m_airplaneMode = enabled;
    bool ok = true;
    if (enabled) {
        stopSyncSchedule();
        m_syncSubsystem.clear();
        applyAirplaneDenial();
        if (m_manualBleRequested || m_manualWifiRequested) {
            m_manualBleRequested = false;
            m_manualWifiRequested = false;
            syncBleIdleWatch(false);
            if (m_subsystems) {
                ok = m_subsystems->requestRequirements(
                    QStringLiteral("radio-manual"), QSet<QString>(),
                    QStringLiteral("airplane mode"));
            }
        }
    } else if (changed) {
        applyAirplaneDenial();
        setupSyncSchedule(m_profileConfig.ble, m_profileConfig.wifi);
    }
    if (changed)
        persistAirplaneMode();
    return ok;
}

RadioConfig RadioController::currentConfig() const
{
    return m_currentConfig;
}

bool RadioController::setBleState(bool enabled)
{
    if (!m_subsystems) {
        m_lastSyncError = QStringLiteral("subsystem controller unavailable");
        return false;
    }
    m_manualBleRequested = enabled;
    syncBleIdleWatch(enabled);
    QSet<QString> requirements;
    if (m_manualBleRequested)
        requirements.insert(QStringLiteral("bluetooth"));
    if (m_manualWifiRequested)
        requirements.insert(QStringLiteral("wifi"));
    const bool applied = m_subsystems->requestRequirements(
        QStringLiteral("radio-manual"), requirements,
        QStringLiteral("manual radio request"));
    if (applied)
        m_currentConfig.ble.state =
            enabled ? RadioState::On : RadioState::Off;
    return applied;
}

bool RadioController::setWifiState(bool enabled)
{
    if (!m_subsystems) {
        m_lastSyncError = QStringLiteral("subsystem controller unavailable");
        return false;
    }
    m_manualWifiRequested = enabled;
    QSet<QString> requirements;
    if (m_manualBleRequested)
        requirements.insert(QStringLiteral("bluetooth"));
    if (m_manualWifiRequested)
        requirements.insert(QStringLiteral("wifi"));
    const bool applied = m_subsystems->requestRequirements(
        QStringLiteral("radio-manual"), requirements,
        QStringLiteral("manual radio request"));
    if (applied)
        m_currentConfig.wifi.state =
            enabled ? RadioState::On : RadioState::Off;
    return applied;
}

bool RadioController::setLteState(const QString &state)
{
    // LTE/modem control varies by hardware — no generic solution exists yet
    qDebug() << "RadioController: LTE control not available (requested:" << state << ")";
    m_currentConfig.lte.state = lteStateFromString(state);
    return true;
}

bool RadioController::setNfcState(bool enabled)
{
    m_currentConfig.nfc.state =
        enabled ? RadioState::On : RadioState::Off;
    if (!m_neardAvailable || !m_neardManager || !m_neardManager->isValid()) {
        qDebug() << "RadioController: Neard not available, NFC control not supported";
        return true;  // Not an error - NFC might not be present
    }
    
    qDebug() << "RadioController: Setting NFC to" << (enabled ? "enabled" : "disabled");
    
    // Neard adapter management is device-specific; log and continue
    qDebug() << "RadioController: NFC adapter management not yet supported";
    
    return true;
}

void RadioController::triggerSync()
{
    qDebug() << "RadioController: Triggering sync";
    emit syncTriggered();
    
    // Also send D-Bus signal that companion apps can listen to
    QDBusMessage signal = QDBusMessage::createSignal(
        "/org/bolideos/powerd",
        "org.bolideos.powerd.ProfileManager",
        "SyncTriggered"
    );
    QDBusConnection::systemBus().send(signal);
}

bool RadioController::isBleAvailable() const
{
    return m_subsystems
        ? m_subsystems->isActive(QStringLiteral("bluetooth"))
        : m_bluezAvailable;
}

bool RadioController::isWifiAvailable() const
{
    return m_subsystems
        ? m_subsystems->isActive(QStringLiteral("wifi"))
        : m_connmanAvailable;
}

void RadioController::setSleepMode(bool sleeping)
{
    qDebug() << "RadioController: Sleep mode" << (sleeping ? "enabled" : "disabled");
    m_sleepMode = sleeping;
}

void RadioController::onSyncTimer()
{
    const bool disableDuringSleep =
        m_syncSubsystem == QLatin1String("bluetooth")
        ? m_currentConfig.ble.disable_during_sleep
        : m_currentConfig.wifi.disable_during_sleep;
    if (m_sleepMode && disableDuringSleep) {
        qDebug() << "RadioController: Skipping sync - sleep mode enabled and disable_during_sleep is true";
        return;
    }
    
    if (!beginSyncWindow())
        return;
    if (m_syncWindowActive)
        triggerSync();
}

void RadioController::setupSyncSchedule(const RadioEntry &bleConfig, const RadioEntry &wifiConfig)
{
    stopSyncSchedule();
    
    // Determine which sync mode to use (prefer BLE if both are configured)
    const RadioEntry *activeConfig = nullptr;
    
    if (bleConfig.state == RadioState::On &&
        bleConfig.sync_mode != SyncMode::Manual) {
        activeConfig = &bleConfig;
        qDebug() << "RadioController: Using BLE sync configuration";
    } else if (wifiConfig.state == RadioState::On &&
               wifiConfig.sync_mode != SyncMode::Manual) {
        activeConfig = &wifiConfig;
        qDebug() << "RadioController: Using WiFi sync configuration";
    }
    
    if (!activeConfig) {
        m_syncSubsystem.clear();
        qDebug() << "RadioController: No automatic sync configured";
        return;
    }

    const QString subsystem = activeConfig == &bleConfig
        ? QStringLiteral("bluetooth") : QStringLiteral("wifi");
    m_syncSubsystem = subsystem;
    
    if (activeConfig->sync_mode == SyncMode::Interval) {
        // Interval-based sync
        m_syncTimer->setSingleShot(false);
        int intervalMs = calculateIntervalMs(activeConfig->interval_hours);
        m_syncTimer->setInterval(intervalMs);
        m_syncTimer->start();
        qDebug() << "RadioController: Sync interval set to" << activeConfig->interval_hours << "hours";
        
    } else if (activeConfig->sync_mode == SyncMode::TimeWindow) {
        // Time window sync
        QTime nextSync = calculateNextWindowStart(activeConfig->start_time);
        QTime now = QTime::currentTime();
        int msUntilSync = now.msecsTo(nextSync);
        
        if (msUntilSync < 0) {
            msUntilSync += 24 * 60 * 60 * 1000;  // Add 24 hours
        }
        
        m_syncTimer->setSingleShot(true);
        m_syncTimer->setInterval(msUntilSync);
        m_syncTimer->start();
        
        qDebug() << "RadioController: Next sync window at" << nextSync.toString()
                 << "(" << (msUntilSync / 1000 / 60) << "minutes from now)";
    }
}

QString RadioController::syncSubsystem() const
{
    return m_syncSubsystem;
}

bool RadioController::beginSyncWindow()
{
    if (m_airplaneMode) {
        m_lastSyncError = QStringLiteral("airplane mode");
        return false;
    }
    if (m_syncSubsystem.isEmpty()) {
        m_lastSyncError = QStringLiteral("no sync subsystem configured");
        emit radioError(QStringLiteral("sync"), m_lastSyncError);
        return false;
    }
    if (!m_subsystems) {
        m_lastSyncError = QStringLiteral("subsystem controller unavailable");
        emit radioError(QStringLiteral("sync"), m_lastSyncError);
        return false;
    }

    m_syncRequirementRequested = true;
    const bool accepted = m_subsystems->requestRequirements(
        QStringLiteral("radio-sync"),
        {m_syncSubsystem},
        QStringLiteral("bounded background sync"));
    if (!accepted) {
        m_lastSyncError = m_subsystems->diagnostics()
            .value(QStringLiteral("last_error")).toString();
        emit radioError(QStringLiteral("sync"), m_lastSyncError);
        m_syncRequirementRequested = false;
        return false;
    }
    if (m_subsystems->isRequirementsApplied(
            QStringLiteral("radio-sync"), {m_syncSubsystem}))
        startSyncWindow();
    return true;
}

void RadioController::startSyncWindow()
{
    if (m_syncWindowActive)
        return;
    const RadioEntry &entry = m_syncSubsystem == QLatin1String("bluetooth")
        ? m_currentConfig.ble : m_currentConfig.wifi;
    const int durationMinutes = qBound(1, entry.max_duration_minutes, 30);
    m_syncWindowActive = true;
    m_lastSyncError.clear();
    m_syncWindowTimer->start(durationMinutes * 60 * 1000);
    emit syncWindowChanged(true);
}

void RadioController::endSyncWindow()
{
    stopSyncBundle();
}

void RadioController::onSubsystemStateChanged(
    const QString &subsystem, const QString &state, const QString &)
{
    if (subsystem != m_syncSubsystem || !m_syncRequirementRequested ||
        m_syncWindowActive) {
        return;
    }
    if (state == QLatin1String("active")) {
        startSyncWindow();
        triggerSync();
    }
}

void RadioController::syncCompleted()
{
    stopSyncBundle();
}

void RadioController::stopSyncBundle()
{
    if (!m_syncWindowActive && !m_syncRequirementRequested)
        return;
    const bool wasActive = m_syncWindowActive;
    m_syncWindowActive = false;
    m_syncRequirementRequested = false;
    m_syncWindowTimer->stop();
    if (m_subsystems)
        m_subsystems->requestRequirements(
            QStringLiteral("radio-sync"), QSet<QString>(),
            QStringLiteral("sync window complete"));
    if (wasActive)
        emit syncWindowChanged(false);
}

void RadioController::setBleActivityHelper(const QString &program)
{
    if (program.isEmpty()) {
        setBleActivityProbe(nullptr);
        return;
    }
    QPointer<RadioController> self(this);
    setBleActivityProbe([self, program](BleActivityReport report) {
        if (self)
            HelperProbe::run(self, program, std::move(report));
    });
}

void RadioController::setBleActivityProbe(BleActivityProbe probe)
{
    m_bleProbe = std::move(probe);
    syncBleIdleWatch(m_manualBleRequested);
}

void RadioController::setBleIdleTimeoutMs(int ms)
{
    m_bleIdleTimeoutMs = qMax(1, ms);
}

void RadioController::setBleIdlePollMs(int ms)
{
    m_bleIdlePollMs = qMax(1, ms);
    m_bleIdleTimer.setInterval(m_bleIdlePollMs);
}

void RadioController::setBleBusyGuard(std::function<bool()> busy)
{
    m_bleBusy = std::move(busy);
}

void RadioController::setBleWakeLockDirectory(const QString &directory)
{
    releaseBleWakeLock();
    m_bleWakeLockDirectory = directory;
    if (m_bleIdleTimer.isActive() && m_bleIdleSinceMs >= 0)
        holdBleWakeLock(m_bleIdleSinceMs + m_bleIdleTimeoutMs - nowMs() +
                        m_bleIdlePollMs);
}

// Runs only while the user's Bluetooth request is on, so an idle system has
// no extra timer. The idle clock starts at the request itself: a radio
// that was switched on and never used should not outlive the timeout.
void RadioController::syncBleIdleWatch(bool restartClock)
{
    if (!m_manualBleRequested || !m_bleProbe) {
        m_bleIdleTimer.stop();
        m_bleProbeInFlight = false;
        ++m_bleProbeGeneration;
        m_bleIdleSinceMs = -1;
        m_bleKickUntilMs = 0;
        releaseBleWakeLock();
        return;
    }
    m_bleIdleTimer.setInterval(m_bleIdlePollMs);
    if (!m_bleIdleTimer.isActive()) {
        m_bleIdleTimer.start();
        restartClock = true;
    }
    if (restartClock)
        restartBleIdleClock();
}

void RadioController::restartBleIdleClock()
{
    m_bleIdleSinceMs = nowMs();
    m_bleKickUntilMs = 0;
    holdBleWakeLock(m_bleIdleTimeoutMs + m_bleIdlePollMs);
}

void RadioController::bleActivityMayHaveChanged()
{
    if (!m_manualBleRequested || !m_bleProbe)
        return;
    m_bleKickUntilMs = nowMs() + kBleKickHoldMs;
    holdBleWakeLock(kBleKickHoldMs);
    pollBleIdle();
}

void RadioController::pollBleIdle()
{
    if (!m_manualBleRequested || !m_bleProbe) {
        syncBleIdleWatch(false);
        return;
    }
    if (m_bleBusy && m_bleBusy()) {
        noteBleBusy(QStringLiteral("busy"));
        return;
    }
    if (bleHeldByPolicy()) {
        noteBleBusy(QStringLiteral("held"));
        return;
    }
    if (m_bleProbeInFlight)
        return;
    m_bleProbeInFlight = true;
    const quint64 generation = ++m_bleProbeGeneration;
    QPointer<RadioController> self(this);
    m_bleProbe([self, generation](BleActivity activity) {
        if (self)
            self->onBleProbeResult(generation, activity);
    });
}

// A profile (Manual mode), a workout or a sync window can hold Bluetooth on
// through its own requirement. The user's request is never what keeps the
// radio up then, so it is not the idle watch's to cut and the toggle must
// not be flipped off under a radio that stays on.
bool RadioController::bleHeldByPolicy() const
{
    return m_subsystems &&
           m_subsystems->isRequiredByOther(
               QStringLiteral("bluetooth"), QStringLiteral("radio-manual"));
}

void RadioController::noteBleBusy(const QString &why)
{
    m_bleLastActivity = why;
    m_bleIdleSinceMs = -1;
    // After a cue the lock rides out the window in which a disconnect is
    // still expected; past it, a busy radio does not need the system awake.
    if (nowMs() >= m_bleKickUntilMs)
        releaseBleWakeLock();
}

void RadioController::onBleProbeResult(quint64 generation, BleActivity activity)
{
    if (generation != m_bleProbeGeneration || !m_manualBleRequested)
        return;
    m_bleProbeInFlight = false;
    const bool busy = m_bleBusy && m_bleBusy();
    if (bleHeldByPolicy()) {
        noteBleBusy(QStringLiteral("held"));
        return;
    }
    if (busy || activity != BleActivity::Idle) {
        // Not being able to tell is never grounds to cut a radio off, and an
        // idle stretch has to be seen end to end.
        if (busy)
            noteBleBusy(QStringLiteral("busy"));
        else if (activity == BleActivity::Active)
            noteBleBusy(QStringLiteral("active"));
        else
            noteBleBusy(QStringLiteral("unknown"));
        return;
    }
    m_bleLastActivity = QStringLiteral("idle");
    const qint64 now = nowMs();
    if (m_bleIdleSinceMs < 0) {
        m_bleIdleSinceMs = now;
        holdBleWakeLock(m_bleIdleTimeoutMs + m_bleIdlePollMs);
    }
    const qint64 idleMs = now - m_bleIdleSinceMs;
    if (idleMs >= m_bleIdleTimeoutMs)
        shutdownIdleBle(idleMs);
}

void RadioController::shutdownIdleBle(qint64 idleMs)
{
    qWarning() << "Bluetooth radio idle for" << idleMs / 1000
               << "s, switching it off";
    ++m_bleIdleShutdowns;
    setBleState(false);
    emit bleIdleShutdown();
}

// A timed kernel wake lock, so a lapse in this process cannot hold the
// system awake longer than the countdown it serves.
void RadioController::holdBleWakeLock(qint64 ms)
{
    if (m_bleWakeLockDirectory.isEmpty())
        return;
    const qint64 until = nowMs() + ms;
    if (m_bleWakeLockHeld && until <= m_bleWakeLockUntilMs)
        return;
    QString error;
    if (KernelWakeLock::acquire(m_bleWakeLockDirectory, kBleWakeLockName,
                                static_cast<int>(ms + kBleWakeLockMarginMs),
                                &error)) {
        m_bleWakeLockHeld = true;
        m_bleWakeLockUntilMs = until;
    } else {
        qWarning() << "Bluetooth idle wake-lock acquire failed:" << error;
    }
}

void RadioController::releaseBleWakeLock()
{
    if (!m_bleWakeLockHeld)
        return;
    m_bleWakeLockHeld = false;
    m_bleWakeLockUntilMs = 0;
    QString error;
    if (!KernelWakeLock::release(m_bleWakeLockDirectory, kBleWakeLockName,
                                 &error))
        qWarning() << "Bluetooth idle wake-lock release failed:" << error;
}

QJsonObject RadioController::diagnostics() const
{
    QJsonObject result;
    result[QStringLiteral("sync_window_active")] = m_syncWindowActive;
    result[QStringLiteral("sync_requirement_requested")] =
        m_syncRequirementRequested;
    result[QStringLiteral("sync_subsystem")] = m_syncSubsystem;
    result[QStringLiteral("last_error")] = m_lastSyncError;
    result[QStringLiteral("ble_requested")] =
        m_currentConfig.ble.state == RadioState::On;
    result[QStringLiteral("wifi_requested")] =
        m_currentConfig.wifi.state == RadioState::On;
    QJsonObject idle;
    idle[QStringLiteral("watching")] = m_bleIdleTimer.isActive();
    idle[QStringLiteral("last_activity")] = m_bleLastActivity;
    idle[QStringLiteral("idle_ms")] = m_bleIdleSinceMs >= 0
        ? static_cast<double>(nowMs() - m_bleIdleSinceMs) : 0.0;
    idle[QStringLiteral("timeout_ms")] = m_bleIdleTimeoutMs;
    idle[QStringLiteral("shutdowns")] = m_bleIdleShutdowns;
    idle[QStringLiteral("wake_lock_held")] = m_bleWakeLockHeld;
    result[QStringLiteral("ble_idle")] = idle;
    return result;
}

void RadioController::stopSyncSchedule()
{
    stopSyncBundle();
    if (m_syncTimer->isActive()) {
        m_syncTimer->stop();
        qDebug() << "RadioController: Sync schedule stopped";
    }
}

QTime RadioController::calculateNextWindowStart(const QString &startTime)
{
    QTime target = QTime::fromString(startTime, "HH:mm");
    if (!target.isValid()) {
        qWarning() << "RadioController: Invalid start time" << startTime << ", using 00:00";
        target = QTime(0, 0);
    }
    return target;
}

int RadioController::calculateIntervalMs(int hours)
{
    return qBound(1, hours, 24) * 60 * 60 * 1000;
}
