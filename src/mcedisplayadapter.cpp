#include "mcedisplayadapter.h"

#include <QDBusArgument>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusReply>
#include <QDBusVariant>
#include <QDebug>

namespace {

const auto kMceService = QStringLiteral("com.nokia.mce");
const auto kMceRequestPath = QStringLiteral("/com/nokia/mce/request");
const auto kMceSignalPath = QStringLiteral("/com/nokia/mce/signal");
const auto kMceRequestInterface = QStringLiteral("com.nokia.mce.request");
const auto kMceSignalInterface = QStringLiteral("com.nokia.mce.signal");

const QHash<QString, QString> kConfigPaths{
    {QStringLiteral("aod"),
     QStringLiteral("/system/osso/dsm/display/use_low_power_mode")},
    {QStringLiteral("tilt"),
     QStringLiteral("/system/osso/dsm/display/wrist_sensor_enabled")},
    {QStringLiteral("tap"),
     QStringLiteral("/system/osso/dsm/powerkey/actions_gesture4")},
    {QStringLiteral("blank"),
     QStringLiteral("/system/osso/dsm/display/inhibit_blank_mode")},
};

} // namespace

DBusMceDisplayAdapter::DBusMceDisplayAdapter(QObject *parent)
    : DBusMceDisplayAdapter(QDBusConnection::systemBus(), parent)
{
}

DBusMceDisplayAdapter::DBusMceDisplayAdapter(
    const QDBusConnection &bus, QObject *parent)
    : DisplayBackend(parent)
    , m_bus(bus)
    , m_serviceWatcher(
          kMceService, m_bus,
          QDBusServiceWatcher::WatchForOwnerChange, this)
    , m_ownerCheckTimer(this)
    , m_nextRequestId(0)
    , m_available(false)
    , m_ownerCheckPending(false)
{
    connect(
        &m_serviceWatcher,
        &QDBusServiceWatcher::serviceOwnerChanged,
        this, &DBusMceDisplayAdapter::onServiceOwnerChanged);
    m_ownerCheckTimer.setSingleShot(true);
    m_ownerCheckTimer.setInterval(1000);
    m_ownerCheckTimer.setTimerType(Qt::CoarseTimer);
    connect(&m_ownerCheckTimer, &QTimer::timeout,
            this, &DBusMceDisplayAdapter::checkServiceOwner);

    m_bus.connect(
        kMceService, kMceSignalPath, kMceSignalInterface,
        QStringLiteral("display_status_ind"),
        QStringLiteral("s"), this,
        SLOT(onDisplayStateSignal(QString)));
    m_bus.connect(
        kMceService, kMceSignalPath, kMceSignalInterface,
        QStringLiteral("config_change_ind"),
        QStringLiteral("sv"), this,
        SLOT(onConfigChangeSignal(QString,QDBusVariant)));

    checkServiceOwner();
}

bool DBusMceDisplayAdapter::available() const
{
    return m_available;
}

quint64 DBusMceDisplayAdapter::queryDisplayState()
{
    return call(QStringLiteral("get_display_status"));
}

quint64 DBusMceDisplayAdapter::getConfig(const QString &key)
{
    const QString path = kConfigPaths.value(key);
    if (path.isEmpty())
        return 0;
    return call(
        QStringLiteral("get_config"),
        QVariantList{QVariant::fromValue(QDBusObjectPath(path))});
}

quint64 DBusMceDisplayAdapter::setConfig(
    const QString &key, const QVariant &value)
{
    const QString path = kConfigPaths.value(key);
    if (path.isEmpty())
        return 0;
    return call(
        QStringLiteral("set_config"),
        QVariantList{
            QVariant::fromValue(QDBusObjectPath(path)),
            QVariant::fromValue(QDBusVariant(value))});
}

quint64 DBusMceDisplayAdapter::requestDisplayState(const QString &state)
{
    QString method;
    if (state == QLatin1String("on")) {
        method = QStringLiteral("req_display_state_on");
    } else if (state == QLatin1String("off")) {
        method = QStringLiteral("req_display_state_off");
    } else if (state == QLatin1String("lpm")) {
        method = QStringLiteral("req_display_state_lpm");
    } else {
        return 0;
    }
    return call(method);
}

