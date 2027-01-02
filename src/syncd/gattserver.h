/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#ifndef GATTSERVER_H
#define GATTSERVER_H

#include <QByteArray>
#include <QDBusConnection>
#include <QDBusObjectPath>
#include <QList>
#include <QMap>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariantMap>
#include <functional>

using BluezInterfaces = QMap<QString, QVariantMap>;
using BluezObjects = QMap<QDBusObjectPath, BluezInterfaces>;
Q_DECLARE_METATYPE(BluezInterfaces)
Q_DECLARE_METATYPE(BluezObjects)

// A characteristic BlueZ serves for us. It has no opinion on the values.
class GattCharacteristic : public QObject
{
    Q_OBJECT
    Q_DISABLE_COPY(GattCharacteristic)

public:
    struct Request {
        // BlueZ's object path for the device on the other end.
        QString device;
        // 0 when BlueZ does not say.
        int mtu = 0;
    };
    // False refuses the request.
    using Accept = std::function<bool(const Request &request)>;
    using Receive = std::function<void(const QByteArray &value)>;
    using Reader = std::function<QByteArray()>;

    GattCharacteristic(const QDBusConnection &bus, const QString &path,
                       const QString &uuid, const QStringList &flags,
                       QObject *parent);

    // An accepted write is confirmed before it is handled, which may take
    // longer than the phone waits.
    void setWriter(Accept accept, Receive receive)
    {
        m_accept = std::move(accept);
        m_receive = std::move(receive);
    }
    void setReader(Accept accept, Reader reader)
    {
        m_accept = std::move(accept);
        m_reader = std::move(reader);
    }
    // Somebody gets what notify() sends.
    bool hasListener() const { return m_hasListener; }
    // Sends a notification to the connected device.
    void notify(const QByteArray &value);

    QString path() const { return m_path; }
    QVariantMap properties(const QString &servicePath) const;

signals:
    void listenerChanged();

private:
    friend class GattCharacteristicAdaptor;

    QDBusConnection m_bus;
    QString m_path;
    QString m_uuid;
    QStringList m_flags;
    Accept m_accept;
    Receive m_receive;
    Reader m_reader;
    bool m_hasListener = false;
};

// The services and advertisements this process offers, as objects on the bus.
class GattServer : public QObject
{
    Q_OBJECT
    Q_DISABLE_COPY(GattServer)

public:
    explicit GattServer(const QDBusConnection &bus, QObject *parent = nullptr);
    ~GattServer() override;

    // Adds a service and an advertisement for it. Two 128-bit UUIDs do not
    // fit in one advertisement, and this BlueZ cannot put the second one in
    // the scan response, so each service has its own; the kernel takes turns.
    void addService(const QString &uuid);
    // Adds to the service added last.
    GattCharacteristic *addCharacteristic(const QString &uuid,
                                          const QStringList &flags);

    QString rootPath() const;
    // Makes BlueZ start the first advertisement again.
    void refreshAdvertisement();
    // Shown where a phone is chosen. To be set before the advertisements are
    // registered.
    void setAdvertisedName(const QString &name) { m_name = name; }
    QString advertisedName() const { return m_name; }
    QStringList advertisementPaths() const { return m_advertisements; }
    BluezObjects objects() const;

private:
    struct Service {
        QString path;
        QString uuid;
        QList<GattCharacteristic *> characteristics;
    };

    QDBusConnection m_bus;
    QList<Service> m_services;
    QStringList m_advertisements;
    QString m_name;
};

#endif // GATTSERVER_H
