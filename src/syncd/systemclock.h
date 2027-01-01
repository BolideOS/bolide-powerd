/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#ifndef SYSTEMCLOCK_H
#define SYSTEMCLOCK_H

#include <QString>
#include <functional>

// Sets the watch to the phone's time and time zone through timed, which owns
// both and moves the alarms along. A time or zone that makes no sense is
// ignored. Calls done once it is set, which is at once if nothing differs.
namespace SystemClock {

void follow(qint64 phoneTimeMs, const QString &zone,
            std::function<void()> done);

} // namespace SystemClock

#endif // SYSTEMCLOCK_H
