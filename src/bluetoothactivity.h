/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#ifndef BLUETOOTHACTIVITY_H
#define BLUETOOTHACTIVITY_H

#include "helperprobe.h"

// Runs the helper that tells whether Bluetooth is in use. The phones
// bolide-syncd serves, from its state file, do not count: they stay connected
// for nothing. One that plays sound has an audio lease.
void probeBluetooth(QObject *parent, const QString &program,
                    const QString &syncStatePath,
                    std::function<void(HelperProbe::Activity)> report);

#endif // BLUETOOTHACTIVITY_H
