/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#ifndef PHONEDISCONNECT_H
#define PHONEDISCONNECT_H

#include <QDBusConnection>
#include <QStringList>
#include <functional>

// The addresses of the phones bolide-syncd serves, from its state file.
QStringList syncPhones(const QString &statePath);

// Ends the connections to these addresses, and calls back once BlueZ has done
// so or given no answer. bolide-syncd does this itself unless it crashed.
void disconnectPhones(const QDBusConnection &bus, const QStringList &addresses,
                      std::function<void()> done);

#endif // PHONEDISCONNECT_H
