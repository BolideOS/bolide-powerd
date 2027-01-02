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
#include <QSet>
#include <QTimer>

// One sync window: connects the two protocols to their Bluetooth services and
// says when it is over. Only a phone that the user let in by pairing it, or that
// has synced before, is served, and the first of them to write is the only one;
// its apps share a connection.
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
    void setBattery(int percent);
    void start(const PowerdClient::Terms &terms);
    // Lets go of the phone; finished() follows.
    void stop() { finish(QStringLiteral("incomplete")); }
    // Microcore hears of it once it listens and is not busy: at once if it is
    // urgent, and otherwise not more often than every 15 minutes.
    void noteHealthData(bool urgent);
    bool hasHealthToTell() const { return m_healthPending; }
    void setConnectedByWatch(std::function<bool(const QString &address)> check)
    {
        m_bluez.setConnectedByWatch(std::move(check));
    }

    void setLiveCheck(std::function<void(std::function<void(bool)>)> check)
    {
        m_askLive = std::move(check);
    }
    void advertiseAgain() { m_server.refreshAdvertisement(); }

signals:
    // Result is SessionTracker's, or "failed". Apps are those that have
    // completed a sync with a phone that is still paired.
    void finished(const QString &result, const QStringList &apps);
    // Instant only: stay awake this much longer, and nobody is busy any more.
    void hold(int ms);
    void synced(const QStringList &apps);
    // Instant only: the phone is gone, or back.
    void searching(bool searching);

private:
    using Receiver = std::function<void(const QJsonObject &message)>;

    void onReady();
    bool expectsPhone() const;
    void onMaybeUnpaired(const QString &address);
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
    void announceHealthData();
    void onPaired(const QString &device);
    void onConnected(const QString &device);
    void onDisconnected(const QString &device);
    void onCompleted(const QString &channel);
    void finish(const QString &result);
    void sayGoodbye();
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
    // Paired during this sync. The address can still change after that.
    QSet<QString> m_newPhones;
    QString m_phone;
    int m_mtu = 0;
    QDeadlineTimer m_awake{0};
    // Microcore has not got it yet. It has once it finished a batch that began
    // after that and confirmed some of it.
    bool m_healthPending = false;
    bool m_healthAsked = false;
    bool m_healthConfirmed = false;
    bool m_healthUrgent = false;
    QDeadlineTimer m_healthTold{0};
    GattCharacteristic *m_control = nullptr;
    GattCharacteristic *m_answers = nullptr;
    std::function<void(std::function<void(bool live)>)> m_askLive;
    QTimer m_goodbye;
    QHash<GattCharacteristic *, FrameAssembler> m_assemblers;
};

#endif // SYNCSERVICE_H
