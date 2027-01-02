#ifndef SLEEPNIGHTS_H
#define SLEEPNIGHTS_H

#include <QJsonArray>
#include <QJsonObject>
#include <QPair>
#include <QVector>

// The sensor hub scores every minute by itself, also while Linux is off in
// BAND mode: 0 is not asleep, 1 light and 2 deep sleep (found by comparing
// whole nights with the heart rate, see POWER_SAVER_MCU_PLAN.md). It has no
// REM state. These functions turn its minutes into nights.
namespace SleepNights {

using Sample = QPair<qint64, double>; // time in ms, value

struct Night {
    qint64 startMs = 0;
    qint64 endMs = 0;
    int lightMinutes = 0;
    int deepMinutes = 0;
    int awakeMinutes = 0;  // between falling asleep and getting up
    int restingHr = 0;     // 0: no heart rate was recorded
    QJsonArray timeline;   // {timestamp, stage} of every change of stage

    int asleepMinutes() const { return lightMinutes + deepMinutes; }
};

// The longest sleep that ended on each local day, oldest first. `minutes` are
// the minutes asleep in time order. Waking up for a while does not end a
// night; sleep that is too short for a night (a nap, or sitting very still)
// is left out.
QVector<Night> fromMinutes(const QVector<Sample> &minutes,
                           const QVector<Sample> &heartRates);

// The "sleep_session" payload the health records use.
QJsonObject payload(const Night &night);

} // namespace SleepNights

#endif // SLEEPNIGHTS_H
