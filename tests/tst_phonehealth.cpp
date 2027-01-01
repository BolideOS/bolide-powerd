#include <QtTest/QtTest>

#include <QJsonArray>
#include <QJsonDocument>
#include <QScopeGuard>
#include <QTemporaryDir>

#include <time.h>

#include "healthstore.h"
#include "phonehealth.h"

class TestPhoneHealth : public QObject
{
    Q_OBJECT

private slots:
    void testEveryCategoryAnswersInItsOwnShape_data();
    void testEveryCategoryAnswersInItsOwnShape();
    void testUnknownCategoryHasNoAnswer();
    void testAckCommitsOnlyExactRange();
    void testResendsLateAndCutOffData();
    void testFullPageKeepsTheBoundaryTimestampWhole();
    void testSamplesStoredBehindTheWatermark();
    void testStepsAreWholeDays();
    void testLateStepsResendTheirWholeDay();
    void testManyStepRowsDoNotCutADay();
    void testStepsCountedTwiceAreCorrected();
    void testStepsFollowTheTimeZone_data();
    void testStepsFollowTheTimeZone();
    void testPruningLeavesWholeDays();

private:
    // What the phone keeps: the last total it got for a day.
    using Totals = QMap<QString, int>;

    static HealthStore::Sample row(const char *metric, qint64 ts, double value,
                                   const char *source = "sensorfw");
    // Asks as the phone does and acknowledges the answer.
    static QJsonObject take(PhoneHealth &health, const char *category,
                            qint64 sinceMs = 0);
    static Totals takeSteps(PhoneHealth &health, qint64 sinceMs = 0);
    static qint64 at(int daysAgo, int hour, int minute = 0);
    static QString day(int daysAgo);

    QTemporaryDir m_tempDir;
};

void TestPhoneHealth::testEveryCategoryAnswersInItsOwnShape_data()
{
    QTest::addColumn<QString>("category");
    QTest::addColumn<QString>("type");
    QTest::addColumn<QString>("items");
    QTest::newRow("hr") << "hr" << "data_hr" << "samples";
    QTest::newRow("steps") << "steps" << "data_steps" << "days";
    QTest::newRow("sleep") << "sleep" << "data_sleep" << "nights";
    QTest::newRow("measurements")
        << "measurements" << "data_measurements" << "entries";
    QTest::newRow("workouts")
        << "workout_sessions" << "data_workout_session" << "sessions";
}

void TestPhoneHealth::testEveryCategoryAnswersInItsOwnShape()
{
    QFETCH(QString, category);
    QFETCH(QString, type);
    QFETCH(QString, items);
    HealthStore store(m_tempDir.path() + QStringLiteral("/empty.db"));
    PhoneHealth health(&store);
    const QJsonObject response = health.request(category, 0);
    QCOMPARE(response.value(QStringLiteral("type")).toString(), type);
    QCOMPARE(response.value(QStringLiteral("category")).toString(), category);
    QVERIFY(response.value(items).isArray());
    QCOMPARE(response.value(QStringLiteral("item_count")).toInt(-1), 0);
    QVERIFY(!response.value(QStringLiteral("range_id")).toString().isEmpty());

    // Exactly what came back over the air is accepted once.
    const QJsonObject ack{
        {QStringLiteral("category"), category},
        {QStringLiteral("range_id"), response.value(QStringLiteral("range_id"))},
        {QStringLiteral("to_ms"), response.value(QStringLiteral("to_ms"))},
        {QStringLiteral("checksum"), response.value(QStringLiteral("checksum"))}};
    const QJsonObject received = QJsonDocument::fromJson(
        QJsonDocument(ack).toJson()).object();
    QVERIFY(health.acknowledge(received));
    QVERIFY(!health.acknowledge(received));
}

void TestPhoneHealth::testUnknownCategoryHasNoAnswer()
{
    PhoneHealth health(nullptr);
    QVERIFY(health.request(QStringLiteral("blood_type"), 0).isEmpty());
}

