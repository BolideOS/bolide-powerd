#include "radiocontroller.h"
#include "statefile.h"
#include "subsystemcontroller.h"
#include <QDBusConnection>
#include <QDBusReply>
#include <QDBusError>
#include <QDebug>
#include <QSignalBlocker>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>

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
    , m_bleIdle(makeIdleWatch(QStringLiteral("bluetooth"),
                              QStringLiteral("Bluetooth"),
                              QByteArrayLiteral("bolide_ble_idle"),
                              &m_manualBleRequested,
                              &RadioController::setBleState))
    , m_wifiIdle(makeIdleWatch(QStringLiteral("wifi"),
                               QStringLiteral("Wi-Fi"),
                               QByteArrayLiteral("bolide_wifi_idle"),
                               &m_manualWifiRequested,
                               &RadioController::setWifiState))
{
    qDebug() << "RadioController: Initializing radio control subsystem";
    // Queued, so that a retry or a next transition is under way by then.
    if (m_subsystems)
        connect(m_subsystems, &SubsystemController::transitionStateChanged,
                this, [this](bool transitioning) {
            if (transitioning || m_subsystems->isTransitioning())
                return;
            m_bleIdle->noteSettled();
            m_wifiIdle->noteSettled();
        }, Qt::QueuedConnection);
    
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
    m_bleIdle->sync(false);
    m_wifiIdle->sync(false);
    m_bleIdle->noteSettled();
    m_wifiIdle->noteSettled();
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
    if (!openStateFile(file)) {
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
            m_bleIdle->sync(false);
            m_wifiIdle->sync(false);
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
    if (changed) {
        persistAirplaneMode();
        emit airplaneModeChanged(enabled);
    }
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
    m_bleIdle->sync(enabled);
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
    emit bleSwitched(enabled);
    return applied;
}

bool RadioController::setWifiState(bool enabled)
{
    if (!m_subsystems) {
        m_lastSyncError = QStringLiteral("subsystem controller unavailable");
        return false;
    }
    m_manualWifiRequested = enabled;
    m_wifiIdle->sync(enabled);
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

void RadioController::setInstant(bool instant)
{
    if (instant == m_instant)
        return;
    m_instant = instant;
    if (instant)
        emit radioScheduledStart(QStringLiteral("bluetooth"));
    else
        emit radioIdleShutdown(QStringLiteral("bluetooth"));
}

bool RadioController::bleNeedsSession() const
{
    QStringList ignored{QStringLiteral("phone-sync")};
    if (m_instant)
        ignored << QStringLiteral("radio-manual");
    return isBleAvailable() &&
        (!m_subsystems || m_subsystems->isRequiredByOther(
                              QStringLiteral("bluetooth"), ignored));
}

QString RadioController::startScheduledSync(const QString &radio)
{
    const bool ble = radio == QLatin1String("bluetooth");
    if (!ble && radio != QLatin1String("wifi"))
        return QStringLiteral("failed");
    if (m_airplaneMode)
        return QStringLiteral("airplane");
    if (ble ? m_manualBleRequested : m_manualWifiRequested)
        return QStringLiteral("already_on");
    if (!(ble ? setBleState(true) : setWifiState(true)))
        return QStringLiteral("failed");
    emit radioScheduledStart(radio);
    return QStringLiteral("started");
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

RadioIdleWatch *RadioController::makeIdleWatch(
    const QString &subsystem, const QString &label,
    const QByteArray &wakeLockName, const bool *requested,
    bool (RadioController::*setState)(bool))
{
    return new RadioIdleWatch(label, wakeLockName, {
        [requested] { return *requested; },
        [this, subsystem] {
            return m_subsystems &&
                   m_subsystems->isRequiredByOther(
                       subsystem, {QStringLiteral("radio-manual")});
        },
        [this, subsystem, setState] {
            {
                const QSignalBlocker notByTheUser(this);
                (this->*setState)(false);
            }
            emit radioIdleShutdown(subsystem);
        }}, this);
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
    result[QStringLiteral("ble_idle")] = m_bleIdle->diagnostics();
    result[QStringLiteral("wifi_idle")] = m_wifiIdle->diagnostics();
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
