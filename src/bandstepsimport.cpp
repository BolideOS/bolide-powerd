#include "bandstepsimport.h"

#include <QDate>
#include <QDateTime>
#include <QFile>
#include <QJsonObject>
#include <QRegularExpression>
#include <QStringList>
#include <QtGlobal>
#include <algorithm>
#include <numeric>

namespace BandStepsImport {
namespace {

constexpr qint64 kMinEpoch = 1577836800;            // 2020-01-01: an unset clock is not a window
constexpr qint64 kMaxWindowSeconds = 14 * 24 * 3600;
constexpr qint64 kMaxAgeSeconds = 30 * 24 * 3600;
constexpr qint64 kFutureSlackSeconds = 300;
constexpr qint64 kChunkSeconds = 3600;
constexpr qint64 kMaxSteps = 1000000;
constexpr qint64 kMaxLogBytes = 64 * 1024;

struct Piece {
    qint64 start;
    qint64 end;
};

bool parseInt(const QString &text, qint64 *out)
{
    static const QRegularExpression digits(QStringLiteral("^[0-9]{1,12}$"));
    if (!digits.match(text).hasMatch())
        return false;
    *out = text.toLongLong();
    return true;
}

// Pieces never cross a local midnight and are at most maxSpan long, so every
// piece belongs to exactly one local day.
QVector<Piece> splitWindow(qint64 enter, qint64 exit, const QTimeZone &zone,
                           qint64 maxSpan)
{
    QVector<Piece> pieces;
    const QTimeZone tz = zone.isValid() ? zone : QTimeZone::utc();
    qint64 cursor = enter;
    while (cursor < exit) {
        const QDate day = QDateTime::fromSecsSinceEpoch(cursor, tz).date();
        const qint64 midnight =
            QDateTime(day.addDays(1), QTime(0, 0), tz).toSecsSinceEpoch();
        qint64 end = qMin(exit, cursor + maxSpan);
        if (midnight > cursor)
            end = qMin(end, midnight);
        pieces.append({cursor, end});
        cursor = end;
    }
    return pieces;
}

// Largest-remainder split of total over the piece durations; the shares always
// sum to total and the result does not depend on floating point.
QVector<qint64> allocate(qint64 total, const QVector<Piece> &pieces)
{
    qint64 span = 0;
    for (const Piece &p : pieces)
        span += p.end - p.start;
    QVector<qint64> shares(pieces.size(), 0);
    QVector<qint64> remainders(pieces.size(), 0);
    qint64 given = 0;
    for (int i = 0; i < pieces.size(); ++i) {
        const qint64 weight = pieces[i].end - pieces[i].start;
        shares[i] = total * weight / span;
        remainders[i] = total * weight % span;
        given += shares[i];
    }
    QVector<int> order(pieces.size());
    std::iota(order.begin(), order.end(), 0);
    std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
        return remainders[a] > remainders[b];
    });
    for (qint64 left = total - given, k = 0; left > 0; --left, ++k)
        shares[order[k]] += 1;
    return shares;
}

QJsonObject pieceMetadata(const Window &w, const Piece &p, const QTimeZone &zone)
{
    const QTimeZone tz = zone.isValid() ? zone : QTimeZone::utc();
    QJsonObject m;
    m[QStringLiteral("journal_id")] = journalId(w);
    m[QStringLiteral("reason")] = QStringLiteral("ap_off_band");
    m[QStringLiteral("stage")] = w.stage;
    m[QStringLiteral("boot_id")] = w.bootId;
    m[QStringLiteral("enter_epoch")] = static_cast<double>(w.enterEpoch);
    m[QStringLiteral("exit_epoch")] = static_cast<double>(w.exitEpoch);
    m[QStringLiteral("window_seconds")] =
        static_cast<double>(w.exitEpoch - w.enterEpoch);
    m[QStringLiteral("piece_start_epoch")] = static_cast<double>(p.start);
    m[QStringLiteral("piece_end_epoch")] = static_cast<double>(p.end);
    m[QStringLiteral("local_day")] =
        QDateTime::fromSecsSinceEpoch(p.start, tz).date().toString(Qt::ISODate);
    return m;
}

} // namespace