void TestPhoneHealth::testAckCommitsOnlyExactRange()
{
    HealthStore store(m_tempDir.path() + QStringLiteral("/health.db"));
    QVERIFY(store.open());
    HealthStore::Sample sample;
    sample.ts = QDateTime::currentMSecsSinceEpoch();
    sample.metric = QStringLiteral("hr");
    sample.value = 72;
    sample.quality = 0;
    sample.source = QStringLiteral("sensorfw");
    sample.sourceTs = sample.ts;
    QVERIFY(store.writeSamples({sample}));

    PhoneHealth health(&store);
    health.request(QStringLiteral("hr"), 0);
    QVERIFY(!health.m_pendingSyncRanges.isEmpty());
    const QString rangeId = health.m_pendingSyncRanges.firstKey();
    const PhoneHealth::SyncRange range =
        health.m_pendingSyncRanges.first();
    QCOMPARE(store.syncWatermark(QStringLiteral("hr")),
             static_cast<qint64>(0));

    health.acknowledge(QJsonObject{
        {QStringLiteral("category"), QStringLiteral("hr")},
        {QStringLiteral("range_id"), rangeId},
        {QStringLiteral("to_ms"), static_cast<double>(range.toMs)},
        {QStringLiteral("checksum"), QStringLiteral("wrong")}});
    QCOMPARE(store.syncWatermark(QStringLiteral("hr")),
             static_cast<qint64>(0));

    health.acknowledge(QJsonObject{
        {QStringLiteral("category"), QStringLiteral("hr")},
        {QStringLiteral("range_id"), rangeId},
        {QStringLiteral("to_ms"), static_cast<double>(range.toMs)},
        {QStringLiteral("checksum"), range.checksum}});
    QCOMPARE(store.syncWatermark(QStringLiteral("hr")), range.toMs);
    QVERIFY(!health.m_pendingSyncRanges.contains(rangeId));
}

void TestPhoneHealth::testResendsLateAndCutOffData()
{
    HealthStore store(m_tempDir.path() + QStringLiteral("/late.db"));
    QVERIFY(store.open());
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    const qint64 lateMs = nowMs - 2 * 3600000;
    QVector<HealthStore::Sample> rows(5001);
    for (int i = 0; i < rows.size(); ++i) {
        rows[i].ts = lateMs + i * 1000;
        rows[i].metric = QStringLiteral("hr");
        rows[i].value = 70;
        rows[i].source = QStringLiteral("mcu_hist");
    }
    QVERIFY(store.importMcuRange(
        QStringLiteral("hr"), lateMs, lateMs + rows.size() * 1000, rows).ok);
    QCOMPARE(store.syncBackfill(QStringLiteral("hr")), lateMs);

    // The phone's own mark is newer than the late rows.
    PhoneHealth health(&store);
    const QJsonObject legacyAck{
        {QStringLiteral("category"), QStringLiteral("hr")}};
    health.request(QStringLiteral("hr"),
                   QDateTime::currentMSecsSinceEpoch());
    QCOMPARE(health.m_pendingSyncRanges.first().fromMs, lateMs);
    QVERIFY(health.m_pendingSyncRanges.first().truncated);
    QTest::qWait(5);

    // The legacy ACK keeps the part the full response did not reach.
    health.acknowledge(legacyAck);
    QCOMPARE(store.syncBackfill(QStringLiteral("hr")), lateMs + 4999 * 1000);
    QCOMPARE(store.syncWatermark(QStringLiteral("hr")), qint64(0));

    health.request(QStringLiteral("hr"),
                   QDateTime::currentMSecsSinceEpoch());
    QTest::qWait(5);
    health.acknowledge(legacyAck);
    QCOMPARE(store.syncBackfill(QStringLiteral("hr")), qint64(0));
}

