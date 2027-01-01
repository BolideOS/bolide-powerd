/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "systemclock.h"

#include <timed-qt5/interface>
#include <timed-qt5/wallclock>

#include <QCoreApplication>
#include <QDateTime>
#include <QDebug>
#include <QDBusPendingCallWatcher>
#include <QTimeZone>
#include <QTimer>

namespace {

// Less than this is not worth moving the alarms for.
constexpr qint64 kToleranceMs = 2000;
// timed answers before it has set the clock, and then sets it at once.
constexpr int kSettleMs = 1000;
// 2020 to 2100.
constexpr qint64 kEarliestMs = 1577836800000;
constexpr qint64 kLatestMs = 4102444800000;

} // namespace

void SystemClock::follow(qint64 phoneTimeMs, const QString &zone,
                         std::function<void()> done)
{
    Maemo::Timed::WallClock::Settings settings;
    bool differs = false;
    if (zone.toLatin1() != QTimeZone::systemTimeZoneId() &&
        QTimeZone(zone.toLatin1()).isValid()) {
        settings.setTimezoneManual(zone);
        differs = true;
    }
    if (phoneTimeMs > kEarliestMs && phoneTimeMs < kLatestMs &&
        qAbs(QDateTime::currentMSecsSinceEpoch() - phoneTimeMs) >
            kToleranceMs) {
        settings.setTimeManual(static_cast<time_t>((phoneTimeMs + 500) / 1000));
        differs = true;
    }
    if (!differs) {
        done();
        return;
    }

    static Maemo::Timed::Interface timed;
    auto *watcher =
        new QDBusPendingCallWatcher(timed.wall_clock_settings_async(settings));
    QObject::connect(watcher, &QDBusPendingCallWatcher::finished,
                     [done](QDBusPendingCallWatcher *finished) {
        finished->deleteLater();
        const QDBusPendingReply<bool> reply = *finished;
        if (reply.isError() || !reply.value()) {
            qWarning() << "Clock: timed refused the phone's time";
            done();
            return;
        }
        qInfo() << "Clock: took the time from the phone";
        QTimer::singleShot(kSettleMs, qApp, done);
    });
}
