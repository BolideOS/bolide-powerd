/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "powerdclient.h"

#include "common.h"

#include <QDBusPendingCallWatcher>
#include <QDebug>
#include <QJsonDocument>

namespace {

// The phone is being let go of, and powerd may be gone.
constexpr int kAskMs = 1000;

bool succeeded(const QDBusMessage &reply)
{
    return reply.type() == QDBusMessage::ReplyMessage;
}

QJsonObject jsonOf(const QDBusMessage &reply)
{
    return QJsonDocument::fromJson(
        reply.arguments().value(0).toString().toUtf8()).object();
}

} // namespace

PowerdClient::PowerdClient(const QDBusConnection &bus, QObject *parent)
    : QObject(parent)
    , m_bus(bus)
{
    m_bus.connect(QLatin1String(POWERD_SERVICE), QLatin1String(POWERD_PATH),
                  QLatin1String(POWERD_INTERFACE),
                  QStringLiteral("PhoneHealthChanged"),
                  this, SIGNAL(healthChanged(bool)));
    m_bus.connect(QLatin1String(POWERD_SERVICE), QLatin1String(POWERD_PATH),
                  QLatin1String(POWERD_INTERFACE),
                  QStringLiteral("PhoneSearchSlowed"),
                  this, SIGNAL(searchSlowed()));
}

void PowerdClient::begin(std::function<void(const Terms *)> handler)
{
    call(QStringLiteral("BeginPhoneSync"), {},
         [handler](const QDBusMessage &reply) {
        if (!succeeded(reply)) {
            handler(nullptr);
            return;
        }
        const QJsonObject values = jsonOf(reply);
        Terms terms;
        terms.reason = values.value(QStringLiteral("reason")).toString();
        terms.opened = values.value(QStringLiteral("opened")).toBool();
        terms.live = values.value(QStringLiteral("live")).toBool();
        terms.battery = values.value(QStringLiteral("battery")).toInt(-1);
        handler(&terms);
    });
}

void PowerdClient::finish(const QString &result, const QStringList &apps,
                          std::function<void()> handler)
{
    call(QStringLiteral("FinishPhoneSync"), {result, apps},
         [handler](const QDBusMessage &) { handler(); });
}

void PowerdClient::hold(int ms, std::function<void(int)> handler)
{
    call(QStringLiteral("HoldPhoneSync"), {ms},
         [handler](const QDBusMessage &reply) {
        if (succeeded(reply))
            handler(reply.arguments().value(0).toInt());
    });
}

void PowerdClient::setSearching(bool searching, std::function<void()> handler)
{
    call(QStringLiteral("SetPhoneSearch"), {searching},
         [handler](const QDBusMessage &) { handler(); });
}

void PowerdClient::askLive(std::function<void(bool)> handler)
{
    call(QStringLiteral("GetPhoneSyncState"), {},
         [handler](const QDBusMessage &reply) {
        handler(jsonOf(reply).value(QStringLiteral("live")).toBool(true));
    }, kAskMs);
}

void PowerdClient::request(const QString &category, qint64 sinceMs,
                           Reply reply)
{
    call(QStringLiteral("RequestPhoneHealth"), {category, sinceMs},
         [reply](const QDBusMessage &answer) {
        reply(succeeded(answer) ? jsonOf(answer) : QJsonObject());
    });
}

void PowerdClient::acknowledge(const QJsonObject &message, Accepted done)
{
    call(QStringLiteral("AcknowledgePhoneHealth"),
         {QString::fromUtf8(
             QJsonDocument(message).toJson(QJsonDocument::Compact))},
         [done](const QDBusMessage &reply) {
        done(reply.arguments().value(0).toBool());
    });
}

void PowerdClient::call(const QString &method, const QVariantList &arguments,
                        std::function<void(const QDBusMessage &)> handler,
                        int timeoutMs)
{
    QDBusMessage message = QDBusMessage::createMethodCall(
        QLatin1String(POWERD_SERVICE), QLatin1String(POWERD_PATH),
        QLatin1String(POWERD_INTERFACE), method);
    message.setArguments(arguments);
    auto *watcher =
        new QDBusPendingCallWatcher(m_bus.asyncCall(message, timeoutMs), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [method, handler](QDBusPendingCallWatcher *finished) {
        finished->deleteLater();
        const QDBusMessage reply = finished->reply();
        if (!succeeded(reply))
            qWarning().noquote() << "powerd:" << method << "failed,"
                                 << reply.errorName();
        handler(reply);
    });
}
