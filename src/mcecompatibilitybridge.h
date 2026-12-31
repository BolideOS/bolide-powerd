#ifndef MCECOMPATIBILITYBRIDGE_H
#define MCECOMPATIBILITYBRIDGE_H

#include <QDBusConnection>
#include <QDBusVirtualObject>
#include <QHash>
#include <QJsonObject>
#include <QSet>
#include <QVariantMap>

class BatteryMonitor;
class DisplayBrightness;
class DisplayController;
class RadioController;

class MceCompatibilityBridge final : public QDBusVirtualObject
{
    Q_OBJECT

public:
    MceCompatibilityBridge(
        const QDBusConnection &bus, DisplayController *display,
        BatteryMonitor *battery, RadioController *radios,
        QObject *parent = nullptr,
        QString wakeLockDirectory = QStringLiteral("/sys/power"));
    ~MceCompatibilityBridge() override;

    // Optional: serves display_brightness and keeps the backlight lit.
    void setBrightness(DisplayBrightness *brightness);

    bool start();
    void stop();
    bool active() const;
    QJsonObject diagnostics() const;
    void notePhysicalWakeInput();

    QString introspect(const QString &path) const override;
    bool handleMessage(
        const QDBusMessage &message,
        const QDBusConnection &connection) override;

private slots:
    void onDisplayStateChanged();
    void onDisplayOperationFinished(
        quint64 operationId, const QJsonObject &result);
    void onBatteryChanged();
    void onChargerConnectedChanged(bool connected);
    void onTimedWakeup();
    void onTimedNextBootupEvent(
        int nextBootEvent, int nextNonBootEvent,
        const QDBusMessage &message);
    void onClientOwnerChanged(
        const QString &name, const QString &oldOwner,
        const QString &newOwner);

private:
    static QString requestPath();
    static QString signalPath();
    static QString serviceName();
    bool ownsPowerdService() const;
    bool handleRequest(
        const QDBusMessage &message,
        const QDBusConnection &connection);
    bool reply(
        const QDBusMessage &message,
        const QDBusConnection &connection,
        const QVariantList &arguments = QVariantList());
    bool error(
        const QDBusMessage &message,
        const QDBusConnection &connection,
        const QString &name, const QString &detail);
    QString keyArgument(const QVariant &argument) const;
    QVariant valueArgument(const QVariant &argument) const;
    QVariant configValue(const QString &key) const;
    bool setConfigValue(const QString &key, const QVariant &value,
                        const QString &sender);
    QVariantMap configValues() const;
    QString displayStatus() const;
    QString batteryStatus() const;
    QString batteryState() const;
    QString chargerState() const;
    QString chargerType() const;
    QString cableState() const;
    quint32 radioStates() const;
    bool requestRadioChange(quint32 values, quint32 mask);
    void emitSignal(
        const QString &name, const QVariantList &arguments);
    void publishBatteryState();
    void showChargerNotice();
    void beginDisplayLease(
        const QString &owner, const QString &purpose, int ttlMs);
    void endDisplayLease(const QString &owner);
    bool acquireTimedWakeLock(const QString &source, int timeoutMs = 60000);
    bool setCpuKeepalive(const QString &sender, const QString &context,
                         bool start);
    void clearCpuKeepaliveOwner(const QString &sender);
    void clearAlarmQueueOwner(const QString &sender);
    void clearDisplayLeaseOwner(const QString &sender);
    QString leaseOwnerForSender(
        const QString &sender, const QString &purpose) const;

    QDBusConnection m_bus;
    DisplayController *m_display = nullptr;
    BatteryMonitor *m_battery = nullptr;
    RadioController *m_radios = nullptr;
    DisplayBrightness *m_brightness = nullptr;
    QString m_wakeLockDirectory;
    QVariantMap m_config;
    QString m_lastBatteryStatus;
    QString m_lastBatteryState;
    QString m_lastChargerState;
    QString m_lastChargerType;
    QString m_lastCableState;
    int m_lastBatteryLevel = -1;
    QString m_tklockMode = QStringLiteral("locked");
    QHash<quint64, QString> m_pendingLeaseOwners;
    QHash<QString, QString> m_leaseIds;
    QSet<QString> m_releaseRequested;
    QSet<QString> m_alarmQueueOwners;
    QHash<QString, QHash<QString, qint64>> m_cpuKeepaliveSessions;
    bool m_active = false;
    int m_wakeLockAcquisitions = 0;
    int m_wakeLockFailures = 0;
    QString m_wakeLockFailure;
    friend class TestMceCompatibilityBridge;
};

#endif
