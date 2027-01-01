/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#ifndef BLUEZLINK_H
#define BLUEZLINK_H

#include "gattserver.h"

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusServiceWatcher>
#include <QHash>
#include <QObject>

// Registers a GattServer with BlueZ and follows the devices around it. Never
// waits for BlueZ.
class BluezLink : public QObject
{
    Q_OBJECT
    Q_DISABLE_COPY(BluezLink)

public:
    BluezLink(const QDBusConnection &bus, GattServer *server,
              QObject *parent = nullptr);

    // Looks for the adapter; ready() follows once BlueZ has one.
    void start();
    // Opens the watch to phones: registers the services and advertises.
    void publish();

    // Of a device known to BlueZ, by its object path.
    QString address(const QString &device) const;
    QStringList pairedAddresses() const;

signals:
    void ready();
    void deviceConnected(const QString &device);
    void deviceDisconnected(const QString &device);
    // BlueZ left, or refused the services.
    void failed();

private slots:
    void onInterfacesAdded(const QDBusObjectPath &path,
                           const BluezInterfaces &interfaces);
    void onInterfacesRemoved(const QDBusObjectPath &path,
                             const QStringList &interfaces);
    void onPropertiesChanged(const QDBusMessage &message);

private:
    using Handler = std::function<void(const QDBusMessage &reply)>;

    void addObject(const QString &path, const BluezInterfaces &interfaces);
    void switchOn(const QString &property, std::function<void()> next);
    void advertise(const QStringList &paths, bool anyAccepted);
    void call(const QString &path, const QString &interface,
              const QString &method, const QVariantList &arguments,
              Handler handler);

    QDBusConnection m_bus;
    GattServer *m_server;
    QDBusServiceWatcher m_watcher;
    QString m_adapter;
    QVariantMap m_adapterProperties;
    QHash<QString, QVariantMap> m_devices;
};

#endif // BLUEZLINK_H
