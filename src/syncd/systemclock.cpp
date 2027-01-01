/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "systemclock.h"

#include <timed-qt5/interface>
#include <timed-qt5/wallclock>

#include <QDateTime>
#include <QDebug>
#include <QDBusPendingCallWatcher>
#include <QTimeZone>

namespace {

// Less than this is not worth moving the alarms for.
constexpr qint64 kToleranceMs = 2000;

void apply(const Maemo::Timed::WallClock::Settings &settings,
           const char *what)
{
    static Maemo::Timed::Interface timed;
    auto *watcher =
        new QDBusPendingCallWatcher(timed.wall_clock_settings_async(settings));
    QObject::connect(watcher, &QDBusPendingCallWatcher::finished,
                     [what](QDBusPendingCallWatcher *finished) {
        finished->deleteLater();
        const QDBusPendingReply<bool> reply = *finished;
        if (reply.isError() || !reply.value())
            qWarning() << "Clock: timed refused to set the" << what;
        else
            qInfo() << "Clock: took the" << what << "from the phone";
    });
}

} // namespace

void SystemClock::follow(qint64 phoneTimeMs, const QString &zone)
{
    // Two requests: a zone timed does not know must not keep the time wrong.
    if (!zone.isEmpty() && zone.toLatin1() != QTimeZone::systemTimeZoneId()) {
        Maemo::Timed::WallClock::Settings settings;
        settings.setTimezoneManual(zone);
        apply(settings, "time zone");
    }
    if (qAbs(QDateTime::currentMSecsSinceEpoch() - phoneTimeMs) >
        kToleranceMs) {
        Maemo::Timed::WallClock::Settings settings;
        settings.setTimeManual(static_cast<time_t>((phoneTimeMs + 500) / 1000));
        apply(settings, "time");
    }
}
