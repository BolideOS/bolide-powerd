#ifndef BANDSTEPSIMPORT_H
#define BANDSTEPSIMPORT_H

#include <QByteArray>
#include <QString>
#include <QTimeZone>
#include <QVector>

#include "healthstore.h"

// Accounts for the steps of a Power Saver (BAND) window, when the AP is off and
// the sensor-hub MCU runs the wristband.
//
// The MCU face shows the MCU's own persisted daily total. The step counter that
// SensorFW exposes is the raw motion counter, which restarts at the MCU reset
// the BAND exit hook performs, so those steps never reach the health store. The
// exit hook therefore appends one line per window to the window log:
//
//   enter=<epoch s> exit=<epoch s> stage=<name> boot_id=<id> [steps=<n>]
//
// A window without steps= leaves an honest "steps_gap" marker per local day it
// touches (the daily summary reports the unknown seconds); a window with steps=
// (reserved for an AP-readable MCU total) is spread over the window as ordinary
// "steps" rows. Each window is applied exactly once, keyed by its enter time.
namespace BandStepsImport {

struct Window {
    qint64 enterEpoch = 0;
    qint64 exitEpoch = 0;
    qint64 steps = -1;   // -1: the MCU total is not known
    QString stage;
    QString bootId;
};

struct Result {
    int windows = 0;
    int applied = 0;
    int alreadyApplied = 0;
    int deferred = 0;    // exit time is in the future: the clock is not trusted yet
    int rejected = 0;
    int failed = 0;
};

QVector<Window> parseLog(const QByteArray &text, int *rejected = nullptr);
QString journalId(const Window &window);
QVector<HealthStore::Sample> buildSamples(const Window &window,
                                          const QTimeZone &zone);
Result importFile(HealthStore &store, const QString &path, qint64 nowEpoch,
                  const QTimeZone &zone = QTimeZone::systemTimeZone());

} // namespace BandStepsImport

#endif // BANDSTEPSIMPORT_H
