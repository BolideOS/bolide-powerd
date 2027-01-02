#include <QtTest>

#include "mcuhistorysync.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>

namespace {

double sumValues(const QJsonArray &rows)
{
    double total = 0;
    for (const QJsonValue &v : rows)
        total += v.toObject().value(QStringLiteral("value")).toDouble();
    return total;
}

HealthStore::Sample sample(qint64 tsSec, const char *metric, double value,
                           const char *source, double extra = 0)
{
    HealthStore::Sample s;
    s.ts = tsSec * 1000;
    s.metric = QString::fromLatin1(metric);
    s.value = value;
    s.source = QString::fromLatin1(source);
    s.sourceTs = s.ts;
    if (extra > 0)
        s.metadata[QStringLiteral("x")] = extra;
    return s;
}

double stepsTotal(const HealthStore &store, qint64 fromSec, qint64 toSec)
{
    return sumValues(store.querySamples(
        QStringLiteral("steps"), fromSec * 1000, toSec * 1000, 10000));
}

// Seconds of a local time on the day `daysAgo` days back.
qint64 localSec(int daysAgo, int hour, int minute = 0)
{
    return QDateTime(QDate::currentDate().addDays(-daysAgo),
                     QTime(hour, minute)).toSecsSinceEpoch();
}

QVector<HealthStore::Sample> sleepMinutes(qint64 fromSec, qint64 toSec,
                                          int state)
{
    QVector<HealthStore::Sample> samples;
    for (qint64 ts = fromSec; ts < toSec; ts += 60)
        samples.append(sample(ts, "mcu_sleep", state, "mcu_hist"));
    return samples;
}

bool importSleep(HealthStore *store, const QVector<HealthStore::Sample> &part)
{
    return store->importMcuRange(QStringLiteral("sleep"), part.first().ts,
                                 part.last().ts + 60000, part).ok;
}

QJsonArray nights(const HealthStore &store)
{
    return store.importedHealthRecords(
        QStringLiteral("sleep_session"), 0, 100)
        .value(QStringLiteral("records")).toArray();
}

} // namespace

class TestMcuHistorySync : public QObject
{
    Q_OBJECT

private:
    // A stand-in for bolide-mcu-listen: one record per requested range, 10
    // steps / 70 bpm / sleep state 1, or an MCU that does not answer.
    static QString writeFakeClient(const QTemporaryDir &dir, bool failing)
    {
        const QString path = dir.filePath(QStringLiteral("fake-listen.sh"));
        QFile f(path);
        if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
            return QString();
        if (failing) {
            f.write("#!/bin/sh\necho \"error $2 stage=first\"\nexit 8\n");
        } else {
            f.write("#!/bin/sh\n"
                    "kind=$2; from=$3; to=$4; t=$((from + 120))\n"
                    "case $kind in\n"
                    "act) echo \"rec act $t steps=10 cal=2 dist=7 height=0 sport=0 exercise=0\"\n"
                    "     echo \"rec act $((t + 60)) steps=0 cal=1 dist=0 height=0 sport=0 exercise=0\";;\n"
                    "hr) echo \"rec hr $t 70 6\";;\n"
                    "sleep) echo \"rec sleep $t 1\";;\n"
                    "esac\n"
                    "echo \"done $kind packages=1 received=1 records=1\"\n");
        }
        f.close();
        f.setPermissions(f.permissions() | QFileDevice::ExeUser);
        return path;
    }

private slots:
    void parsesRecordsAndKeepsOnlyCompleteMinutesInRange()
    {
        const QByteArray out =
            "rec act 1798000060 steps=12 cal=3 dist=8 height=0 sport=2 exercise=0\n"
            "rec act 1798000120 steps=0 cal=1 dist=0 height=0 sport=0 exercise=0\n"
            "rec act 1798000180 steps=5000 cal=1 dist=0 height=0 sport=0 exercise=0\n"
            "rec act 1797999000 steps=9 cal=1 dist=1 height=0 sport=0 exercise=0\n"
            "rec act 1798000600 steps=9 cal=1 dist=1 height=0 sport=0 exercise=0\n"
            "rec act 5 steps=9 cal=1 dist=1 height=0 sport=0 exercise=0\n"
            "rec hr 1798000060 70 6\n"
            "done act packages=1 received=1 records=6 steps=21 calories=3 distance=9\n";
        const McuHistory::Pull pull = McuHistory::parsePull(
            out, QStringLiteral("act"), 1798000000, 1798000600);
        QVERIFY(pull.complete);
        QCOMPARE(pull.records, 1);
        QCOMPARE(pull.rejected, 4);
        QCOMPARE(pull.samples.size(), 1);
        const HealthStore::Sample &s = pull.samples[0];
        QCOMPARE(s.ts, qint64(1798000060) * 1000);
        QCOMPARE(s.metric, QStringLiteral("steps"));
        QCOMPARE(s.source, QStringLiteral("mcu_hist"));
        QCOMPARE(s.value, 12.0);
        QCOMPARE(s.quality, 0);
        QCOMPARE(s.metadata.value(QStringLiteral("calories")).toInt(), 3);
        QCOMPARE(s.metadata.value(QStringLiteral("distance_m")).toInt(), 8);
    }

