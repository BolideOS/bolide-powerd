/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "microcorechannel.h"

#include "privatefile.h"

#include <QDateTime>
#include <QDebug>

namespace {

const QString kType = QStringLiteral("type");
const QString kCategory = QStringLiteral("category");

QJsonObject watchAck(const QString &of)
{
    return {
        {kType, QStringLiteral("watch_ack")},
        {QStringLiteral("of"), of},
        {QStringLiteral("ts"),
         QDateTime::currentDateTimeUtc().toString(Qt::ISODate)}};
}

} // namespace

MicrocoreChannel::MicrocoreChannel(HealthSource *health,
                                   const QString &inboxPath, QObject *parent)
    : QObject(parent)
    , m_health(health)
    , m_inboxPath(inboxPath)
{
}

void MicrocoreChannel::receiveControl(const QJsonObject &message)
{
    const QString type = message.value(kType).toString();
    if (type == QLatin1String("request_data")) {
        requestData(message);
    } else if (type == QLatin1String("ack")) {
        m_health->acknowledge(message, [this](bool accepted) {
            if (accepted)
                emit acknowledged();
        });
    } else if (type == QLatin1String("sync_complete") ||
               type == QLatin1String("sync_completed")) {
        emit completed();
    } else if (type == QLatin1String("push_weather")) {
        if (keep(QStringLiteral("weather"), message))
            emit sendControl(watchAck(type));
    } else if (type == QLatin1String("push_profile")) {
        if (keep(QStringLiteral("profile"), message))
            emit sendControl(watchAck(type));
    } else if (type == QLatin1String("sync_start")) {
        emit sendControl({{kType, QStringLiteral("sync_ready")}});
    } else {
        qInfo() << "Microcore: ignoring an unknown control message";
    }
}

void MicrocoreChannel::receiveData(const QJsonObject &message)
{
    const QString type = message.value(kType).toString();
    if (type != QLatin1String("push_workouts"))
        qInfo() << "Microcore: ignoring an unknown data message";
    else if (keep(QStringLiteral("workouts"), message))
        emit sendData(watchAck(type));
}

QByteArray MicrocoreChannel::watchState() const
{
    QJsonObject state{
        {QStringLiteral("bat"), m_battery},
        // The phone app expects the key but shows nothing for it.
        {QStringLiteral("uptime"),
         static_cast<double>(QDateTime::currentSecsSinceEpoch())},
        {QStringLiteral("pending"),
         QJsonObject{{QStringLiteral("hr"), 0}}}};
    if (m_live)
        state.insert(QStringLiteral("live"), true);
    return QJsonDocument(state).toJson(QJsonDocument::Compact);
}

void MicrocoreChannel::announceData()
{
    emit sendControl({{kType, QStringLiteral("data_changed")}});
}

void MicrocoreChannel::reset()
{
    ++m_session;
    m_requested = false;
    m_waiting = QJsonObject();
}

void MicrocoreChannel::hold(bool on)
{
    m_held = on;
    if (!on && !m_waiting.isEmpty()) {
        const QJsonObject message = m_waiting;
        reset();
        requestData(message);
    }
}

void MicrocoreChannel::requestData(const QJsonObject &message)
{
    const QString category = message.value(kCategory).toString();
    if (m_requested) {
        refuse(category, QStringLiteral("busy"));
        return;
    }
    m_requested = true;
    if (m_held) {
        m_waiting = message;
        return;
    }
    const QDateTime since = QDateTime::fromString(
        message.value(QStringLiteral("since")).toString(), Qt::ISODate);
    const quint64 session = m_session;
    m_health->request(category,
                      since.isValid() ? since.toMSecsSinceEpoch() : 0,
                      [this, category, session](const QJsonObject &response) {
        if (session != m_session)
            return;
        m_requested = false;
        if (response.isEmpty())
            refuse(category, QStringLiteral("unavailable"));
        else if (m_private && !m_private())
            refuse(category, QStringLiteral("another_device"));
        else
            emit sendData(response);
    });
}

void MicrocoreChannel::refuse(const QString &category, const QString &reason)
{
    emit sendControl({{kType, QStringLiteral("error")},
                      {kCategory, category},
                      {QStringLiteral("reason"), reason}});
}

bool MicrocoreChannel::keep(const QString &name,
                            const QJsonObject &message) const
{
    return PrivateFile::write(
        QStringLiteral("%1/%2.json").arg(m_inboxPath, name),
        QJsonDocument(message));
}
