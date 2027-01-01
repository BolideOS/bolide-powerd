/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#ifndef BUSCALLER_H
#define BUSCALLER_H

#include <QDBusConnection>
#include <QString>

// Who is behind the unique bus name of a caller, as the bus daemon knows it from
// the kernel. Anything that cannot be found out counts as no.
namespace BusCaller {

bool isUser(const QDBusConnection &bus, const QString &caller,
            const char *user);
// The main process of a systemd unit, given by its object path.
bool isUnit(const QDBusConnection &bus, const QString &caller,
            const QString &unitPath);

} // namespace BusCaller

#endif // BUSCALLER_H
