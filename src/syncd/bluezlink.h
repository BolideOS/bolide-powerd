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
    enum class Pairing { Keep, Off };
    // Opens the watch to phones: registers the services and advertises. Until
    // close() new phones cannot pair, or that stays as it is. A quiet one
    // has a single advertisement, which is enough for a phone that knows the
    // watch: with two, the kernel swaps them every 2 s while the watch is
    // awake.
    void publish(Pairing pairing, bool quiet = false);
    // Puts pairing back as it was and, unless empty, lets go of a device.
    void close(const QString &device, std::function<void()> done);

    // Of a device known to BlueZ, by its object path.
    QString address(const QString &device) const;
    bool isPaired(const QString &device) const;
    // Asks BlueZ and goes on only if it has an adapter and no such pairing.
    void confirmUnpaired(const QString &address,
                         std::function<void()> confirmed);
    // Whether a device other than this one is connected and could have
    // subscribed to our values: BlueZ sends them to everyone who did.
    // Headphones and heart rate straps do not, but anything can say that it is
    // one: only those count that the watch itself has connected to.
    bool hasOtherListener(const QString &device) const;
    void setConnectedByWatch(std::function<bool(const QString &address)> check)
    {
        m_connectedByWatch = std::move(check);
    }

signals:
    void ready();
    void deviceConnected(const QString &device);
    void deviceDisconnected(const QString &device);
    // The user has just confirmed its code.
    void devicePaired(const QString &device);
    // It is gone or not paired, which also happens while BlueZ starts or ends.
    void maybeUnpaired(const QString &address);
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

    void load();
    void addObject(const QString &path, const BluezInterfaces &interfaces);
    void set(const QString &property, bool on, std::function<void()> next);
    void setPairable(bool on, std::function<void()> next);
    void registerServices();
    void advertise(const QStringList &paths, bool anyAccepted);
    void call(const QString &path, const QString &interface,
              const QString &method, const QVariantList &arguments,
              Handler handler);

    QDBusConnection m_bus;
    GattServer *m_server;
    std::function<bool(const QString &address)> m_connectedByWatch;
    QDBusServiceWatcher m_watcher;
    QString m_adapter;
    QVariantMap m_adapterProperties;
    Pairing m_pairing = Pairing::Keep;
    bool m_pairableChanged = false;
    bool m_quiet = false;
    QHash<QString, QVariantMap> m_devices;
};

#endif // BLUEZLINK_H