HealthStore::Sample TestPhoneHealth::row(const char *metric, qint64 ts,
                                         double value, const char *source)
{
    HealthStore::Sample sample;
    sample.ts = ts;
    sample.metric = QLatin1String(metric);
    sample.value = value;
    sample.quality = 0;
    sample.source = QLatin1String(source);
    return sample;
}

QJsonObject TestPhoneHealth::take(PhoneHealth &health, const char *category,
                                  qint64 sinceMs)
{
    const QJsonObject data =
        health.request(QLatin1String(category), sinceMs);
    QTest::qWait(2);
    return health.acknowledge(data) ? data : QJsonObject();
}

TestPhoneHealth::Totals TestPhoneHealth::takeSteps(PhoneHealth &health,
                                                   qint64 sinceMs)
{
    Totals totals;
    const QJsonArray days = take(health, "steps", sinceMs)
                                .value(QStringLiteral("days")).toArray();
    for (const QJsonValue &entry : days)
        totals[entry.toObject().value(QStringLiteral("date")).toString()] =
            entry.toObject().value(QStringLiteral("steps")).toInt();
    return totals;
}

qint64 TestPhoneHealth::at(int daysAgo, int hour, int minute)
{
    return QDateTime(QDate::currentDate().addDays(-daysAgo),
                     QTime(hour, minute)).toMSecsSinceEpoch();
}

QString TestPhoneHealth::day(int daysAgo)
{
    return QDate::currentDate().addDays(-daysAgo).toString(Qt::ISODate);
}

void TestPhoneHealth::testFullPageKeepsTheBoundaryTimestampWhole()
{
    HealthStore store(m_tempDir.path() + QStringLiteral("/page.db"));
    QVERIFY(store.open());
    // Rows 4998 to 5002 share a second, across the end of the page.
    const qint64 startMs = at(1, 0);
    QVector<HealthStore::Sample> rows;
    for (int i = 0; i < 5100; ++i) {
        const int second = i < 4998 ? i : i < 5003 ? 4998 : i;
        rows.append(row("hr", startMs + second * 1000 + i % 2, 50 + i % 100));
    }
    QVERIFY(store.writeSamples(rows));

    PhoneHealth health(&store);
    const QJsonObject first = take(health, "hr");
    QCOMPARE(first.value(QStringLiteral("item_count")).toInt(), 5003);
    QCOMPARE(first.value(QStringLiteral("to_ms")).toDouble(),
             static_cast<double>(startMs + 4998 * 1000 + 1));
    const QJsonObject second = take(health, "hr");
    // The last two again, which the phone knows, and the rest.
    QCOMPARE(second.value(QStringLiteral("item_count")).toInt(), 2 + 97);
    QSet<QString> times;
    for (const QJsonObject &page : {first, second}) {
        const QJsonArray samples =
            page.value(QStringLiteral("samples")).toArray();
        for (const QJsonValue &sample : samples)
            times.insert(
                sample.toObject().value(QStringLiteral("t")).toString());
    }
    QCOMPARE(times.size(), 4999 + 97);
    QCOMPARE(take(health, "hr").value(QStringLiteral("item_count")).toInt(),
             0);
}

void TestPhoneHealth::testSamplesStoredBehindTheWatermark()
{
    HealthStore store(m_tempDir.path() + QStringLiteral("/behind.db"));
    QVERIFY(store.open());
    PhoneHealth health(&store);
    take(health, "hr");
    // HealthMonitor writes in batches: this was measured before the sync.
    const qint64 lateMs = QDateTime::currentMSecsSinceEpoch() - 600000;
    QVERIFY(store.writeSamples({row("hr", lateMs, 70)}));
    QCOMPARE(take(health, "hr", QDateTime::currentMSecsSinceEpoch())
                 .value(QStringLiteral("item_count")).toInt(), 1);
    QCOMPARE(store.syncBackfill(QStringLiteral("hr")), qint64(0));
    // One measured after it needs no mark.
    QVERIFY(store.writeSamples(
        {row("hr", QDateTime::currentMSecsSinceEpoch() + 1000, 70)}));
    QCOMPARE(store.syncBackfill(QStringLiteral("hr")), qint64(0));
}

