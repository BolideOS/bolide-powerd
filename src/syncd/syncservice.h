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

#include <QHash>
#include <QObject>

// One sync window: connects the two protocols to their Bluetooth services and
// says when it is over. The first phone to write is the only one served; its
// apps share a connection.
class SyncService : public QObject
{
    Q_OBJECT
    Q_DISABLE_COPY(SyncService)

public:
    SyncService(const QDBusConnection &systemBus, const QString &dataPath,
                HealthSource *health, QObject *parent = nullptr);

    LinkChannel &link() { return m_link; }
    void setTiming(const SessionTracker::Timing &timing) { m_timing = timing; }
    void start(const PowerdClient::Terms &terms);

signals:
    // Result is SessionTracker's, or "failed". phoneKnown says whether there
    // is a paired phone to wait for next time.
    void finished(const QString &result, bool phoneKnown);

private:
    using Receiver = std::function<void(const QJsonObject &message)>;

    void onReady();
    void attach(GattCharacteristic *characteristic, const QString &channel,
                Receiver receive);
    bool accept(const GattCharacteristic::Request &request);
    void send(GattCharacteristic *characteristic, const QJsonObject &message);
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
    QHash<GattCharacteristic *, FrameAssembler> m_assemblers;
};

#endif // SYNCSERVICE_H
