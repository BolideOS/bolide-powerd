#ifndef MCEDISPLAYADAPTER_H
#define MCEDISPLAYADAPTER_H

#include "displaybackend.h"

#include <QDBusConnection>
#include <QDBusVariant>
#include <QDBusServiceWatcher>
#include <QHash>
#include <QObject>
#include <QTimer>
#include <QVariant>

class QDBusPendingCallWatcher;

class DBusMceDisplayAdapter final : public DisplayBackend
{
    Q_OBJECT

public:
    explicit DBusMceDisplayAdapter(QObject *parent = nullptr);
    DBusMceDisplayAdapter(const QDBusConnection &bus, QObject *parent);

    bool available() const override;
    quint64 queryDisplayState() override;
    quint64 getConfig(const QString &key) override;
    quint64 setConfig(
        const QString &key, const QVariant &value) override;
    quint64 requestDisplayState(const QString &state) override;

private slots:
    void onServiceOwnerChanged(
        const QString &service, const QString &oldOwner,
        const QString &newOwner);
    void onNameHasOwnerFinished();
    void onCallFinished(QDBusPendingCallWatcher *watcher);
    void onDisplayStateSignal(const QString &state);
    void onConfigChangeSignal(
        const QString &path, const QDBusVariant &value);
    void checkServiceOwner();

private:
    quint64 call(
        const QString &method,
        const QVariantList &arguments = QVariantList());
    void setAvailable(bool available);
    void scheduleOwnerCheck();

    QDBusConnection m_bus;
    QDBusServiceWatcher m_serviceWatcher;
    QTimer m_ownerCheckTimer;
    QHash<QDBusPendingCallWatcher *, quint64> m_pendingCalls;
    quint64 m_nextRequestId;
    bool m_available;
    bool m_ownerCheckPending;
};

#endif // MCEDISPLAYADAPTER_H
