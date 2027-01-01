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

    virtual ~HealthSource() = default;
    // Replies with the data message, or an empty object for a category that
    // does not exist. Without an answer from the source there is no reply.
    virtual void request(const QString &category, qint64 sinceMs,
                         Reply reply) = 0;
    virtual void acknowledge(const QJsonObject &message) = 0;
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

    void receiveControl(const QJsonObject &message);
    void receiveData(const QJsonObject &message);
    void reset() { ++m_session; }
    // The value of the state characteristic.
    QByteArray watchState() const;

signals:
    void sendControl(const QJsonObject &message);
    void sendData(const QJsonObject &message);
    void completed();

private:
    void requestData(const QJsonObject &message);
    bool keep(const QString &name, const QJsonObject &message) const;

    HealthSource *m_health;
    QString m_inboxPath;
    int m_battery = -1;
    quint64 m_session = 0;
};

#endif // MICROCORECHANNEL_H
