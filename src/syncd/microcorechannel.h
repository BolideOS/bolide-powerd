/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#ifndef MICROCORECHANNEL_H
#define MICROCORECHANNEL_H

#include <QByteArray>
#include <QJsonObject>
#include <QObject>
#include <QString>
#include <functional>

// Where Microcore's health data comes from and its acknowledgements go.
class HealthSource
{
public:
    using Reply = std::function<void(const QJsonObject &response)>;
    using Accepted = std::function<void(bool accepted)>;

    virtual ~HealthSource() = default;
    // Always replies: with the data message, or an empty object when there is
    // none to be had, as for a category that does not exist.
    virtual void request(const QString &category, qint64 sinceMs,
                         Reply reply) = 0;
    virtual void acknowledge(const QJsonObject &message, Accepted done) = 0;
};

// The Microcore sync protocol, defined in the phone app's
// lib/modules/watch/data/asteroid_sync_protocol.dart. The phone pulls health
// data and pushes its profile, workouts and weather, of which the latest of
// each is kept in the inbox for other programs to use.
class MicrocoreChannel : public QObject
{
    Q_OBJECT
    Q_DISABLE_COPY(MicrocoreChannel)

public:
    MicrocoreChannel(HealthSource *health, const QString &inboxPath,
                     QObject *parent = nullptr);

    void setBattery(int percent) { m_battery = percent; }
    // Asks the phone to stay and to listen for announceData().
    void setLive(bool live) { m_live = live; }

    void receiveControl(const QJsonObject &message);
    void receiveData(const QJsonObject &message);
    void announceData();
    void reset();
    // Requests wait while the clock is being set.
    void hold(bool on);
    // While this is false health data is not sent.
    void setPrivacy(std::function<bool()> isPrivate)
    {
        m_private = std::move(isPrivate);
    }
    // The value of the state characteristic.
    QByteArray watchState() const;

signals:
    // The phone has confirmed some health data.
    void acknowledged();
    void sendControl(const QJsonObject &message);
    void sendData(const QJsonObject &message);
    void completed();

private:
    void requestData(const QJsonObject &message);
    void refuse(const QString &category, const QString &reason);
    bool keep(const QString &name, const QJsonObject &message) const;

    HealthSource *m_health;
    QString m_inboxPath;
    std::function<bool()> m_private;
    int m_battery = -1;
    bool m_live = false;
    quint64 m_session = 0;
    bool m_held = false;
    // One request at a time.
    bool m_requested = false;
    QJsonObject m_waiting;
};

#endif // MICROCORECHANNEL_H
