/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "phonedisconnect.h"

#include "heartratestrap.h"

#include <QDBusArgument>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <fcntl.h>
#include <memory>

namespace {

constexpr int kTimeoutMs = 5000;
constexpr int kMostStateBytes = 64 * 1024;

const QString kDevice = QStringLiteral("org.bluez.Device1");

void call(const QDBusConnection &bus, const QString &path,
          const QString &interface, const QString &method,
          std::function<void(const QDBusMessage &reply)> done)
{
    QDBusMessage message = QDBusMessage::createMethodCall(
        QStringLiteral("org.bluez"), path, interface, method);
    message.setAutoStartService(false);
    auto *watcher =
        new QDBusPendingCallWatcher(bus.asyncCall(message, kTimeoutMs));
    QObject::connect(watcher, &QDBusPendingCallWatcher::finished, watcher,
                     [done](QDBusPendingCallWatcher *finished) {
        finished->deleteLater();
        done(finished->reply());
    });
}

} // namespace

QStringList syncPhones(const QString &statePath)
{
    // The user's own file: it could be anything.
    const int fd = ::open(QFile::encodeName(statePath).constData(),
                          O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    QFile file;
    if (fd < 0 || !file.open(fd, QIODevice::ReadOnly,
                             QFileDevice::AutoCloseHandle))
        return {};
    QStringList phones;
    const QJsonObject state =
        QJsonDocument::fromJson(file.read(kMostStateBytes)).object();
    for (const QJsonValue &phone :
         state.value(QStringLiteral("phones")).toArray())
        phones.append(phone.toString());
    return phones;
}

void disconnectPhones(const QDBusConnection &bus, const QStringList &addresses,
                      std::function<void()> done)
{
    if (addresses.isEmpty()) {
        done();
        return;
    }
    qDBusRegisterMetaType<StrapInterfaces>();
    qDBusRegisterMetaType<StrapObjects>();
    call(bus, QStringLiteral("/"),
         QStringLiteral("org.freedesktop.DBus.ObjectManager"),
         QStringLiteral("GetManagedObjects"),
         [bus, addresses, done](const QDBusMessage &reply) {
        // Runs once the last answer has let go of it.
        const std::shared_ptr<void> last(nullptr, [done](void *) { done(); });
        if (reply.type() != QDBusMessage::ReplyMessage)
            return;
        const StrapObjects objects =
            qdbus_cast<StrapObjects>(reply.arguments().value(0));
        for (auto it = objects.cbegin(); it != objects.cend(); ++it) {
            const QVariantMap device = it->value(kDevice);
            if (device.value(QStringLiteral("Connected")).toBool() &&
                addresses.contains(
                    device.value(QStringLiteral("Address")).toString()))
                call(bus, it.key().path(), kDevice,
                     QStringLiteral("Disconnect"),
                     [last](const QDBusMessage &) {});
        }
    });
}
