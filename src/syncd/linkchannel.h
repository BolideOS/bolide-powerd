/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#ifndef LINKCHANNEL_H
#define LINKCHANNEL_H

#include "snapshotsink.h"

#include <QJsonObject>
#include <QMap>
#include <QObject>
#include <functional>

class SyncState;

// Version 1 of the link protocol: SilentPulse sends complete sets
// (notifications, calendar, contacts), each with a digest. The digest is kept
// once the set is stored and named in hello_ack, so the phone can skip a set
// the watch already has.
class LinkChannel : public QObject
{
    Q_OBJECT
    Q_DISABLE_COPY(LinkChannel)

public:
    // Calls done once the clock is right, or cannot be.
    using SetClock = std::function<void(
        qint64 timeMs, const QString &zone, std::function<void()> done)>;

    LinkChannel(SyncState *state, const QString &watchName,
                QObject *parent = nullptr);

    // The sink stays with the caller.
    void setSink(const QString &set, SnapshotSink *sink);
    void setClock(SetClock setClock) { m_setClock = std::move(setClock); }
    void setBattery(int percent) { m_battery = percent; }
    // Asks the phone to stay and to send what changes.
    void setLive(bool live) { m_live = live; }

    void receive(const QJsonObject &message);
    // The phone is gone: forget everything that was not complete.
    void reset();

signals:
    void send(const QJsonObject &message);
    // The clock is being set: times are not to be relied on until it is done.
    void clockBusy(bool busy);
    void completed();

private:
    struct Incoming {
        QString digest;
        int pages = 0;
        int nextPage = 0;
        QJsonArray items;
    };

    void handle(const QString &type, const QJsonObject &message);
    void handleHello(const QJsonObject &message);
    void handleSet(const QString &set, const QJsonObject &message);
    void store(const QString &set, const Incoming &incoming);
    void sendAck(const QString &of, const QString &digest,
                 const QString &error = QString());

    SyncState *m_state;
    QString m_watchName;
    int m_battery = -1;
    bool m_live = false;
    SetClock m_setClock;
    QMap<QString, SnapshotSink *> m_sinks;

    bool m_greeted = false;
    QMap<QString, Incoming> m_incoming;
    // The clock is being set or a set stored. The phone waits for the answer.
    bool m_working = false;
    // The type of the last message since the phone connected.
    QString m_last;
    quint64 m_session = 0;
};

#endif // LINKCHANNEL_H