void TestPhoneHealth::testStepsAreWholeDays()
{
    HealthStore store(m_tempDir.path() + QStringLiteral("/days.db"));
    QVERIFY(store.open());
    HealthStore::Sample weak = row("steps", at(1, 9), 999);
    weak.quality = 2;
    QVERIFY(store.writeSamples({row("steps", at(2, 23, 59), 7),
                                row("steps", at(1, 0), 10),
                                row("steps", at(1, 23, 59), 20), weak,
                                row("steps", at(0, 0), 100)}));
    PhoneHealth health(&store);
    QCOMPARE(takeSteps(health),
             (Totals{{day(2), 7}, {day(1), 30}, {day(0), 100}}));
    // Later the same day: all of today again, not just what is new.
    QVERIFY(store.writeSamples({row("steps", at(0, 0), 5)}));
    QCOMPARE(takeSteps(health, QDateTime::currentMSecsSinceEpoch()),
             (Totals{{day(0), 105}}));
    QCOMPARE(takeSteps(health), (Totals{{day(0), 105}}));
}

void TestPhoneHealth::testLateStepsResendTheirWholeDay()
{
    HealthStore store(m_tempDir.path() + QStringLiteral("/latesteps.db"));
    QVERIFY(store.open());
    QVERIFY(store.writeSamples({row("steps", at(3, 8), 1000),
                                row("steps", at(2, 8), 2000),
                                row("steps", at(0, 0), 10)}));
    PhoneHealth health(&store);
    Totals phone = takeSteps(health);
    // Evening steps of two days ago arrive only now.
    QVERIFY(store.importMcuRange(
        QStringLiteral("act"), at(2, 20), at(2, 21),
        {row("steps", at(2, 20, 30), 500, "mcu_hist")}).ok);
    const Totals update = takeSteps(
        health, QDateTime::currentMSecsSinceEpoch());
    QCOMPARE(update, (Totals{{day(2), 2500}, {day(0), 10}}));
    QCOMPARE(takeSteps(health), (Totals{{day(0), 10}}));
    for (auto it = update.cbegin(); it != update.cend(); ++it)
        phone[it.key()] = it.value();
    QCOMPARE(phone,
             (Totals{{day(3), 1000}, {day(2), 2500}, {day(0), 10}}));
}

void TestPhoneHealth::testManyStepRowsDoNotCutADay()
{
    HealthStore store(m_tempDir.path() + QStringLiteral("/many.db"));
    QVERIFY(store.open());
    QVector<HealthStore::Sample> rows;
    for (int i = 0; i < 12000; ++i)
        rows.append(row("steps", at(1, 1) + i * 1000, 1));
    QVERIFY(store.writeSamples(rows));
    PhoneHealth health(&store);
    QCOMPARE(takeSteps(health), (Totals{{day(1), 12000}}));
}

void TestPhoneHealth::testStepsCountedTwiceAreCorrected()
{
    HealthStore store(m_tempDir.path() + QStringLiteral("/twice.db"));
    QVERIFY(store.open());
    QVERIFY(store.writeSamples({row("steps", at(1, 10), 300)}));
    PhoneHealth health(&store);
    QCOMPARE(takeSteps(health), (Totals{{day(1), 300}}));
    // The sensor hub's history says there were none.
    QVERIFY(store.importMcuRange(
        QStringLiteral("act"), at(1, 9), at(1, 11),
        {row("steps", at(1, 9), 0, "mcu_hist")}).ok);
    QCOMPARE(takeSteps(health), (Totals{{day(1), 0}}));
}

