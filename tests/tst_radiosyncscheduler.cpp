#include <QtTest/QtTest>

#include "radiosyncscheduler.h"

class TestRadioSyncScheduler : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase();
    void testNextFireFollowsTheStartTime_data();
    void testNextFireFollowsTheStartTime();
    void testNextFireIsOffWithoutAValidSchedule();
    void testNextFireSurvivesClockChanges();
    void testSettingsAreCheckedAndSurviveARestart();
    void testInstantIsForBluetoothWhereAllowed();
    void testAFailedSaveChangesNothing();
    void testFiringStartsOnlyTheDueRadioAndMovesOn();
    void testRescheduleFollowsTheTimeZone();
    void testFiringRecordsWhatTheStarterSaid();
};

namespace {

qint64 localMs(const char *dateTime)
{
    return QDateTime::fromString(QLatin1String(dateTime), Qt::ISODate)
        .toMSecsSinceEpoch();
}

QString localText(qint64 ms)
{
    return QDateTime::fromMSecsSinceEpoch(ms).toString(
        QStringLiteral("yyyy-MM-dd HH:mm"));
}

RadioSyncScheduler::Schedule makeSchedule(int interval, int hour, int minute)
{
    RadioSyncScheduler::Schedule schedule;
    schedule.intervalMinutes = interval;
    schedule.startMinute = hour * 60 + minute;
    return schedule;
}

} // namespace

void TestRadioSyncScheduler::initTestCase()
{
    // Clock changes are the part that depends on the zone.
    qputenv("TZ", "America/Los_Angeles");
    tzset();
}

void TestRadioSyncScheduler::testNextFireFollowsTheStartTime_data()
{
    QTest::addColumn<int>("interval");
    QTest::addColumn<int>("startHour");
    QTest::addColumn<int>("startMinute");
    QTest::addColumn<QString>("now");
    QTest::addColumn<QString>("expected");

    QTest::newRow("30m, before the first")
        << 30 << 0 << 10 << "2026-12-17T07:55:00" << "2026-12-17 08:10";
    QTest::newRow("30m, between")
        << 30 << 0 << 10 << "2026-12-17T08:15:00" << "2026-12-17 08:40";
    QTest::newRow("1h")
        << 60 << 6 << 45 << "2026-12-17T08:50:00" << "2026-12-17 09:45";
    QTest::newRow("2h from 08:00, before")
        << 120 << 8 << 0 << "2026-12-17T07:00:00" << "2026-12-17 08:00";
    QTest::newRow("2h from 08:00, exactly on a fire time moves on")
        << 120 << 8 << 0 << "2026-12-17T08:00:00" << "2026-12-17 10:00";
    QTest::newRow("2h from 08:00, rolls over midnight")
        << 120 << 8 << 0 << "2026-12-17T23:30:00" << "2026-12-18 00:00";
    QTest::newRow("4h from 09:15 also runs earlier in the day")
        << 240 << 9 << 15 << "2026-12-17T00:00:00" << "2026-12-17 01:15";
    QTest::newRow("4h from 09:15, late evening")
        << 240 << 9 << 15 << "2026-12-17T22:00:00" << "2026-12-18 01:15";
    QTest::newRow("8h from 07:30")
        << 480 << 7 << 30 << "2026-12-17T08:00:00" << "2026-12-17 15:30";
    QTest::newRow("12h from 06:00")
        << 720 << 6 << 0 << "2026-12-17T06:01:00" << "2026-12-17 18:00";
    QTest::newRow("24h is once a day, later today")
        << 1440 << 21 << 30 << "2026-12-17T08:00:00" << "2026-12-17 21:30";
    QTest::newRow("24h is once a day, tomorrow")
        << 1440 << 6 << 30 << "2026-12-17T06:30:00" << "2026-12-18 06:30";
    QTest::newRow("24h at midnight")
        << 1440 << 0 << 0 << "2026-12-17T12:00:00" << "2026-12-18 00:00";
    QTest::newRow("end of the year")
        << 1440 << 6 << 30 << "2026-12-31T07:00:00" << "2027-01-01 06:30";
}

void TestRadioSyncScheduler::testNextFireFollowsTheStartTime()
{
    QFETCH(int, interval);
    QFETCH(int, startHour);
    QFETCH(int, startMinute);
    QFETCH(QString, now);
    QFETCH(QString, expected);

    const qint64 next = RadioSyncScheduler::nextFireMs(
        makeSchedule(interval, startHour, startMinute),
        localMs(now.toLatin1().constData()));
    QCOMPARE(localText(next), expected);
}