    void parsesHeartRateAndSleep()
    {
        const McuHistory::Pull hr = McuHistory::parsePull(
            "rec hr 1798000060 70 6\n"
            "rec hr 1798000180 0 0\n"
            "rec hr 1798000240 250 3\n"
            "done hr packages=1 received=1 records=3\n",
            QStringLiteral("hr"), 1798000000, 1798001000);
        QVERIFY(hr.complete);
        QCOMPARE(hr.samples.size(), 2);
        QCOMPARE(hr.samples[0].metric, QStringLiteral("hr"));
        QCOMPARE(hr.samples[0].quality, 0);
        QCOMPARE(hr.samples[0].metadata.value(QStringLiteral("mcu_quality")).toInt(), 6);
        QCOMPARE(hr.samples[1].quality, 2);

        const McuHistory::Pull sleep = McuHistory::parsePull(
            "rec sleep 1798000060 0\nrec sleep 1798000120 2\n"
            "done sleep packages=1 received=1 minutes=2 s0=1 s1=0 s2=1 s3=0\n",
            QStringLiteral("sleep"), 1798000000, 1798001000);
        QVERIFY(sleep.complete);
        QCOMPARE(sleep.samples.size(), 2);
        QCOMPARE(sleep.samples[1].metric, QStringLiteral("mcu_sleep"));
        QCOMPARE(sleep.samples[1].value, 2.0);
    }

    void aPullWithoutDoneOrWithAnErrorIsNotComplete()
    {
        QVERIFY(!McuHistory::parsePull("rec hr 1798000060 70 6\n",
                    QStringLiteral("hr"), 1798000000, 1798001000).complete);
        QVERIFY(!McuHistory::parsePull(
                    "error sleep stage=package index=1\ndone sleep packages=1\n",
                    QStringLiteral("sleep"), 1798000000, 1798001000).complete);
        QVERIFY(!McuHistory::parsePull("done act packages=1\n",
                    QStringLiteral("hr"), 1798000000, 1798001000).complete);
    }

    void mcuStepsReplaceOverlappingLinuxStepsWithoutDoubleCounting()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        HealthStore store(dir.filePath(QStringLiteral("health.db")));
        QVERIFY(store.open());
        const qint64 t0 = 1798000000;
        // Linux saw 27 steps inside the pull and a burst after it. BAND left one
        // gap the pull fully covers, one that runs past its end, and one after.
        QVERIFY(store.writeSamples({
            sample(t0 + 500, "steps", 27, "sensorfw"),
            sample(t0 + 700, "steps", 4, "sensorfw"),
            sample(t0 + 100, "steps", 6, "band_mcu"),
            sample(t0 + 100, "steps_gap", 300, "band"),
            sample(t0 + 550, "steps_gap", 300, "band"),
            sample(t0 + 650, "steps_gap", 300, "band"),
        }));

        QVector<HealthStore::Sample> mcu = {
            sample(t0 + 120, "steps", 20, "mcu_hist"),
            sample(t0 + 480, "steps", 27, "mcu_hist"),
        };
        const auto r = store.importMcuRange(
            QStringLiteral("act"), t0 * 1000, (t0 + 600) * 1000, mcu);
        QVERIFY(r.ok);
        QCOMPARE(r.inserted, 2);
        QCOMPARE(r.superseded, 2);
        QCOMPARE(r.gapsResolved, 1);

        // 20 + 27 from the MCU, plus the Linux burst after the pull.
        QCOMPARE(stepsTotal(store, t0, t0 + 1000), 51.0);
        QCOMPARE(sumValues(store.querySamples(QStringLiteral("steps_gap"),
                                              t0 * 1000, (t0 + 1000) * 1000)),
                 600.0);

