#ifndef RADIOCONTROLLER_H
#define RADIOCONTROLLER_H

#include <QObject>
#include <QTimer>
#include <QDBusInterface>
#include <QTime>
#include <QJsonObject>
#include <functional>
#include "helperprobe.h"
#include "profilemodel.h"

class SubsystemController;

class RadioController : public QObject
{
    Q_OBJECT
    Q_DISABLE_COPY(RadioController)

public:
    explicit RadioController(QObject *parent = nullptr);
    explicit RadioController(SubsystemController *subsystems,
                             QObject *parent = nullptr);
    ~RadioController() override;

    bool applyConfig(const RadioConfig &config);
    RadioConfig currentConfig() const;

    // Individual radio control
    bool setBleState(bool enabled);
    bool setWifiState(bool enabled);
    bool setLteState(const QString &state);
    bool setNfcState(bool enabled);

    // Whether the user (not a profile's sync schedule) asked for the radio.
    bool bleRequested() const { return m_manualBleRequested; }
    bool wifiRequested() const { return m_manualWifiRequested; }

    // A Bluetooth radio the user switched on is switched off again once it
    // has been idle for a while: no device connected, nothing discovering and
    // nothing else (an audio lease) needing it. A running radio keeps the
    // WCNSS subsystem powered, which costs far more than it looks.
    static constexpr int DEFAULT_BLE_IDLE_TIMEOUT_MS = 2 * 60 * 1000;
    static constexpr int DEFAULT_BLE_IDLE_POLL_MS = 15 * 1000;
    using BleActivity = HelperProbe::Activity;
    using BleActivityReport = std::function<void(BleActivity)>;
    using BleActivityProbe = std::function<void(BleActivityReport)>;

    // The helper exits 0 when a device is connected or discovery is running,
    // 1 when neither, anything else when it cannot tell. Without a helper or
    // a probe the idle shutdown is off.
    void setBleActivityHelper(const QString &program);
    void setBleActivityProbe(BleActivityProbe probe);
    void setBleIdleTimeoutMs(int ms);
    void setBleIdlePollMs(int ms);
    // True while something other than the radio itself still needs it.
    void setBleBusyGuard(std::function<bool()> busy);
    // The system suspends the moment nothing holds a wake lock, which would
    // freeze the idle clock with the radio still on. A timed lock under this
    // directory (the kernel's /sys/power) bridges the countdown.
    void setBleWakeLockDirectory(const QString &directory);
    // Cue to look again right away, e.g. when an audio lease ends.
    void bleActivityMayHaveChanged();

    // Airplane mode shuts Wi-Fi, Bluetooth and the modem down whatever the
    // profile or its sync schedule says, and keeps policy from starting them
    // again. The user can still switch a radio on by hand. The flag survives
    // a restart when a state path is set.
    bool setAirplaneMode(bool enabled);
    bool airplaneMode() const { return m_airplaneMode; }
    void setAirplaneStatePath(const QString &path);

    // Sync control
    void triggerSync();
    QJsonObject diagnostics() const;
    bool isBleAvailable() const;
    bool isWifiAvailable() const;
    
    // Sleep mode (set by automation engine)
    void setSleepMode(bool sleeping);
    void syncCompleted();
    void stop();

signals:
    void radioError(const QString &radio, const QString &error);
    void syncTriggered();
    void syncWindowChanged(bool active);
    // The idle shutdown switched the user's Bluetooth request off.
    void bleIdleShutdown();

private slots:
    void onSyncTimer();
    void endSyncWindow();
    void onSubsystemStateChanged(const QString &subsystem,
                                 const QString &state,
                                 const QString &reason);
    void pollBleIdle();

private:
    void setupSyncSchedule(const RadioEntry &bleConfig, const RadioEntry &wifiConfig);
    void stopSyncSchedule();
    QTime calculateNextWindowStart(const QString &startTime);
    int calculateIntervalMs(int hours);
    QString syncSubsystem() const;
    bool beginSyncWindow();
    void startSyncWindow();
    void stopSyncBundle();
    void applyAirplaneDenial();
    void persistAirplaneMode() const;
    void syncBleIdleWatch(bool restartClock);
    void restartBleIdleClock();
    void noteBleBusy(const QString &why);
    bool bleHeldByPolicy() const;
    void onBleProbeResult(quint64 generation, BleActivity activity);
    void shutdownIdleBle(qint64 idleMs);
    void holdBleWakeLock(qint64 ms);
    void releaseBleWakeLock();

    SubsystemController *m_subsystems;
    QDBusInterface *m_bluezAdapter;
    QDBusInterface *m_bluezProperties;
    QDBusInterface *m_connmanManager;
    QDBusInterface *m_connmanTechnology;      // WiFi
    QDBusInterface *m_connmanBtTechnology;    // Bluetooth
    QDBusInterface *m_neardManager;
    
    QTimer *m_syncTimer;
    QTimer *m_syncWindowTimer;
    RadioConfig m_currentConfig;
    RadioConfig m_profileConfig;
    QString m_airplaneStatePath;
    bool m_airplaneMode = false;
    bool m_sleepMode;
    
    // State tracking
    bool m_bluezAvailable;
    bool m_connmanAvailable;
    bool m_neardAvailable;
    bool m_manualBleRequested;
    bool m_manualWifiRequested;
    bool m_syncRequirementRequested;
    bool m_syncWindowActive;
    QString m_syncSubsystem;
    QString m_lastSyncError;

    QTimer m_bleIdleTimer;
    BleActivityProbe m_bleProbe;
    std::function<bool()> m_bleBusy;
    QString m_bleWakeLockDirectory;
    bool m_bleWakeLockHeld = false;
    bool m_bleProbeInFlight = false;
    quint64 m_bleProbeGeneration = 0;
    int m_bleIdleTimeoutMs = DEFAULT_BLE_IDLE_TIMEOUT_MS;
    int m_bleIdlePollMs = DEFAULT_BLE_IDLE_POLL_MS;
    qint64 m_bleIdleSinceMs = -1;
    qint64 m_bleKickUntilMs = 0;
    qint64 m_bleWakeLockUntilMs = 0;
    int m_bleIdleShutdowns = 0;
    QString m_bleLastActivity = QStringLiteral("none");

    friend class TestSubsystems;
};

#endif // RADIOCONTROLLER_H