void TestPhoneHealth::testStepsFollowTheTimeZone_data()
{
    QTest::addColumn<QByteArray>("before");
    QTest::addColumn<QByteArray>("after");
    QTest::newRow("east") << QByteArray("UTC") << QByteArray("Asia/Tokyo");
    QTest::newRow("west")
        << QByteArray("UTC") << QByteArray("America/Los_Angeles");
    // One hour apart, as when summer time begins: UTC-5 to UTC-4.
    QTest::newRow("hour") << QByteArray("EST5") << QByteArray("AST4");
}

void TestPhoneHealth::testStepsFollowTheTimeZone()
{
    QFETCH(QByteArray, before);
    QFETCH(QByteArray, after);
    const bool hadZone = qEnvironmentVariableIsSet("TZ");
    const QByteArray zone = qgetenv("TZ");
    const auto restore = qScopeGuard([&] {
        if (hadZone)
            qputenv("TZ", zone);
        else
            qunsetenv("TZ");
        tzset();
    });
    qputenv("TZ", before);
    tzset();

    HealthStore store(m_tempDir.path() + QLatin1Char('/') +
                      QString::fromLatin1(QTest::currentDataTag()) +
                      QStringLiteral("zone.db"));
    QVERIFY(store.open());
    // One step every half hour for five days.
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    QVector<HealthStore::Sample> rows;
    for (int i = 1; i <= 240; ++i)
        rows.append(row("steps", nowMs - i * 1800000, 1));
    QVERIFY(store.writeSamples(rows));
    PhoneHealth health(&store);
    takeSteps(health);

    qputenv("TZ", after);
    tzset();
    // Whatever the phone is sent is a full day by the new clock.
    const Totals totals = takeSteps(health);
    QVERIFY(!totals.isEmpty() || QTime::currentTime() < QTime(0, 30));
    for (auto it = totals.cbegin(); it != totals.cend(); ++it) {
        const QDate date = QDate::fromString(it.key(), Qt::ISODate);
        int expected = 0;
        for (const HealthStore::Sample &sample : qAsConst(rows))
            expected += QDateTime::fromMSecsSinceEpoch(sample.ts).date() ==
                date;
        QCOMPARE(it.value(), expected);
    }

    // The days on which the clocks change have 23 and 25 hours.
    qputenv("TZ", "Europe/Rome");
    tzset();
    const QDate autumn(2026, 10, 25);
    QCOMPARE(autumn.startOfDay().msecsTo(autumn.addDays(1).startOfDay()),
             qint64(25) * 3600000);
    HealthStore changing(store.databasePath() + QStringLiteral(".dst"));
    QVERIFY(changing.open());
    rows.clear();
    const qint64 from = QDate(2026, 10, 24).startOfDay().toMSecsSinceEpoch();
    for (int i = 0; i < 24 + 25 + 24; ++i)
        rows.append(row("steps", from + i * 3600000, 1));
    QVERIFY(changing.writeSamples(rows));
    const QJsonArray days = changing.dailySteps(from);
    QCOMPARE(days.size(), 3);
    QCOMPARE(days.at(0).toObject().value(QStringLiteral("steps")).toInt(), 24);
    QCOMPARE(days.at(1).toObject().value(QStringLiteral("steps")).toInt(), 25);
    QCOMPARE(days.at(2).toObject().value(QStringLiteral("steps")).toInt(), 24);
}

void TestPhoneHealth::testPruningLeavesWholeDays()
{
    HealthStore store(m_tempDir.path() + QStringLiteral("/prune.db"));
    QVERIFY(store.open());
    QVERIFY(store.writeSamples({row("steps", at(4, 23, 59), 1),
                                row("steps", at(3, 0), 2),
                                row("steps", at(3, 23, 59), 4)}));
    QVERIFY(store.pruneOlderThan(3));
    PhoneHealth health(&store);
    QCOMPARE(takeSteps(health), (Totals{{day(3), 6}}));
}

QTEST_MAIN(TestPhoneHealth)
#include "tst_phonehealth.moc"
