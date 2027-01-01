/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#ifndef SYSTEMCLOCK_H
#define SYSTEMCLOCK_H

#include <QString>

// Sets the watch to the phone's time and time zone through timed, which owns
// both and moves the alarms along.
namespace SystemClock {

void follow(qint64 phoneTimeMs, const QString &zone);

} // namespace SystemClock

#endif // SYSTEMCLOCK_H
