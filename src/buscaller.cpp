/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "buscaller.h"

#include <QDBusConnectionInterface>
#include <QDBusMessage>
#include <QDBusReply>

#include <pwd.h>

bool BusCaller::isUser(const QDBusConnection &bus, const QString &caller,
                       const char *user)
{
    const passwd *entry = ::getpwnam(user);
    const QDBusReply<uint> uid = bus.interface()->serviceUid(caller);
    return entry && uid.isValid() && uid.value() == entry->pw_uid;
}

bool BusCaller::isUnit(const QDBusConnection &bus, const QString &caller,
                       const QString &unitPath)
{
    const QDBusReply<uint> pid = bus.interface()->servicePid(caller);
    QDBusMessage message = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.systemd1"), unitPath,
        QStringLiteral("org.freedesktop.DBus.Properties"),
        QStringLiteral("Get"));
    message << QStringLiteral("org.freedesktop.systemd1.Service")
            << QStringLiteral("MainPID");
    const QDBusReply<QVariant> mainPid =
        bus.call(message, QDBus::Block, 2000);
    return pid.isValid() && mainPid.isValid() && pid.value() != 0 &&
        mainPid.value().toUInt() == pid.value();
}