void TestRadioSyncScheduler::testNextFireIsOffWithoutAValidSchedule()
{
    const qint64 now = localMs("2026-12-17T08:00:00");
    QCOMPARE(RadioSyncScheduler::nextFireMs(makeSchedule(0, 8, 0), now),
             qint64(-1));
    QCOMPARE(RadioSyncScheduler::nextFireMs(makeSchedule(45, 8, 0), now),
             qint64(-1));
    RadioSyncScheduler::Schedule outOfRange;
    outOfRange.intervalMinutes = 60;
    outOfRange.startMinute = 24 * 60;
    QCOMPARE(RadioSyncScheduler::nextFireMs(outOfRange, now), qint64(-1));
    outOfRange.startMinute = -1;
    QCOMPARE(RadioSyncScheduler::nextFireMs(outOfRange, now), qint64(-1));
}

void TestRadioSyncScheduler::testNextFireSurvivesClockChanges()
{
    // 2026-03-08 02:00 -> 03:00 skips an hour; 2026-11-01 01:00-02:00 repeats.
    // The 24 h run at 02:30 must still fire on the day of the skipped hour.
    QCOMPARE(localText(RadioSyncScheduler::nextFireMs(
                 makeSchedule(1440, 2, 30), localMs("2026-03-07T20:00:00"))),
             QStringLiteral("2026-03-08 03:30"));
    QCOMPARE(localText(RadioSyncScheduler::nextFireMs(
                 makeSchedule(60, 2, 30), localMs("2026-03-08T01:45:00"))),
             QStringLiteral("2026-03-08 03:30"));
    const struct { const char *from; int interval; int startMinute; } runs[] = {
        {"2026-03-07T20:00:00", 60, 30},
        {"2026-03-07T20:00:00", 1440, 2 * 60 + 30},
        {"2026-03-07T20:00:00", 120, 0},
        {"2026-03-07T20:00:00", 30, 15},
        {"2026-10-31T20:00:00", 60, 30},
        {"2026-10-31T20:00:00", 30, 0},
        {"2026-10-31T20:00:00", 1440, 1 * 60 + 30},
    };
    for (const auto &run : runs) {
        const int interval = run.interval;
        RadioSyncScheduler::Schedule schedule;
        schedule.intervalMinutes = interval;
        schedule.startMinute = run.startMinute;
        qint64 at = localMs(run.from);
        const qint64 end = at + 4LL * 24 * 3600 * 1000;
        int fires = 0;
        while (at < end) {
            const qint64 next = RadioSyncScheduler::nextFireMs(schedule, at);
            QVERIFY2(next > at, run.from);
            // The skipped hour can only delay a fire, never lose a day.
            QVERIFY2(next - at <= (interval + 60LL) * 60 * 1000, run.from);
            at = next;
            ++fires;
        }
        QVERIFY2(fires >= 4, run.from);
    }
}

