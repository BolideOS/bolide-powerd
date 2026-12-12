#ifndef DISPLAYBACKEND_H
#define DISPLAYBACKEND_H

#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QVariant>

class DisplayBackend : public QObject
{
    Q_OBJECT

public:
    using QObject::QObject;

    struct LowPowerDisplayCapabilities {
        bool known = false;
        bool planeExists = false;
        bool retained = false;
        bool staticContent = false;
        bool privacyMarking = false;
        bool stalenessTracking = false;
        bool atomicSwitch = false;
        QString fault;

        QJsonObject toJson() const
        {
            QJsonObject result;
            result[QStringLiteral("known")] = known;
            result[QStringLiteral("plane_exists")] = planeExists;
            result[QStringLiteral("retained")] = retained;
            result[QStringLiteral("static_content")] = staticContent;
            result[QStringLiteral("privacy_marking")] = privacyMarking;
            result[QStringLiteral("staleness_tracking")] = stalenessTracking;
            result[QStringLiteral("atomic_switch")] = atomicSwitch;
            result[QStringLiteral("fault")] = fault;
            return result;
        }
    };

    virtual bool available() const = 0;
    virtual bool supportsInputPolicy() const { return true; }
    virtual bool supportsDisplayLeases() const
    {
        return supportsInputPolicy();
    }
    virtual bool supportsTouchControl() const
    {
        return supportsInputPolicy();
    }
    virtual LowPowerDisplayCapabilities
    lowPowerDisplayCapabilities() const
    {
        LowPowerDisplayCapabilities capabilities;
        capabilities.fault =
            QStringLiteral("low_power_display_capability_unknown");
        return capabilities;
    }
    virtual QString errorPrefix() const { return QStringLiteral("mce-"); }
    virtual QString unavailableReason() const
    {
        return QStringLiteral("mce-service-unavailable");
    }
    virtual QJsonObject wakeTiming() const { return {}; }

    // A nonzero request ID is completed asynchronously, including for errors.
    virtual quint64 queryDisplayState() = 0;
    virtual quint64 requestDisplayState(const QString &state) = 0;
    virtual quint64 requestDisplayState(
        const QString &state, qint64 physicalInputMonotonicNs,
        qint64 lifecycleRequestMonotonicNs)
    {
        Q_UNUSED(physicalInputMonotonicNs);
        Q_UNUSED(lifecycleRequestMonotonicNs);
        return requestDisplayState(state);
    }
    virtual quint64 getConfig(const QString &key) = 0;
    virtual quint64 setConfig(const QString &key, const QVariant &value) = 0;

signals:
    void availabilityChanged(bool available);
    void operationFinished(quint64 requestId, bool success,
                           const QVariant &value, const QString &error);
    void displayStateChanged(const QString &state);
    void configChanged(const QString &key, const QVariant &value);
};

#endif // DISPLAYBACKEND_H
