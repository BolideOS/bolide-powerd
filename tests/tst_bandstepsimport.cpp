#include <QtTest>

#include "bandstepsimport.h"

#include <QDateTime>
#include <QFile>
#include <QJsonArray>
#include <QJsonObject>
#include <QTemporaryDir>

namespace {

// UTC-8 without DST keeps local midnights independent of the host tzdata.
const QTimeZone kZone(-8 * 3600);

qint64 localEpoch(int y, int m, int d, int hh, int mm)
{
    return QDateTime(QDate(y, m, d), QTime(hh, mm), kZone).toSecsSinceEpoch();
}

void writeFile(const QString &path, const QByteArray &text)
{
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
    f.write(text);
}

double sumValues(const QJsonArray &rows)
{
    double total = 0;
    for (const QJsonValue &v : rows)
        total += v.toObject().value(QStringLiteral("value")).toDouble();
    return total;
}

} // namespace

class TestBandStepsImport : public QObject
{
    Q_OBJECT

private slots:
    void parsesWindowsAndRejectsBadLines()
    {
        const QByteArray text =
            "# comment\n"
            "enter=1766000000 exit=1766025000 stage=enter boot_id=ab-12\n"
            "enter=1766100000 exit=1766100600 steps=412\n"
            "enter=1766200000\n"                          // no exit
            "enter=1766200000 exit=1766199999\n"          // inverted
            "enter=1766200000 exit=1767800000\n"          // > 14 days
            "enter=100 exit=200\n"                        // clock not set
            "enter=1766300000 exit=1766300100 steps=x\n"  // junk steps
            "enter=1766300000 exit=1766300100 stage=a;b\n" // bad stage
            "garbage\n"
            "\n";
        int rejected = 0;
        const auto windows = BandStepsImport::parseLog(text, &rejected);
        QCOMPARE(windows.size(), 2);
        QCOMPARE(rejected, 7);
        QCOMPARE(windows[0].enterEpoch, qint64(1766000000));
        QCOMPARE(windows[0].exitEpoch, qint64(1766025000));
        QCOMPARE(windows[0].steps, qint64(-1));
        QCOMPARE(windows[0].stage, QStringLiteral("enter"));
        QCOMPARE(windows[0].bootId, QStringLiteral("ab-12"));
        QCOMPARE(windows[1].steps, qint64(412));
    }

    void unknownStepsLeaveOneGapPerLocalDay()
    {
        BandStepsImport::Window w;
        w.enterEpoch = localEpoch(2026, 12, 20, 23, 0);
        w.exitEpoch = localEpoch(2026, 12, 21, 7, 0);
        const auto samples = BandStepsImport::buildSamples(w, kZone);
        QCOMPARE(samples.size(), 2);
        QCOMPARE(samples[0].metric, QStringLiteral("steps_gap"));
        QCOMPARE(samples[0].value, 3600.0);
        QCOMPARE(samples[1].value, 7.0 * 3600.0);
        QCOMPARE(samples[0].metadata.value(QStringLiteral("local_day")).toString(),
                 QStringLiteral("2026-12-20"));
        QCOMPARE(samples[1].metadata.value(QStringLiteral("local_day")).toString(),
                 QStringLiteral("2026-12-21"));
        QCOMPARE(samples[0].metadata.value(QStringLiteral("steps_known")).toBool(), false);
        QCOMPARE(samples[0].ts, w.enterEpoch * 1000);
    }

    void knownStepsAreSplitOverTheWindowWithoutLoss()
    {
        BandStepsImport::Window w;
        w.enterEpoch = localEpoch(2026, 12, 20, 22, 30);
        w.exitEpoch = localEpoch(2026, 12, 21, 1, 30);
        w.steps = 1001;
        const auto samples = BandStepsImport::buildSamples(w, kZone);
        const qint64 midnight = localEpoch(2026, 12, 21, 0, 0);
        double before = 0;
        double after = 0;
        double total = 0;
        qint64 lastTs = 0;
        for (const auto &s : samples) {
            QCOMPARE(s.metric, QStringLiteral("steps"));
            QVERIFY(s.value > 0);
            QVERIFY(s.ts > lastTs);
            lastTs = s.ts;
            QVERIFY(s.ts >= w.enterEpoch * 1000 && s.ts <= w.exitEpoch * 1000);
            total += s.value;
            (s.ts < midnight * 1000 ? before : after) += s.value;
        }
        QCOMPARE(total, 1001.0);
        // 1.5 h before and 1.5 h after local midnight.
        QCOMPARE(before + after, 1001.0);
        QVERIFY(qAbs(before - after) <= 1.0);
        QVERIFY(samples.size() >= 3);
    }