void TestRadioSyncScheduler::testSettingsAreCheckedAndSurviveARestart()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("config/radio-sync.json"));
    const qint64 now = localMs("2026-12-17T07:00:00");
    {
        RadioSyncScheduler scheduler(path);
        scheduler.setClock([now] { return now; });
        scheduler.start();
        QSignalSpy changes(&scheduler, &RadioSyncScheduler::scheduleChanged);
        QVERIFY(!scheduler.schedule(QStringLiteral("wifi")).enabled());

        QVERIFY(!scheduler.setSchedule(QStringLiteral("nfc"), 60, 0));
        QVERIFY(!scheduler.setSchedule(QStringLiteral("wifi"), 45, 0));
        QVERIFY(!scheduler.setSchedule(QStringLiteral("wifi"), 60, 1440));
        QVERIFY(!scheduler.setSchedule(QStringLiteral("wifi"), 60, -1));
        QVERIFY(!scheduler.setSchedule(QStringLiteral("wifi"), -60, 0));
        QCOMPARE(changes.count(), 0);
        QVERIFY(!scheduler.schedule(QStringLiteral("wifi")).enabled());

        for (const int interval : RadioSyncScheduler::intervals())
            QVERIFY(scheduler.setSchedule(QStringLiteral("bluetooth"),
                                          interval, 8 * 60));
        QVERIFY(scheduler.setSchedule(QStringLiteral("bluetooth"), 120, 8 * 60));
        QVERIFY(scheduler.setSchedule(QStringLiteral("wifi"), 1440, 21 * 60 + 5));
        QCOMPARE(changes.count(), RadioSyncScheduler::intervals().count() + 2);

        const QJsonObject json = scheduler.toJson();
        const QJsonObject bluetooth =
            json.value(QStringLiteral("bluetooth")).toObject();
        QCOMPARE(bluetooth.value(QStringLiteral("interval_minutes")).toInt(), 120);
        QCOMPARE(bluetooth.value(QStringLiteral("start_minute")).toInt(), 480);
        QCOMPARE(qint64(bluetooth.value(QStringLiteral("next_fire")).toDouble()),
                 localMs("2026-12-17T08:00:00") / 1000);
        QCOMPARE(qint64(json.value(QStringLiteral("wifi")).toObject()
                            .value(QStringLiteral("next_fire")).toDouble()),
                 localMs("2026-12-17T21:05:00") / 1000);
    }
    {
        RadioSyncScheduler scheduler(path);
        scheduler.setClock([now] { return now; });
        scheduler.start();
        QCOMPARE(scheduler.schedule(QStringLiteral("bluetooth")).intervalMinutes,
                 120);
        QCOMPARE(scheduler.schedule(QStringLiteral("bluetooth")).startMinute, 480);
        QCOMPARE(scheduler.schedule(QStringLiteral("wifi")).intervalMinutes, 1440);
        QCOMPARE(scheduler.schedule(QStringLiteral("wifi")).startMinute, 1265);
        // Off keeps the start time for the next time it is switched on.
        QVERIFY(scheduler.setSchedule(QStringLiteral("wifi"), 0, 1265));
        QCOMPARE(qint64(scheduler.toJson().value(QStringLiteral("wifi"))
                            .toObject().value(QStringLiteral("next_fire"))
                            .toDouble()), qint64(-1));
    }
    {
        // Unreadable or out-of-range files leave the schedule off.
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        file.write("{\"bluetooth\":{\"interval_minutes\":45,\"start_minute\":8},"
                   "\"wifi\":{\"interval_minutes\":60,\"start_minute\":9999}}");
        file.close();
        RadioSyncScheduler scheduler(path);
        scheduler.start();
        QVERIFY(!scheduler.schedule(QStringLiteral("bluetooth")).enabled());
        QVERIFY(!scheduler.schedule(QStringLiteral("wifi")).enabled());
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        file.write("not json");
        file.close();
        RadioSyncScheduler broken(path);
        broken.start();
        QVERIFY(!broken.schedule(QStringLiteral("bluetooth")).enabled());
    }
}

void TestRadioSyncScheduler::testInstantIsForBluetoothWhereAllowed()
{
    QTemporaryDir dir;
    const QString path = dir.filePath("radio-sync.json");
    const int instant = RadioSyncScheduler::INSTANT;
    {
        RadioSyncScheduler plain(path);
        QVERIFY(!plain.setSchedule("bluetooth", instant, 0));
    }
    {
        RadioSyncScheduler scheduler(path);
        scheduler.setInstantAllowed();
        scheduler.start();
        QVERIFY(!scheduler.setSchedule("wifi", instant, 0));
        QVERIFY(!scheduler.setSchedule("bluetooth", -2, 0));
        QVERIFY(scheduler.setSchedule("bluetooth", instant, 90));
        QVERIFY(!scheduler.diagnostics().value("armed").toBool());
    }
    RadioSyncScheduler scheduler(path);
    scheduler.setInstantAllowed();
    scheduler.start();
    const QJsonObject entry =
        scheduler.toJson().value("bluetooth").toObject();
    QCOMPARE(entry.value("interval_minutes").toInt(), instant);
    QCOMPARE(entry.value("start_minute").toInt(), 90);
    QCOMPARE(entry.value("next_fire").toInt(), -1);
}

void TestRadioSyncScheduler::testAFailedSaveChangesNothing()
{
    RadioSyncScheduler scheduler(QStringLiteral("/dev/null/radio-sync.json"));
    QSignalSpy changes(&scheduler, &RadioSyncScheduler::scheduleChanged);
    QVERIFY(!scheduler.setSchedule(QStringLiteral("wifi"), 60, 0));
    QVERIFY(!scheduler.schedule(QStringLiteral("wifi")).enabled());
    QCOMPARE(changes.count(), 0);
}

