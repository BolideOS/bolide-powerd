#ifndef RADIOCONTROLLER_H
#define RADIOCONTROLLER_H

#include <QObject>
#include <QTimer>
#include <QDBusInterface>
#include <QTime>
#include <QJsonObject>
#include "profilemodel.h"
#include "radioidlewatch.h"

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
    // An instant sync counts as well: it is the user's choice, and the switch
    // in the settings can end it.
    bool bleRequested() const { return m_manualBleRequested || m_instant; }
    bool wifiRequested() const { return m_manualWifiRequested; }

    // A radio the user switched on is switched off again once it has been
    // idle for a while. Each radio has its own watch, configured with a
    // helper that says whether the radio is in use.
    RadioIdleWatch &bleIdle() { return *m_bleIdle; }
    RadioIdleWatch &wifiIdle() { return *m_wifiIdle; }

    // Switches a radio ("bluetooth" or "wifi") on for a scheduled sync as
    // the user's own request, so the idle watch turns it off again. Returns
    // "started", "already_on", "airplane" or "failed"; airplane mode keeps
    // the schedule from starting anything.
    QString startScheduledSync(const QString &radio);

    // An instant sync has Bluetooth on, through its own requirement.
    void setInstant(bool instant);
    // Whether Bluetooth is on for something a user's session is needed for.
    // A sync says that for itself, and while an instant one keeps Bluetooth on
    // anyway, the switch in the settings says nothing.
    bool bleNeedsSession() const;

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
    // The radio of the profile's own sync window, "bluetooth" or "wifi".
    QString syncSubsystem() const;
    void stop();

signals:
    void airplaneModeChanged(bool enabled);
    // Bluetooth was switched on or off by hand or by the off schedule, also
    // when it was so already.
    void bleSwitched(bool enabled);
    void radioError(const QString &radio, const QString &error);
    void syncTriggered();
    void syncWindowChanged(bool active);
    // The idle shutdown switched the user's request for a radio ("bluetooth"
    // or "wifi") off.
    void radioIdleShutdown(const QString &subsystem);
    // A scheduled sync switched the user's request for a radio on.
    void radioScheduledStart(const QString &subsystem);

private slots:
    void onSyncTimer();
    void endSyncWindow();
    void onSubsystemStateChanged(const QString &subsystem,
                                 const QString &state,
                                 const QString &reason);

private:
    void setupSyncSchedule(const RadioEntry &bleConfig, const RadioEntry &wifiConfig);
    void stopSyncSchedule();
    QTime calculateNextWindowStart(const QString &startTime);
    int calculateIntervalMs(int hours);
    bool beginSyncWindow();
    void startSyncWindow();
    void stopSyncBundle();
    void applyAirplaneDenial();
    void persistAirplaneMode() const;
    RadioIdleWatch *makeIdleWatch(const QString &subsystem,
                                  const QString &label,
                                  const QByteArray &wakeLockName,
                                  const bool *requested,
                                  bool (RadioController::*setState)(bool));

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
    bool m_instant = false;
    bool m_syncRequirementRequested;
    bool m_syncWindowActive;
    QString m_syncSubsystem;
    QString m_lastSyncError;

    RadioIdleWatch *m_bleIdle;
    RadioIdleWatch *m_wifiIdle;

    friend class TestSubsystems;
};

#endif // RADIOCONTROLLER_H