    void fewStepsOverLongWindowStayWhole()
    {
        BandStepsImport::Window w;
        w.enterEpoch = localEpoch(2026, 12, 20, 12, 0);
        w.exitEpoch = localEpoch(2026, 12, 20, 20, 0);
        w.steps = 3;
        const auto samples = BandStepsImport::buildSamples(w, kZone);
        double total = 0;
        for (const auto &s : samples) {
            QVERIFY(s.value >= 1.0);
            total += s.value;
        }
        QCOMPARE(total, 3.0);
        QCOMPARE(samples.size(), 3);
    }

    void importIsIdempotentAndKeepsGapOutOfStepTotals()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        HealthStore store(dir.filePath(QStringLiteral("health.db")));
        const QString log = dir.filePath(QStringLiteral("band-windows.log"));
        const qint64 enter = localEpoch(2026, 12, 20, 23, 0);
        const qint64 exit = localEpoch(2026, 12, 21, 7, 0);
        writeFile(log, QStringLiteral("enter=%1 exit=%2 stage=enter boot_id=ab-12\n")
                           .arg(enter).arg(exit).toUtf8());

        auto r = BandStepsImport::importFile(store, log, exit + 60, kZone);
        QCOMPARE(r.windows, 1);
        QCOMPARE(r.applied, 1);
        QCOMPARE(r.failed, 0);

        r = BandStepsImport::importFile(store, log, exit + 120, kZone);
        QCOMPARE(r.applied, 0);
        QCOMPARE(r.alreadyApplied, 1);

        QVERIFY(store.open());
        const qint64 from = enter * 1000 - 1000;
        const qint64 to = exit * 1000 + 1000;
        const QJsonArray gaps = store.querySamples(QStringLiteral("steps_gap"), from, to);
        QCOMPARE(gaps.size(), 2);
        QCOMPARE(sumValues(gaps), double(exit - enter));
        QCOMPARE(store.querySamples(QStringLiteral("steps"), from, to).size(), 0);

        const qint64 day = localEpoch(2026, 12, 21, 0, 0) * 1000;
        const QJsonObject steps = store.dailyHealthSummary(day, day + 86400000LL, to)
                                      .value(QStringLiteral("steps")).toObject();
        QCOMPARE(steps.value(QStringLiteral("gap_seconds")).toInt(), 7 * 3600);
        QCOMPARE(steps.value(QStringLiteral("gap_windows")).toInt(), 1);
        QCOMPARE(steps.value(QStringLiteral("total")).toInt(), 0);
    }

    void knownStepsCountInDailyTotals()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        HealthStore store(dir.filePath(QStringLiteral("health.db")));
        const QString log = dir.filePath(QStringLiteral("band-windows.log"));
        const qint64 enter = localEpoch(2026, 12, 21, 1, 0);
        const qint64 exit = localEpoch(2026, 12, 21, 5, 0);
        writeFile(log, QStringLiteral("enter=%1 exit=%2 steps=250\n")
                           .arg(enter).arg(exit).toUtf8());
        QCOMPARE(BandStepsImport::importFile(store, log, exit + 5, kZone).applied, 1);
        QCOMPARE(BandStepsImport::importFile(store, log, exit + 9, kZone).applied, 0);

        QVERIFY(store.open());
        const qint64 day = localEpoch(2026, 12, 21, 0, 0) * 1000;
        const QJsonObject steps =
            store.dailyHealthSummary(day, day + 86400000LL, exit * 1000)
                .value(QStringLiteral("steps")).toObject();
        QCOMPARE(steps.value(QStringLiteral("total")).toInt(), 250);
        QCOMPARE(steps.value(QStringLiteral("gap_seconds")).toInt(), 0);
    }

    void futureOrStaleWindowsAreNotApplied()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        HealthStore store(dir.filePath(QStringLiteral("health.db")));
        const QString log = dir.filePath(QStringLiteral("band-windows.log"));
        const qint64 now = localEpoch(2026, 12, 21, 7, 0);
        writeFile(log, QStringLiteral(
                           "enter=%1 exit=%2\n"                    // exit in the future
                           "enter=%3 exit=%4\n")                   // older than 30 days
                           .arg(now - 600).arg(now + 36000)
                           .arg(now - 40 * 86400).arg(now - 39 * 86400).toUtf8());
        const auto r = BandStepsImport::importFile(store, log, now, kZone);
        QCOMPARE(r.windows, 2);
        QCOMPARE(r.deferred, 1);
        QCOMPARE(r.rejected, 1);
        QCOMPARE(r.applied, 0);
    }

    void missingFileIsHarmless()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        HealthStore store(dir.filePath(QStringLiteral("health.db")));
        const auto r = BandStepsImport::importFile(
            store, dir.filePath(QStringLiteral("none.log")), 1766000000, kZone);
        QCOMPARE(r.windows, 0);
        QCOMPARE(r.failed, 0);
        QVERIFY(!store.isOpen());
    }
};

QTEST_MAIN(TestBandStepsImport)
#include "tst_bandstepsimport.moc"