void TestRadioSyncScheduler::testFiringStartsOnlyTheDueRadioAndMovesOn()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    qint64 now = localMs("2026-12-17T07:59:00");
    RadioSyncScheduler scheduler(dir.filePath(QStringLiteral("radio-sync.json")));
    scheduler.setClock([&now] { return now; });
    QStringList started;
    scheduler.setStarter([&started](const QString &radio) {
        started.append(radio);
        return QStringLiteral("started");
    });
    scheduler.start();
    QVERIFY(scheduler.setSchedule(QStringLiteral("bluetooth"), 120, 8 * 60));
    QVERIFY(scheduler.setSchedule(QStringLiteral("wifi"), 1440, 9 * 60));

    // Nothing is due yet.
    scheduler.fireDue(now);
    QVERIFY(started.isEmpty());

    now = localMs("2026-12-17T08:00:00") + 200;
    scheduler.fireDue(now);
    QCOMPARE(started, QStringList{QStringLiteral("bluetooth")});
    QCOMPARE(localText(scheduler.m_nextMs.value(QStringLiteral("bluetooth"))),
             QStringLiteral("2026-12-17 10:00"));
    QCOMPARE(localText(scheduler.m_nextMs.value(QStringLiteral("wifi"))),
             QStringLiteral("2026-12-17 09:00"));

    // The same moment does not start it twice.
    scheduler.fireDue(now);
    QCOMPARE(started.count(), 1);

    // Both are due after a long suspend: each starts once and moves on.
    started.clear();
    now = localMs("2026-12-17T11:30:00");
    scheduler.fireDue(now);
    QCOMPARE(started.count(), 2);
    QVERIFY(started.contains(QStringLiteral("bluetooth")));
    QVERIFY(started.contains(QStringLiteral("wifi")));
    QCOMPARE(localText(scheduler.m_nextMs.value(QStringLiteral("bluetooth"))),
             QStringLiteral("2026-12-17 12:00"));
    QCOMPARE(localText(scheduler.m_nextMs.value(QStringLiteral("wifi"))),
             QStringLiteral("2026-12-18 09:00"));

    // Switching a schedule off stops its fires.
    QVERIFY(scheduler.setSchedule(QStringLiteral("bluetooth"), 0, 8 * 60));
    started.clear();
    now = localMs("2026-12-17T12:30:00");
    scheduler.fireDue(now);
    QVERIFY(started.isEmpty());
}

void TestRadioSyncScheduler::testRescheduleFollowsTheTimeZone()
{
    QTemporaryDir dir;
    const qint64 now = localMs("2026-12-17T07:59:00");
    RadioSyncScheduler scheduler(dir.filePath(QStringLiteral("radio-sync.json")));
    scheduler.setClock([now] { return now; });
    scheduler.start();
    QVERIFY(scheduler.setSchedule(QStringLiteral("bluetooth"), 1440, 8 * 60));
    const auto next = [&scheduler] {
        return localText(static_cast<qint64>(
            scheduler.toJson().value(QStringLiteral("bluetooth")).toObject()
                .value(QStringLiteral("next_fire")).toDouble()) * 1000);
    };
    QCOMPARE(next(), QStringLiteral("2026-12-17 08:00"));
    qputenv("TZ", "Europe/Rome");
    tzset();
    scheduler.reschedule();
    const QString inRome = next();
    initTestCase();
    QCOMPARE(inRome, QStringLiteral("2026-12-18 08:00"));
}

void TestRadioSyncScheduler::testFiringRecordsWhatTheStarterSaid()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    qint64 now = localMs("2026-12-17T07:59:00");
    RadioSyncScheduler scheduler(dir.filePath(QStringLiteral("radio-sync.json")));
    scheduler.setClock([&now] { return now; });
    scheduler.start();
    QVERIFY(scheduler.setSchedule(QStringLiteral("bluetooth"), 60, 8 * 60));

    // With no starter the fire fails safe instead of crashing.
    now = localMs("2026-12-17T08:00:00");
    scheduler.fireDue(now);
    QJsonObject radios = scheduler.diagnostics()
        .value(QStringLiteral("radios")).toObject();
    QCOMPARE(radios.value(QStringLiteral("bluetooth")).toObject()
                 .value(QStringLiteral("last_result")).toString(),
             QStringLiteral("failed"));

    scheduler.setStarter([](const QString &) {
        return QStringLiteral("airplane");
    });
    now = localMs("2026-12-17T09:00:00");
    scheduler.fireDue(now);
    radios = scheduler.diagnostics().value(QStringLiteral("radios")).toObject();
    const QJsonObject bluetooth = radios.value(QStringLiteral("bluetooth")).toObject();
    QCOMPARE(bluetooth.value(QStringLiteral("last_result")).toString(),
             QStringLiteral("airplane"));
    QCOMPARE(qint64(bluetooth.value(QStringLiteral("last_fire")).toDouble()),
             now / 1000);
    // A skipped fire still moves the schedule on.
    QCOMPARE(localText(scheduler.m_nextMs.value(QStringLiteral("bluetooth"))),
             QStringLiteral("2026-12-17 10:00"));
    QVERIFY(!radios.value(QStringLiteral("wifi")).toObject()
                 .contains(QStringLiteral("last_result")));
}

QTEST_MAIN(TestRadioSyncScheduler)
#include "tst_radiosyncscheduler.moc"
