/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "bluezlink.h"

#include <QDBusArgument>
#include <QDBusPendingCallWatcher>
#include <QDBusVariant>
#include <QDebug>

namespace {

const QString kService = QStringLiteral("org.bluez");
const QString kObjectManager =
    QStringLiteral("org.freedesktop.DBus.ObjectManager");
const QString kProperties = QStringLiteral("org.freedesktop.DBus.Properties");
const QString kAdapter = QStringLiteral("org.bluez.Adapter1");
const QString kDevice = QStringLiteral("org.bluez.Device1");
const QString kGattManager = QStringLiteral("org.bluez.GattManager1");
const QString kAdvertisingManager =
    QStringLiteral("org.bluez.LEAdvertisingManager1");
const QString kConnected = QStringLiteral("Connected");

bool succeeded(const QDBusMessage &reply)
{
    return reply.type() == QDBusMessage::ReplyMessage;
}

} // namespace

BluezLink::BluezLink(const QDBusConnection &bus, GattServer *server,
                     QObject *parent)
    : QObject(parent)
    , m_bus(bus)
    , m_server(server)
    , m_watcher(kService, bus, QDBusServiceWatcher::WatchForUnregistration)
{
    connect(&m_watcher, &QDBusServiceWatcher::serviceUnregistered,
            this, &BluezLink::failed);
}

void BluezLink::start()
{
    m_bus.connect(kService, QString(), kObjectManager,
                  QStringLiteral("InterfacesAdded"), this,
                  SLOT(onInterfacesAdded(QDBusObjectPath, BluezInterfaces)));
    m_bus.connect(kService, QString(), kObjectManager,
                  QStringLiteral("InterfacesRemoved"), this,
                  SLOT(onInterfacesRemoved(QDBusObjectPath, QStringList)));
    m_bus.connect(kService, QString(), kProperties,
                  QStringLiteral("PropertiesChanged"), this,
                  SLOT(onPropertiesChanged(QDBusMessage)));
    call(QStringLiteral("/"), kObjectManager,
         QStringLiteral("GetManagedObjects"), {},
         [this](const QDBusMessage &reply) {
        if (!succeeded(reply)) {
            emit failed();
            return;
        }
        const BluezObjects objects =
            qdbus_cast<BluezObjects>(reply.arguments().value(0));
        // The devices first: ready() may be about them.
        for (auto it = objects.cbegin(); it != objects.cend(); ++it) {
            if (it.value().contains(kDevice))
                addObject(it.key().path(), it.value());
        }
        for (auto it = objects.cbegin(); it != objects.cend(); ++it) {
            if (!it.value().contains(kDevice))
                addObject(it.key().path(), it.value());
        }
    });
}

void BluezLink::publish()
{
    switchOn(QStringLiteral("Powered"), [this] {
        switchOn(QStringLiteral("Pairable"), [this] {
            call(m_adapter, kGattManager,
                 QStringLiteral("RegisterApplication"),
                 {QVariant::fromValue(QDBusObjectPath(m_server->rootPath())),
                  QVariantMap()},
                 [this](const QDBusMessage &reply) {
                if (succeeded(reply))
                    advertise(m_server->advertisementPaths(), false);
                else
                    emit failed();
            });
        });
    });
}

QString BluezLink::address(const QString &device) const
{
    return m_devices.value(device).value(QStringLiteral("Address")).toString();
}

QStringList BluezLink::pairedAddresses() const
{
    QStringList addresses;
    for (const QVariantMap &device : m_devices) {
        if (device.value(QStringLiteral("Paired")).toBool())
            addresses.append(
                device.value(QStringLiteral("Address")).toString());
    }
    return addresses;
}

void BluezLink::onInterfacesAdded(const QDBusObjectPath &path,
                                  const BluezInterfaces &interfaces)
{
    addObject(path.path(), interfaces);
}

void BluezLink::onInterfacesRemoved(const QDBusObjectPath &path,
                                    const QStringList &interfaces)
{
    if (interfaces.contains(kDevice) && m_devices.remove(path.path()) > 0)
        emit deviceDisconnected(path.path());
}

void BluezLink::onPropertiesChanged(const QDBusMessage &message)
{
    const auto device = m_devices.find(message.path());
    if (device == m_devices.end() ||
        message.arguments().value(0).toString() != kDevice)
        return;
    const QVariantMap changed =
        qdbus_cast<QVariantMap>(message.arguments().value(1));
    for (auto it = changed.cbegin(); it != changed.cend(); ++it)
        device->insert(it.key(), it.value());
    if (!changed.contains(kConnected))
        return;
    if (changed.value(kConnected).toBool())
        emit deviceConnected(message.path());
    else
        emit deviceDisconnected(message.path());
}

void BluezLink::addObject(const QString &path,
                          const BluezInterfaces &interfaces)
{
    if (interfaces.contains(kDevice)) {
        m_devices.insert(path, interfaces.value(kDevice));
        if (m_devices.value(path).value(kConnected).toBool())
            emit deviceConnected(path);
    }
    if (m_adapter.isEmpty() && interfaces.contains(kAdapter) &&
        interfaces.contains(kGattManager) &&
        interfaces.contains(kAdvertisingManager)) {
        m_adapter = path;
        m_adapterProperties = interfaces.value(kAdapter);
        emit ready();
    }
}

void BluezLink::switchOn(const QString &property, std::function<void()> next)
{
    if (m_adapterProperties.value(property).toBool()) {
        next();
        return;
    }
    // Registering says whether it worked.
    call(m_adapter, kProperties, QStringLiteral("Set"),
         {kAdapter, property, QVariant::fromValue(QDBusVariant(true))},
         [next](const QDBusMessage &) { next(); });
}

void BluezLink::advertise(const QStringList &paths, bool anyAccepted)
{
    if (paths.isEmpty()) {
        if (!anyAccepted)
            emit failed();
        return;
    }
    call(m_adapter, kAdvertisingManager,
         QStringLiteral("RegisterAdvertisement"),
         {QVariant::fromValue(QDBusObjectPath(paths.first())), QVariantMap()},
         [this, paths, anyAccepted](const QDBusMessage &reply) {
        // A phone finds every service through any of them.
        advertise(paths.mid(1), anyAccepted || succeeded(reply));
    });
}

void BluezLink::call(const QString &path, const QString &interface,
                     const QString &method, const QVariantList &arguments,
                     Handler handler)
{
    QDBusMessage message =
        QDBusMessage::createMethodCall(kService, path, interface, method);
    message.setArguments(arguments);
    auto *watcher =
        new QDBusPendingCallWatcher(m_bus.asyncCall(message), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [method, handler](QDBusPendingCallWatcher *finished) {
        finished->deleteLater();
        const QDBusMessage reply = finished->reply();
        if (!succeeded(reply))
            qWarning().noquote() << "BlueZ:" << method << "failed,"
                                 << reply.errorName() << reply.errorMessage();
        handler(reply);
    });
}
