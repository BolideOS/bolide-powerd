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
        // "scheduled", "manual", or "bluetooth" when it just came on.
        QString reason;
        // Bluetooth is on for this sync alone.
        bool opened = false;
        int battery = -1;
    };

    explicit PowerdClient(const QDBusConnection &bus,
                          QObject *parent = nullptr);

    // Calls back with a null pointer when powerd does not answer.
    void begin(std::function<void(const Terms *terms)> handler);
    void finish(const QString &result, bool phoneKnown,
                std::function<void()> handler);

    void request(const QString &category, qint64 sinceMs,
                 Reply reply) override;
    void acknowledge(const QJsonObject &message) override;

private:
    void call(const QString &method, const QVariantList &arguments,
              std::function<void(const QDBusMessage &reply)> handler);

    QDBusConnection m_bus;
};

#endif // POWERDCLIENT_H
