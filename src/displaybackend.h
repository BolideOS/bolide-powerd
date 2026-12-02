#ifndef DISPLAYBACKEND_H
#define DISPLAYBACKEND_H

#include <QObject>
#include <QString>
#include <QVariant>

class DisplayBackend : public QObject
{
    Q_OBJECT

public:
    using QObject::QObject;

    virtual bool available() const = 0;
    virtual bool supportsInputPolicy() const { return true; }
    virtual QString errorPrefix() const { return QStringLiteral("mce-"); }
    virtual QString unavailableReason() const
    {
        return QStringLiteral("mce-service-unavailable");
    }

    // A nonzero request ID is completed asynchronously, including for errors.
    virtual quint64 queryDisplayState() = 0;
    virtual quint64 requestDisplayState(const QString &state) = 0;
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