        // The same pull again, and a pull with a later tail, change nothing.
        QVERIFY(store.importMcuRange(QStringLiteral("act"), t0 * 1000,
                                     (t0 + 600) * 1000, mcu).ok);
        QCOMPARE(stepsTotal(store, t0, t0 + 1000), 51.0);
        QCOMPARE(store.querySamples(QStringLiteral("steps"), t0 * 1000,
                                    (t0 + 1000) * 1000).size(), 3);
        QCOMPARE(sumValues(store.querySamples(QStringLiteral("steps_superseded"),
                                              t0 * 1000, (t0 + 1000) * 1000)),
                 33.0);
    }

    void emptyPullNeverRelabelsAnything()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        HealthStore store(dir.filePath(QStringLiteral("health.db")));
        QVERIFY(store.open());
        QVERIFY(store.writeSamples({sample(1798000100, "steps", 8, "sensorfw")}));
        QVERIFY(!store.importMcuRange(QStringLiteral("act"), 1798000000000LL,
                                      1798000600000LL, {}).ok);
        QCOMPARE(stepsTotal(store, 1798000000, 1798000600), 8.0);
    }

    void heartRateAndSleepPullsReplaceTheirOwnRowsOnly()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        HealthStore store(dir.filePath(QStringLiteral("health.db")));
        QVERIFY(store.open());
        const qint64 t0 = 1798000000;
        QVERIFY(store.writeSamples({sample(t0 + 60, "hr", 61, "sensorfw")}));
        const QVector<HealthStore::Sample> hr = {sample(t0 + 120, "hr", 72, "mcu_hist")};
        QVERIFY(store.importMcuRange(QStringLiteral("hr"), t0 * 1000,
                                     (t0 + 600) * 1000, hr).ok);
        QVERIFY(store.importMcuRange(QStringLiteral("hr"), t0 * 1000,
                                     (t0 + 600) * 1000, hr).ok);
        QCOMPARE(store.querySamples(QStringLiteral("hr"), t0 * 1000,
                                    (t0 + 600) * 1000).size(), 2);

        const QVector<HealthStore::Sample> sleep = {sample(t0 + 120, "mcu_sleep", 1, "mcu_hist")};
        QVERIFY(store.importMcuRange(QStringLiteral("sleep"), t0 * 1000,
                                     (t0 + 600) * 1000, sleep).ok);
        QCOMPARE(store.querySamples(QStringLiteral("mcu_sleep"), t0 * 1000,
                                    (t0 + 600) * 1000).size(), 1);
    }

    void syncPullsEveryKindAndIsRateLimited()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        HealthStore store(dir.filePath(QStringLiteral("health.db")));
        QVERIFY(store.open());
        const qint64 nowS = QDateTime::currentSecsSinceEpoch();
        // SensorFW steps from an hour ago are inside the pulled range; the
        // ones from the last seconds are in the minute that is not complete.
        QVERIFY(store.writeSamples({
            sample(nowS - 3600, "steps", 9, "sensorfw"),
            sample(nowS - 5, "steps", 3, "sensorfw"),
        }));

        McuHistorySync sync(&store);
        sync.setProgram(writeFakeClient(dir, false));
        QSignalSpy imported(&sync, &McuHistorySync::dataImported);
        QSignalSpy finished(&sync, &McuHistorySync::syncFinished);
        QVERIFY(sync.requestSync(QStringLiteral("test")));
        QVERIFY(sync.running());
        QVERIFY(!sync.requestSync(QStringLiteral("again")));
        QVERIFY(finished.wait(20000));
        QCOMPARE(finished.first().first().toBool(), true);
        QVERIFY(!sync.running());

        QStringList metrics;
        for (const auto &args : imported)
            metrics << args.first().toString();
        QVERIFY(metrics.contains(QStringLiteral("steps")));
        QVERIFY(metrics.contains(QStringLiteral("hr")));
        QVERIFY(metrics.contains(QStringLiteral("mcu_sleep")));

        // Three one-day pulls: 10 steps each from the MCU, the hour-old Linux
        // row superseded, the Linux row of the open minute kept.
        QCOMPARE(stepsTotal(store, nowS - 4 * 86400, nowS + 60), 33.0);
        QVERIFY(store.syncWatermark(QStringLiteral("mcu_act")) > 0);
        QVERIFY(store.syncWatermark(QStringLiteral("mcu_hr")) > 0);
        QVERIFY(store.syncWatermark(QStringLiteral("mcu_sleep")) > 0);

        // Within the minimum interval a trigger does not start another pull.
        QVERIFY(!sync.requestSync(QStringLiteral("soon")));
    }

    void anMcuThatDoesNotAnswerLeavesTheStoreAndWatermarksAlone()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        HealthStore store(dir.filePath(QStringLiteral("health.db")));
        QVERIFY(store.open());
        const qint64 nowS = QDateTime::currentSecsSinceEpoch();
        QVERIFY(store.writeSamples({sample(nowS - 3600, "steps", 9, "sensorfw")}));

        McuHistorySync sync(&store);
        sync.setProgram(writeFakeClient(dir, true));
        sync.setRetryDelayMs(10);
        QSignalSpy finished(&sync, &McuHistorySync::syncFinished);
        QVERIFY(sync.requestSync(QStringLiteral("test")));
        QVERIFY(finished.wait(20000));
        QCOMPARE(finished.first().first().toBool(), false);
        QCOMPARE(stepsTotal(store, nowS - 4 * 86400, nowS + 60), 9.0);
        QCOMPARE(store.syncWatermark(QStringLiteral("mcu_act")), qint64(0));
        // A failure backs off instead of hammering the MCU.
        QVERIFY(!sync.requestSync(QStringLiteral("retry")));
    }

    void theMinutesOfANightBecomeOneSleepRecord()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        HealthStore store(dir.filePath(QStringLiteral("health.db")));
        QVERIFY(store.open());

        // A nap is not a night.
        QVERIFY(importSleep(&store, sleepMinutes(
            localSec(1, 14), localSec(1, 15, 30), 1)));
        QVERIFY(nights(store).isEmpty());

        // Asleep from 20:00, and pulled before midnight for the first time.
        QVector<HealthStore::Sample> hr;
        for (qint64 ts = localSec(1, 20); ts < localSec(0, 5); ts += 120)
            hr.append(sample(ts, "hr", ts < localSec(0, 1) ? 60 : 50,
                             "mcu_hist"));
        QVERIFY(store.importMcuRange(QStringLiteral("hr"), hr.first().ts,
                                     hr.last().ts + 60000, hr).ok);
        QVERIFY(importSleep(&store, sleepMinutes(
            localSec(1, 20), localSec(1, 23, 30), 1)));
        QCOMPARE(nights(store).size(), 1);

        // Deep sleep, 40 minutes awake, and light sleep until 05:00.
        QVector<HealthStore::Sample> rest = sleepMinutes(
            localSec(1, 23, 30), localSec(0, 1), 2);
        rest += sleepMinutes(localSec(0, 1), localSec(0, 1, 40), 0);
        rest += sleepMinutes(localSec(0, 1, 40), localSec(0, 5), 1);
        rest += sleepMinutes(localSec(0, 5), localSec(0, 5, 30), 0);
        QVERIFY(importSleep(&store, rest));

        const QJsonArray records = nights(store);
        QCOMPARE(records.size(), 1);
        const QJsonObject record = records.first().toObject();
        const QJsonObject night =
            record.value(QStringLiteral("payload")).toObject();
        // Fitness rejects a record whose hash does not match.
        QCOMPARE(record.value(QStringLiteral("payload_hash")).toString(),
                 QString::fromLatin1(QCryptographicHash::hash(
                     QJsonDocument(night).toJson(QJsonDocument::Compact),
                     QCryptographicHash::Sha256).toHex()));
        const auto number = [&night](const char *key) {
            return night.value(QLatin1String(key)).toVariant().toLongLong();
        };
        QCOMPARE(number("start_time"), localSec(1, 20));
        QCOMPARE(number("end_time"), localSec(0, 5));
        QCOMPARE(number("light_minutes"), qint64(210 + 200));
        QCOMPARE(number("deep_minutes"), qint64(90));
        QCOMPARE(number("awake_minutes"), qint64(40));
        QCOMPARE(number("duration_minutes"), qint64(500));
        QCOMPARE(number("overnight_resting_hr"), qint64(50));
        QVector<int> stages;
        for (const QJsonValue &change :
                 night.value(QStringLiteral("stage_timeline")).toArray())
            stages.append(
                change.toObject().value(QStringLiteral("stage")).toInt());
        QCOMPARE(stages, (QVector<int>{1, 2, 0, 1}));

        const QJsonObject summary = store.dailyHealthSummary(
            localSec(0, 0) * 1000, localSec(0, 8) * 1000,
            localSec(0, 8) * 1000)
            .value(QStringLiteral("sleep")).toObject();
        QCOMPARE(summary.value(QStringLiteral("source")).toString(),
                 QStringLiteral("sensor_hub"));
        QCOMPARE(summary.value(QStringLiteral("deep_minutes")).toInt(), 90);
    }

    void nightsAreMadeOfOlderMinutesAndGoWithThem()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        HealthStore store(dir.filePath(QStringLiteral("health.db")));
        QVERIFY(store.open());
        // As an earlier powerd left them: minutes without nights.
        QVERIFY(store.writeSamples(
            sleepMinutes(localSec(5, 1), localSec(5, 7), 1)));
        QVERIFY(store.writeSamples(
            sleepMinutes(localSec(2, 1), localSec(2, 6), 2)));
        QVERIFY(nights(store).isEmpty());
        store.close();
        QVERIFY(store.open());
        QCOMPARE(nights(store).size(), 2);

        QVERIFY(store.pruneOlderThan(3));
        QCOMPARE(nights(store).size(), 1);
        QCOMPARE(nights(store).first().toObject()
                     .value(QStringLiteral("payload")).toObject()
                     .value(QStringLiteral("deep_minutes")).toInt(), 300);
    }

    void aSwitchedOffKindIsSkippedForGood()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        HealthStore store(dir.filePath(QStringLiteral("health.db")));
        QVERIFY(store.open());
        bool hrOn = false;
        McuHistorySync sync(&store);
        sync.setProgram(writeFakeClient(dir, false));
        sync.setMinIntervalSeconds(0);
        sync.setKindFilter([&hrOn](const QString &kind) {
            return kind != QLatin1String("hr") || hrOn;
        });
        QSignalSpy imported(&sync, &McuHistorySync::dataImported);
        QSignalSpy finished(&sync, &McuHistorySync::syncFinished);
        QVERIFY(sync.requestSync(QStringLiteral("test")));
        QVERIFY(finished.wait(20000));
        const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
        QVERIFY(store.syncWatermark(QStringLiteral("mcu_hr")) >= nowMs - 60000);

        // Switched back on: the period it was off stays skipped.
        hrOn = true;
        imported.clear();
        sync.applyKindFilter();
        sync.requestSync(QStringLiteral("back on"));
        if (sync.running())
            QVERIFY(finished.wait(20000));
        for (const auto &args : imported)
            QVERIFY(args.first().toString() != QStringLiteral("hr"));
        QCOMPARE(store.querySamples(QStringLiteral("hr"), 0, nowMs).size(), 0);
    }

    void aClosedGateStopsARunningPull()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        HealthStore store(dir.filePath(QStringLiteral("health.db")));
        QVERIFY(store.open());
        McuHistorySync sync(&store);
        sync.setProgram(writeFakeClient(dir, false));
        QSignalSpy finished(&sync, &McuHistorySync::syncFinished);
        QVERIFY(sync.requestSync(QStringLiteral("test")));
        sync.abort();
        QVERIFY(!sync.running());
        QCOMPARE(finished.size(), 1);
        QCOMPARE(finished.first().first().toBool(), false);
        QCOMPARE(store.syncWatermark(QStringLiteral("mcu_act")), qint64(0));
        // Stopping is not a failure: the next trigger pulls at once.
        QVERIFY(sync.requestSync(QStringLiteral("after")));
        QVERIFY(finished.wait(20000));
        QCOMPARE(finished.last().first().toBool(), true);
    }

    void aMissingClientADisabledSyncOrAClosedGateDoesNothing()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        HealthStore store(dir.filePath(QStringLiteral("health.db")));
        McuHistorySync sync(&store);
        sync.setProgram(dir.filePath(QStringLiteral("absent")));
        QVERIFY(!sync.requestSync(QStringLiteral("test")));
        sync.setProgram(writeFakeClient(dir, false));
        sync.setEnabled(false);
        QVERIFY(!sync.requestSync(QStringLiteral("test")));
        sync.setEnabled(true);
        sync.setGate([] { return false; });
        QVERIFY(!sync.requestSync(QStringLiteral("test")));
        QVERIFY(!store.isOpen());
    }
};

QTEST_MAIN(TestMcuHistorySync)
#include "tst_mcuhistorysync.moc"
