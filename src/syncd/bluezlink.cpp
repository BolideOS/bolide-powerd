/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "bluezlink.h"

#include "hcilinks.h"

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
const QString kPairable = QStringLiteral("Pairable");
const QString kPaired = QStringLiteral("Paired");
const QString kAddress = QStringLiteral("Address");
// Audio sink and heart rate.
const QStringList kAccessories{
    QStringLiteral("0000110b-0000-1000-8000-00805f9b34fb"),
    QStringLiteral("0000180d-0000-1000-8000-00805f9b34fb")};
// BlueZ answers at once; a hung one must not keep the sync from ending.
constexpr int kTimeoutMs = 5000;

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
    , m_connectedByWatch(isConnectedByWatch)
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
    load();
}

void BluezLink::load()
{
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

void BluezLink::publish(Pairing pairing, bool quiet)
{
    m_quiet = quiet;
    m_pairing = pairing;
    set(QStringLiteral("Powered"), true, [this] {
        if (m_pairing == Pairing::Keep)
            registerServices();
        else
            setPairable(false, [this] { registerServices(); });
    });
}

void BluezLink::registerServices()
{
    call(m_adapter, kGattManager, QStringLiteral("RegisterApplication"),
         {QVariant::fromValue(QDBusObjectPath(m_server->rootPath())),
          QVariantMap()},
         [this](const QDBusMessage &reply) {
        if (succeeded(reply))
            advertise(m_server->advertisementPaths().mid(0, m_quiet ? 1 : -1),
                      false);
        else
            emit failed();
    });
}

void BluezLink::close(const QString &device, std::function<void()> done)
{
    const auto restore = [this, done] {
        m_pairing = Pairing::Keep;
        if (m_pairableChanged)
            set(kPairable, true, done);
        else
            done();
    };
    if (device.isEmpty())
        restore();
    else
        call(device, kDevice, QStringLiteral("Disconnect"), {},
             [restore](const QDBusMessage &) { restore(); });
}

QString BluezLink::address(const QString &device) const
{
    return m_devices.value(device).value(kAddress).toString();
}

bool BluezLink::isPaired(const QString &device) const
{
    return m_devices.value(device).value(kPaired).toBool();
}

void BluezLink::confirmUnpaired(const QString &address,
                                std::function<void()> confirmed)
{
    // BlueZ loads its devices, and removes them with the adapter, in one go. It
    // answers after that, or not at all if it is ending.
    call(QStringLiteral("/"), kObjectManager,
         QStringLiteral("GetManagedObjects"), {},
         [address, confirmed](const QDBusMessage &reply) {
        if (!succeeded(reply))
            return;
        const BluezObjects objects =
            qdbus_cast<BluezObjects>(reply.arguments().value(0));
        bool hasAdapter = false;
        for (const BluezInterfaces &interfaces : objects) {
            hasAdapter = hasAdapter || interfaces.contains(kAdapter);
            const QVariantMap device = interfaces.value(kDevice);
            if (device.value(kAddress).toString() == address &&
                device.value(kPaired).toBool())
                return;
        }
        if (hasAdapter)
            confirmed();
    });
}

bool BluezLink::hasOtherListener(const QString &device) const
{
    for (auto it = m_devices.cbegin(); it != m_devices.cend(); ++it) {
        if (it.key() == device || !it->value(kConnected).toBool())
            continue;
        const QStringList services =
            it->value(QStringLiteral("UUIDs")).toStringList();
        bool accessory = false;
        for (const QString &uuid : kAccessories)
            accessory = accessory || services.contains(uuid);
        if (!accessory || !m_connectedByWatch(address(it.key())))
            return true;
    }
    return false;
}

void BluezLink::onInterfacesAdded(const QDBusObjectPath &path,
                                  const BluezInterfaces &interfaces)
{
    if (interfaces.contains(kDevice))
        addObject(path.path(), interfaces);
    // It is announced before its devices.
    else if (m_adapter.isEmpty() && interfaces.contains(kAdapter))
        load();
}

void BluezLink::onInterfacesRemoved(const QDBusObjectPath &path,
                                    const QStringList &interfaces)
{
    if (!interfaces.contains(kDevice) || !m_devices.contains(path.path()))
        return;
    const QString address = m_devices.take(path.path())
                                .value(kAddress).toString();
    emit deviceDisconnected(path.path());
    emit maybeUnpaired(address);
}

void BluezLink::onPropertiesChanged(const QDBusMessage &message)
{
    const QString interface = message.arguments().value(0).toString();
    const QVariantMap changed =
        qdbus_cast<QVariantMap>(message.arguments().value(1));
    if (message.path() == m_adapter && interface == kAdapter) {
        for (auto it = changed.cbegin(); it != changed.cend(); ++it)
            m_adapterProperties.insert(it.key(), it.value());
        // BlueZ allows pairing by itself when the shell's prompt registers.
        if (m_pairing == Pairing::Off && changed.value(kPairable).toBool())
            setPairable(false, [] {});
        return;
    }
    const auto device = m_devices.find(message.path());
    if (device == m_devices.end() || interface != kDevice)
        return;
    for (auto it = changed.cbegin(); it != changed.cend(); ++it)
        device->insert(it.key(), it.value());
    if (changed.value(kPaired).toBool())
        emit devicePaired(message.path());
    else if (changed.contains(kPaired))
        emit maybeUnpaired(address(message.path()));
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
        if (!isPaired(path))
            emit maybeUnpaired(address(path));
    }
    if (m_adapter.isEmpty() && interfaces.contains(kAdapter) &&
        interfaces.contains(kGattManager) &&
        interfaces.contains(kAdvertisingManager)) {
        m_adapter = path;
        m_adapterProperties = interfaces.value(kAdapter);
        emit ready();
    }
}

void BluezLink::setPairable(bool on, std::function<void()> next)
{
    if (m_adapterProperties.value(kPairable).toBool() != on)
        m_pairableChanged = true;
    set(kPairable, on, std::move(next));
}

void BluezLink::set(const QString &property, bool on,
                    std::function<void()> next)
{
    if (m_adapterProperties.value(property).toBool() == on) {
        next();
        return;
    }
    // Registering says whether it worked.
    call(m_adapter, kProperties, QStringLiteral("Set"),
         {kAdapter, property, QVariant::fromValue(QDBusVariant(on))},
         [this, property, on, next](const QDBusMessage &reply) {
        if (succeeded(reply))
            m_adapterProperties.insert(property, on);
        next();
    });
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
        new QDBusPendingCallWatcher(
            m_bus.asyncCall(message, kTimeoutMs), this);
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