QVector<Window> parseLog(const QByteArray &text, int *rejected)
{
    QVector<Window> windows;
    int bad = 0;
    static const QRegularExpression stageRe(QStringLiteral("^[A-Za-z0-9_-]{1,32}$"));
    static const QRegularExpression bootRe(QStringLiteral("^[0-9A-Fa-f-]{1,64}$"));
    const QStringList lines = QString::fromUtf8(text).split(QLatin1Char('\n'));
    for (const QString &raw : lines) {
        const QString line = raw.trimmed();
        if (line.isEmpty() || line.startsWith(QLatin1Char('#')))
            continue;
        Window w;
        bool ok = true;
        bool haveEnter = false;
        bool haveExit = false;
        const QStringList tokens = line.split(QRegularExpression(QStringLiteral("\\s+")));
        for (const QString &token : tokens) {
            const int eq = token.indexOf(QLatin1Char('='));
            if (eq <= 0) { ok = false; break; }
            const QString key = token.left(eq);
            const QString value = token.mid(eq + 1);
            if (key == QLatin1String("enter")) {
                haveEnter = parseInt(value, &w.enterEpoch);
                ok = haveEnter;
            } else if (key == QLatin1String("exit")) {
                haveExit = parseInt(value, &w.exitEpoch);
                ok = haveExit;
            } else if (key == QLatin1String("steps")) {
                ok = parseInt(value, &w.steps) && w.steps <= kMaxSteps;
            } else if (key == QLatin1String("stage")) {
                ok = stageRe.match(value).hasMatch();
                w.stage = value;
            } else if (key == QLatin1String("boot_id")) {
                ok = bootRe.match(value).hasMatch();
                w.bootId = value;
            }
            if (!ok)
                break;
        }
        ok = ok && haveEnter && haveExit && w.enterEpoch >= kMinEpoch &&
             w.exitEpoch > w.enterEpoch &&
             w.exitEpoch - w.enterEpoch <= kMaxWindowSeconds;
        if (ok)
            windows.append(w);
        else
            ++bad;
    }
    if (rejected)
        *rejected = bad;
    return windows;
}

QString journalId(const Window &window)
{
    return QStringLiteral("band-window:%1").arg(window.enterEpoch);
}

QVector<HealthStore::Sample> buildSamples(const Window &w, const QTimeZone &zone)
{
    QVector<HealthStore::Sample> out;
    if (w.exitEpoch <= w.enterEpoch)
        return out;

    if (w.steps < 0) {
        for (const Piece &p : splitWindow(w.enterEpoch, w.exitEpoch, zone, kMaxWindowSeconds)) {
            HealthStore::Sample s;
            s.ts = p.start * 1000;
            s.metric = QStringLiteral("steps_gap");
            s.value = static_cast<double>(p.end - p.start);
            s.source = QStringLiteral("band");
            s.sourceTs = w.exitEpoch * 1000;
            s.metadata = pieceMetadata(w, p, zone);
            s.metadata[QStringLiteral("steps_known")] = false;
            out.append(s);
        }
        return out;
    }

    const QVector<Piece> pieces = splitWindow(w.enterEpoch, w.exitEpoch, zone, kChunkSeconds);
    const QVector<qint64> shares = allocate(w.steps, pieces);
    for (int i = 0; i < pieces.size(); ++i) {
        if (shares[i] <= 0)
            continue;
        HealthStore::Sample s;
        s.ts = (pieces[i].start + (pieces[i].end - pieces[i].start) / 2) * 1000;
        s.metric = QStringLiteral("steps");
        s.value = static_cast<double>(shares[i]);
        s.source = QStringLiteral("band_mcu");
        s.sourceTs = w.exitEpoch * 1000;
        s.metadata = pieceMetadata(w, pieces[i], zone);
        s.metadata[QStringLiteral("steps_known")] = true;
        s.metadata[QStringLiteral("window_steps")] = static_cast<double>(w.steps);
        s.metadata[QStringLiteral("allocation")] = QStringLiteral("proportional");
        out.append(s);
    }
    return out;
}

Result importFile(HealthStore &store, const QString &path, qint64 nowEpoch,
                  const QTimeZone &zone)
{
    Result result;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return result;
    const QByteArray text = file.read(kMaxLogBytes);
    file.close();

    QVector<Window> windows = parseLog(text, &result.rejected);
    if (windows.isEmpty())
        return result;

    const bool wasOpen = store.isOpen();
    if (!wasOpen && !store.open()) {
        result.failed = windows.size();
        return result;
    }
    for (const Window &w : windows) {
        ++result.windows;
        if (w.exitEpoch > nowEpoch + kFutureSlackSeconds) {
            ++result.deferred;
            continue;
        }
        if (w.exitEpoch < nowEpoch - kMaxAgeSeconds) {
            ++result.rejected;
            continue;
        }
        switch (store.replayJournal(journalId(w), buildSamples(w, zone), nullptr)) {
        case HealthStore::ReplayResult::Applied: ++result.applied; break;
        case HealthStore::ReplayResult::AlreadyApplied: ++result.alreadyApplied; break;
        case HealthStore::ReplayResult::Failed: ++result.failed; break;
        }
    }
    if (!wasOpen)
        store.close();
    return result;
}

} // namespace BandStepsImport