void DBusMceDisplayAdapter::onServiceOwnerChanged(
    const QString &service, const QString &oldOwner,
    const QString &newOwner)
{
    if (service != kMceService)
        return;
    if (!oldOwner.isEmpty() && !newOwner.isEmpty()) {
        setAvailable(false);
        setAvailable(true);
        return;
    }
    setAvailable(!newOwner.isEmpty());
    if (newOwner.isEmpty())
        scheduleOwnerCheck();
}

void DBusMceDisplayAdapter::checkServiceOwner()
{
    if (m_ownerCheckPending)
        return;
    m_ownerCheckPending = true;
    const QDBusMessage message = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.DBus"),
        QStringLiteral("/org/freedesktop/DBus"),
        QStringLiteral("org.freedesktop.DBus"),
        QStringLiteral("NameHasOwner"));
    QDBusMessage request = message;
    request.setArguments(QVariantList{kMceService});
    auto *watcher = new QDBusPendingCallWatcher(
        m_bus.asyncCall(request), this);
    connect(watcher, &QDBusPendingCallWatcher::finished,
            this, &DBusMceDisplayAdapter::onNameHasOwnerFinished);
}

void DBusMceDisplayAdapter::onNameHasOwnerFinished()
{
    auto *watcher =
        qobject_cast<QDBusPendingCallWatcher *>(sender());
    if (!watcher)
        return;
    m_ownerCheckPending = false;
    QDBusPendingReply<bool> reply = *watcher;
    watcher->deleteLater();
    if (reply.isError()) {
        setAvailable(false);
        scheduleOwnerCheck();
        return;
    }
    setAvailable(reply.value());
    if (!reply.value())
        scheduleOwnerCheck();
}

void DBusMceDisplayAdapter::onCallFinished(
    QDBusPendingCallWatcher *watcher)
{
    const auto it = m_pendingCalls.find(watcher);
    if (it == m_pendingCalls.end()) {
        watcher->deleteLater();
        return;
    }
    const quint64 requestId = it.value();
    m_pendingCalls.erase(it);
    const QDBusMessage reply = watcher->reply();
    watcher->deleteLater();

    if (reply.type() == QDBusMessage::ErrorMessage) {
        emit operationFinished(
            requestId, false, QVariant(), reply.errorMessage());
        return;
    }
    const QVariantList arguments = reply.arguments();
    if (arguments.isEmpty()) {
        emit operationFinished(requestId, true, QVariant(), QString());
        return;
    }
    QVariant value = arguments.first();
    if (value.userType() == qMetaTypeId<QDBusVariant>())
        value = value.value<QDBusVariant>().variant();
    emit operationFinished(requestId, true, value, QString());
}

void DBusMceDisplayAdapter::onDisplayStateSignal(const QString &state)
{
    if (m_available)
        emit displayStateChanged(state);
}

void DBusMceDisplayAdapter::onConfigChangeSignal(
    const QString &path, const QDBusVariant &value)
{
    const QString key = kConfigPaths.key(path);
    if (m_available && !key.isEmpty())
        emit configChanged(key, value.variant());
}

quint64 DBusMceDisplayAdapter::call(
    const QString &method, const QVariantList &arguments)
{
    if (!m_available)
        return 0;
    QDBusMessage message = QDBusMessage::createMethodCall(
        kMceService, kMceRequestPath,
        kMceRequestInterface, method);
    message.setArguments(arguments);
    const quint64 requestId = ++m_nextRequestId;
    auto *watcher = new QDBusPendingCallWatcher(
        m_bus.asyncCall(message), this);
    m_pendingCalls.insert(watcher, requestId);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            &DBusMceDisplayAdapter::onCallFinished);
    return requestId;
}

void DBusMceDisplayAdapter::setAvailable(bool available)
{
    if (m_available == available)
        return;
    m_available = available;
    if (available)
        m_ownerCheckTimer.stop();
    emit availabilityChanged(available);
}

void DBusMceDisplayAdapter::scheduleOwnerCheck()
{
    if (!m_available && !m_ownerCheckPending &&
        !m_ownerCheckTimer.isActive())
        m_ownerCheckTimer.start();
}
