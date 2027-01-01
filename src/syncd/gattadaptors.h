/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#ifndef GATTADAPTORS_H
#define GATTADAPTORS_H

#include "gattserver.h"

#include <QDBusAbstractAdaptor>
#include <QDBusMessage>

// What BlueZ calls on the objects of GattServer.

class GattCharacteristicAdaptor : public QDBusAbstractAdaptor
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.bluez.GattCharacteristic1")

public:
    explicit GattCharacteristicAdaptor(GattCharacteristic *characteristic)
        : QDBusAbstractAdaptor(characteristic)
        , m_characteristic(characteristic)
    {
    }

public Q_SLOTS:
    QByteArray ReadValue(const QVariantMap &options,
                         const QDBusMessage &message);
    void WriteValue(const QByteArray &value, const QVariantMap &options,
                    const QDBusMessage &message);
    // BlueZ sends a value only to devices that subscribed to it.
    void StartNotify() { setListener(true); }
    void StopNotify() { setListener(false); }

private:
    void setListener(bool has)
    {
        m_characteristic->m_hasListener = has;
        emit m_characteristic->listenerChanged();
    }

    GattCharacteristic *m_characteristic;
};

class ObjectManagerAdaptor : public QDBusAbstractAdaptor
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.DBus.ObjectManager")

public:
    explicit ObjectManagerAdaptor(GattServer *server)
        : QDBusAbstractAdaptor(server)
        , m_server(server)
    {
    }

public Q_SLOTS:
    BluezObjects GetManagedObjects() { return m_server->objects(); }

private:
    GattServer *m_server;
};

class AdvertisementAdaptor : public QDBusAbstractAdaptor
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.bluez.LEAdvertisement1")
    Q_PROPERTY(QString Type READ type)
    Q_PROPERTY(QStringList ServiceUUIDs READ serviceUuids)
    Q_PROPERTY(QString LocalName READ localName)
    Q_PROPERTY(bool Discoverable READ discoverable)

public:
    AdvertisementAdaptor(const QString &uuid, const GattServer *server,
                         QObject *parent)
        : QDBusAbstractAdaptor(parent)
        , m_server(server)
        , m_uuid(uuid)
    {
    }

    QString type() const { return QStringLiteral("peripheral"); }
    QStringList serviceUuids() const { return {m_uuid}; }
    // It goes in the scan response, which holds 29 bytes of it. BlueZ leaves
    // out an empty one.
    QString localName() const { return m_server->advertisedName().left(29); }
    bool discoverable() const { return true; }

public Q_SLOTS:
    void Release() {}

private:
    const GattServer *m_server;
    QString m_uuid;
};

#endif // GATTADAPTORS_H
