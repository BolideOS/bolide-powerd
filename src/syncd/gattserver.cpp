/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "gattserver.h"
#include "gattadaptors.h"

#include <QDBusMetaType>

namespace {

const QString kRoot = QStringLiteral("/org/bolideos/syncd");
const QString kCharacteristic =
    QStringLiteral("org.bluez.GattCharacteristic1");

} // namespace

GattCharacteristic::GattCharacteristic(const QDBusConnection &bus,
                                       const QString &path,
                                       const QString &uuid,
                                       const QStringList &flags,
                                       QObject *parent)
    : QObject(parent)
    , m_bus(bus)
    , m_path(path)
    , m_uuid(uuid)
    , m_flags(flags)
{
    new GattCharacteristicAdaptor(this);
    m_bus.registerObject(m_path, this);
}

void GattCharacteristic::notify(const QByteArray &value)
{
    // To BlueZ only. A broadcast would show the data to every program.
    QDBusMessage signal = QDBusMessage::createTargetedSignal(
        QStringLiteral("org.bluez"), m_path,
        QStringLiteral("org.freedesktop.DBus.Properties"),
        QStringLiteral("PropertiesChanged"));
    signal << kCharacteristic
           << QVariantMap{{QStringLiteral("Value"), value}} << QStringList();
    m_bus.send(signal);
}

QVariantMap GattCharacteristic::properties(const QString &servicePath) const
{
    return {
        {QStringLiteral("UUID"), m_uuid},
        {QStringLiteral("Service"),
         QVariant::fromValue(QDBusObjectPath(servicePath))},
        {QStringLiteral("Flags"), m_flags}};
}

static GattCharacteristic::Request requestOf(const QVariantMap &options)
{
    return {options.value(QStringLiteral("device"))
                .value<QDBusObjectPath>().path(),
            options.value(QStringLiteral("mtu")).toInt()};
}

void GattCharacteristicAdaptor::WriteValue(const QByteArray &value,
                                           const QVariantMap &options,
                                           const QDBusMessage &message)
{
    const GattCharacteristic::Request request = requestOf(options);
    const bool whole = options.value(QStringLiteral("offset")).toInt() == 0;
    const bool accepted = whole && m_characteristic->m_accept &&
        m_characteristic->m_accept(request);
    message.setDelayedReply(true);
    m_characteristic->m_bus.send(
        accepted ? message.createReply()
                 : message.createErrorReply(
                       whole ? QStringLiteral("org.bluez.Error.NotPermitted")
                             : QStringLiteral("org.bluez.Error.InvalidOffset"),
                       QString()));
    if (accepted)
        m_characteristic->m_receive(value);
}

QByteArray GattCharacteristicAdaptor::ReadValue(const QVariantMap &options,
                                                const QDBusMessage &message)
{
    if (m_characteristic->m_reader &&
        m_characteristic->m_accept(requestOf(options)))
        return m_characteristic->m_reader().mid(
            options.value(QStringLiteral("offset")).toInt());
    message.setDelayedReply(true);
    m_characteristic->m_bus.send(message.createErrorReply(
        QStringLiteral("org.bluez.Error.NotPermitted"), QString()));
    return QByteArray();
}

GattServer::GattServer(const QDBusConnection &bus, QObject *parent)
    : QObject(parent)
    , m_bus(bus)
{
    qDBusRegisterMetaType<BluezInterfaces>();
    qDBusRegisterMetaType<BluezObjects>();
    new ObjectManagerAdaptor(this);
    m_bus.registerObject(kRoot, this);
}

GattServer::~GattServer()
{
    m_bus.unregisterObject(kRoot, QDBusConnection::UnregisterTree);
}

void GattServer::addService(const QString &uuid)
{
    const int index = m_services.size();
    m_services.append({QStringLiteral("%1/service%2").arg(kRoot).arg(index),
                       uuid, {}});
    const QString path =
        QStringLiteral("%1/advertisement%2").arg(kRoot).arg(index);
    auto *object = new QObject(this);
    new AdvertisementAdaptor(uuid, this, object);
    m_bus.registerObject(path, object);
    m_advertisements.append(path);
}

GattCharacteristic *GattServer::addCharacteristic(const QString &uuid,
                                                  const QStringList &flags)
{
    Service &service = m_services.last();
    auto *characteristic = new GattCharacteristic(
        m_bus,
        QStringLiteral("%1/char%2").arg(service.path)
            .arg(service.characteristics.size()),
        uuid, flags, this);
    service.characteristics.append(characteristic);
    return characteristic;
}

void GattServer::refreshAdvertisement()
{
    // BlueZ does that for any property, changed or not.
    QDBusMessage signal = QDBusMessage::createTargetedSignal(
        QStringLiteral("org.bluez"), m_advertisements.first(),
        QStringLiteral("org.freedesktop.DBus.Properties"),
        QStringLiteral("PropertiesChanged"));
    signal << QStringLiteral("org.bluez.LEAdvertisement1")
           << QVariantMap{{QStringLiteral("Discoverable"), true}}
           << QStringList();
    m_bus.send(signal);
}

QString GattServer::rootPath() const
{
    return kRoot;
}

BluezObjects GattServer::objects() const
{
    BluezObjects objects;
    for (const Service &service : m_services) {
        objects.insert(
            QDBusObjectPath(service.path),
            {{QStringLiteral("org.bluez.GattService1"),
              {{QStringLiteral("UUID"), service.uuid},
               {QStringLiteral("Primary"), true}}}});
        for (const GattCharacteristic *characteristic :
             service.characteristics)
            objects.insert(
                QDBusObjectPath(characteristic->path()),
                {{kCharacteristic,
                  characteristic->properties(service.path)}});
    }
    return objects;
}
