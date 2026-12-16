#ifndef RADIOCONTROLLER_H
#define RADIOCONTROLLER_H

#include <QObject>
#include <QTimer>
#include <QDBusInterface>
#include <QTime>
#include <QJsonObject>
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
    QString syncSubsystem() const;
    bool beginSyncWindow();
    void startSyncWindow();
    void stopSyncBundle();
    void applyAirplaneDenial();
    void persistAirplaneMode() const;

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
};

#endif // RADIOCONTROLLER_H
