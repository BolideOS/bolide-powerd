/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#ifndef SYNCSERVICE_H
#define SYNCSERVICE_H

#include "bluezlink.h"
#include "framer.h"
#include "gattserver.h"
#include "linkchannel.h"
#include "microcorechannel.h"
#include "powerdclient.h"
#include "sessiontracker.h"
#include "syncstate.h"

#include <QDeadlineTimer>
#include <QHash>
#include <QObject>
#include <QTimer>

// One sync window: connects the two protocols to their Bluetooth services and
// says when it is over. The first phone to write is the only one served; its
// apps share a connection.
//
// A watch that is connected cannot be found by a phone that looks for it: the
// kernel stops advertising. So while someone may be setting up an app ("manual"
// and "pairing"), a phone that would stay connected is let go of once it is
// done. It comes back after a while.
//
// An instant sync has no end: the phone stays connected and its apps sync
// whenever something changes. hold() then tells how long the watch has to stay
// awake.
class SyncService : public QObject
{
    Q_OBJECT
    Q_DISABLE_COPY(SyncService)

public:
    SyncService(const QDBusConnection &systemBus, const QString &dataPath,
                HealthSource *health, QObject *parent = nullptr);

    LinkChannel &link() { return m_link; }
    void setTiming(const SessionTracker::Timing &timing) { m_timing = timing; }
    void setLetGoDelay(int ms) { m_letGoMs = ms; }
    void setBattery(int percent);
    void start(const PowerdClient::Terms &terms);
    // Lets go of the phone; finished() follows.
    void stop() { finish(QStringLiteral("incomplete")); }
    void announceHealthData();

signals:
    // Result is SessionTracker's, or "failed". Apps are those that have
    // completed a sync with a phone that is still paired.
    void finished(const QString &result, const QStringList &apps);
    // Instant only: stay awake this much longer, and nobody is busy any more.
    void hold(int ms);
    void synced(const QStringList &apps);

private:
    using Receiver = std::function<void(const QJsonObject &message)>;

    void onReady();
    void attach(GattCharacteristic *characteristic, const QString &channel,
                Receiver receive);
    bool accept(const GattCharacteristic::Request &request);
    void send(GattCharacteristic *characteristic, const QJsonObject &message);
    bool isInstant() const
    {
        return m_terms.reason == QLatin1String("instant");
    }
    bool isPairing() const
    {
        return m_terms.reason == QLatin1String("pairing");
    }
    void stayAwake(int ms);
    void letGoAfter(int ms);
    void letGo();
    void onConnected(const QString &device);
    void onDisconnected(const QString &device);
    void onCompleted(const QString &channel);
    void finish(const QString &result);
    void report(const QString &result);

    SyncState m_state;
    LinkChannel m_link;
    MicrocoreChannel m_microcore;
    GattServer m_server;
    BluezLink m_bluez;
    SessionTracker::Timing m_timing;
    SessionTracker *m_tracker = nullptr;
    PowerdClient::Terms m_terms;
    bool m_finished = false;
    bool m_reported = false;

    // The phone being served, and its path while it is connected.
    QString m_phoneAddress;
    QString m_phone;
    int m_mtu = 0;
    QDeadlineTimer m_awake{0};
    QTimer m_letGo;
    int m_letGoMs = 5000;
    int m_timesLetGo = 0;
    QHash<GattCharacteristic *, FrameAssembler> m_assemblers;
};

#endif // SYNCSERVICE_H
