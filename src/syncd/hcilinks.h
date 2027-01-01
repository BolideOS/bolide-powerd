/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#ifndef HCILINKS_H
#define HCILINKS_H

#include <QString>

// Whether the watch itself opened every link to this Bluetooth address, and
// there is one. BlueZ does not say, so the kernel is asked. No, if it cannot
// tell.
bool isConnectedByWatch(const QString &address);

#endif // HCILINKS_H
