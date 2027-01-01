/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#ifndef POWERDCLIENT_H
#define POWERDCLIENT_H

#include "microcorechannel.h"

#include <QDBusConnection>
#include <QDBusMessage>
#include <QObject>
#include <QVariantList>

// powerd owns Bluetooth and the health data; this asks it for both.
class PowerdClient : public QObject, public HealthSource
{
    Q_OBJECT

public:
    struct Terms {
        // "scheduled", "manual", "pairing", "bluetooth" when it just came on,
        // or "instant" for one without an end.
        QString reason;
        // Bluetooth is on for this sync alone.
        bool opened = false;
        // Tell the phone to stay connected: an instant sync runs or follows.
        bool live = false;
        // For "pairing": how long a phone can still pair.
        int pairingSeconds = 0;
        int battery = -1;
    };

    explicit PowerdClient(const QDBusConnection &bus,
                          QObject *parent = nullptr);

    // Calls back with a null pointer when powerd does not answer.
    void begin(std::function<void(const Terms *terms)> handler);
    // Apps are the channels that have completed a sync, ever.
    void finish(const QString &result, const QStringList &apps,
                std::function<void()> handler);
    // Keeps the watch awake this much longer; calls back with the battery
    // level. Live only.
    void hold(int ms, std::function<void(int battery)> handler);

    void request(const QString &category, qint64 sinceMs,
                 Reply reply) override;
    void acknowledge(const QJsonObject &message) override;

signals:
    // There is health data the phone has not seen.
    void healthChanged(bool urgent);

private:
    void call(const QString &method, const QVariantList &arguments,
              std::function<void(const QDBusMessage &reply)> handler);

    QDBusConnection m_bus;
};

#endif // POWERDCLIENT_H
