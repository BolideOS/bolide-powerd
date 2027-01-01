#include <QtTest/QtTest>

#include <QJsonArray>
#include <QJsonDocument>
#include <QScopeGuard>
#include <QTemporaryDir>

#include <time.h>

#include "healthstore.h"
#include "oldhealthsql.h"
#include "phonehealth.h"

class TestPhoneHealth : public QObject
{
    Q_OBJECT

private slots:
    void testEveryCategoryAnswersInItsOwnShape_data();
    void testEveryCategoryAnswersInItsOwnShape();
    void testUnknownCategoryHasNoAnswer();
    void testAckCommitsOnlyExactRange();
    void testUpgradeSendsEverythingOnce();
    void testNewPhoneGetsEverything();
    void testPhoneMarkInTheFuture();
    void testPhoneMarkSlightlyInTheFuture();
    void testStoredBetweenAnswerAndAck();
    void testHubCorrectionIsSent();
    void testPagesEndAndLoseNothing();
    void testSamplesStoredBehindThePhone();
    void testWorkoutStoredLate();
    void testWorkoutPagesAreBounded();
    void testLargeWorkoutBacklog_data();
    void testLargeWorkoutBacklog();
    void testWorkoutStoredBehindTheMark();
    void testWorkoutPagesGoOnThroughWritesAndRestarts();
    void testHasMore();
    void testStepsAreWholeDays();
    void testLateStepsResendTheirWholeDay();
    void testManyStepRowsDoNotCutADay();
    void testStepsCountedTwiceAreCorrected();
    void testStepsFollowTheTimeZone_data();
    void testStepsFollowTheTimeZone();
    void testPruningLeavesWholeDays();
    void testUpgradeOfThePreviousVersion();
    void testFirstDayOfAnOldDatabase_data();
    void testFirstDayOfAnOldDatabase();
    void testAnotherVersionRanInBetween_data();
    void testAnotherVersionRanInBetween();
    void testAnotherVersionOnlyReplaced_data();
    void testAnotherVersionOnlyReplaced();
    void testAnotherVersionMovedTheMark();
    void testPruningIsAllOrNothing();

private:
    // What the phone keeps: the last total it got for a day.
    using Totals = QMap<QString, int>;

    static HealthStore::Sample row(const char *metric, qint64 ts, double value,
                                   const char *source = "sensorfw");
    // Asks as the phone does and acknowledges the answer.
    static QJsonObject take(PhoneHealth &health, const char *category,
                            qint64 sinceMs = 0);
    // A whole sync as Microcore does it: its mark is the last "to_ms", kept in
    // whole seconds, and it asks again until it is near now. Returns the items
    // in the order they came.
    static QJsonArray sync(PhoneHealth &health, const char *category,
                           qint64 &markMs);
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
    const auto unsentMs = [&store] {
        HealthStore::Unsent unsent;
        store.unsent(QStringLiteral("hr"), unsent);
        return unsent.fromMs;
    };
    QJsonObject ack = health.request(QStringLiteral("hr"), 0);
    QVERIFY(unsentMs() <= sample.ts);
    for (const char *field : {"range_id", "checksum", "to_ms", "category"}) {
        QJsonObject wrong = ack;
        wrong[QLatin1String(field)] = QStringLiteral("steps");
        QVERIFY(!health.acknowledge(wrong));
        QVERIFY(!health.acknowledge({{QStringLiteral("category"),
                                      QStringLiteral("hr")}}));
    }
    QVERIFY(unsentMs() <= sample.ts);
    QVERIFY(health.acknowledge(ack));
    QCOMPARE(unsentMs(), static_cast<qint64>(
        ack.value(QStringLiteral("to_ms")).toDouble()) + 1);
}

void TestPhoneHealth::testUpgradeSendsEverythingOnce()
{
    const QString path = m_tempDir.path() + QStringLiteral("/old.db");
    {
        HealthStore store(path);
        QVERIFY(store.open());
        QVERIFY(store.writeSamples({row("steps", at(6, 8), 10),
                                    row("steps", at(5, 8), 100),
                                    row("steps", at(1, 8), 200)}));
    }
    // As an earlier version left it.
    sqlite3 *db = nullptr;
    QCOMPARE(sqlite3_open(path.toUtf8().constData(), &db), SQLITE_OK);
    QCOMPARE(sqlite3_exec(db,
        "DROP TABLE phone_unsent;"
        "CREATE TABLE sync_backfill (category TEXT PRIMARY KEY,"
        " from_ms INTEGER NOT NULL, noted_ms INTEGER NOT NULL);"
        "INSERT INTO sync_watermarks VALUES ('steps', 4102444800000);",
        nullptr, nullptr, nullptr), SQLITE_OK);
    sqlite3_close(db);

    HealthStore store(path);
    store.setRetentionDays(6);
    PhoneHealth health(&store);
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    const Totals all = takeSteps(health, nowMs);
    // That version may have pruned a part of the oldest day.
    QVERIFY(!all.contains(day(6)));
    QCOMPARE(all.value(day(5)), 100);
    QCOMPARE(all.value(day(1)), 200);
    QCOMPARE(all.size(), 6);
    QCOMPARE(takeSteps(health, nowMs), (Totals{{day(0), 0}}));
    // Opening it once more does not start over.
    store.close();
    QCOMPARE(takeSteps(health, nowMs), (Totals{{day(0), 0}}));
}

void TestPhoneHealth::testNewPhoneGetsEverything()
{
    HealthStore store(m_tempDir.path() + QStringLiteral("/newphone.db"));
    QVERIFY(store.open());
    QVERIFY(store.writeSamples({row("hr", at(20, 8), 60),
                                row("hr", at(1, 8), 61)}));
    PhoneHealth health(&store);
    qint64 oldPhone = 0;
    QCOMPARE(sync(health, "hr", oldPhone).size(), 2);
    QCOMPARE(sync(health, "hr", oldPhone).size(), 0);
    qint64 newPhone = 0;
    QCOMPARE(sync(health, "hr", newPhone).size(), 2);
}

static QJsonObject workout(const QString &id, qint64 endMs, qint64 storedMs,
                           int padding = 0)
{
    return {{QStringLiteral("session_id"), id},
            {QStringLiteral("active"), false},
            {QStringLiteral("status"), QStringLiteral("completed")},
            {QStringLiteral("start_timestamp_ms"),
             static_cast<double>(endMs - 60000)},
            {QStringLiteral("end_timestamp_ms"), static_cast<double>(endMs)},
            {QStringLiteral("updated_at_ms"), static_cast<double>(storedMs)},
            {QStringLiteral("workout_payload"), QString(90000, 'p')},
            {QStringLiteral("notes"), QString(padding, 'n')}};
}

void TestPhoneHealth::testPhoneMarkInTheFuture()
{
    HealthStore store(m_tempDir.path() + QStringLiteral("/future.db"));
    QVERIFY(store.open());
    PhoneHealth health(&store);
    take(health, "hr");
    // The clock was days ahead in the last sync and is right again.
    const qint64 futureMs = at(-3, 12);
    QVERIFY(store.writeSamples({row("hr", at(0, 0), 60)}));
    const QJsonObject data = take(health, "hr", futureMs);
    QCOMPARE(data.value(QStringLiteral("item_count")).toInt(), 1);
    QVERIFY(data.value(QStringLiteral("to_ms")).toDouble() < futureMs);
}

void TestPhoneHealth::testPhoneMarkSlightlyInTheFuture()
{
    HealthStore store(m_tempDir.path() + QStringLiteral("/skew.db"));
    QVERIFY(store.open());
    PhoneHealth health(&store);
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    const qint64 futureMs = nowMs + 3 * 60000;
    QVERIFY(store.writeSamples({row("hr", nowMs - 7200000, 60),
                                row("hr", nowMs - 60000, 61),
                                row("hr", nowMs + 60000, 62)}));
    QVERIFY(store.saveWorkoutState(
        workout(QStringLiteral("a"), nowMs - 7200000, nowMs - 7000000)));
    // Never acknowledged: all of it, whatever the phone says.
    QCOMPARE(take(health, "workout_sessions", futureMs)
                 .value(QStringLiteral("item_count")).toInt(), 1);
    const QJsonObject data = take(health, "hr", futureMs);
    QCOMPARE(data.value(QStringLiteral("item_count")).toInt(), 2);
    const qint64 ackedMs =
        static_cast<qint64>(data.value(QStringLiteral("to_ms")).toDouble());
    QVERIFY(ackedMs < futureMs);
    // From then on from the last ACK. What has a time still to come waits.
    HealthStore::Unsent unsent;
    QVERIFY(store.unsent(QStringLiteral("hr"), unsent));
    QCOMPARE(unsent.fromMs, ackedMs + 1);
    const QJsonObject next = health.request(QStringLiteral("hr"), futureMs);
    QCOMPARE(next.value(QStringLiteral("item_count")).toInt(), 0);
    QVERIFY(next.value(QStringLiteral("from_ms")).toDouble() <= ackedMs + 1);
}

void TestPhoneHealth::testStoredBetweenAnswerAndAck()
{
    HealthStore store(m_tempDir.path() + QStringLiteral("/between.db"));
    QVERIFY(store.open());
    PhoneHealth health(&store);
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    QVERIFY(store.writeSamples({row("hr", nowMs - 60000, 60),
                                row("steps", at(2, 8), 10)}));
    const QJsonObject hr = health.request(QStringLiteral("hr"), 0);
    const QJsonObject steps = health.request(QStringLiteral("steps"), 0);
    // HealthMonitor saves what it measured before the answer.
    QVERIFY(store.writeSamples({row("hr", nowMs - 30000, 61),
                                row("steps", at(1, 8), 20)}));
    QVERIFY(health.acknowledge(hr));
    QVERIFY(health.acknowledge(steps));
    const qint64 markMs =
        static_cast<qint64>(hr.value(QStringLiteral("to_ms")).toDouble());
    const QJsonArray samples =
        take(health, "hr", markMs).value(QStringLiteral("samples")).toArray();
    QCOMPARE(samples.last().toObject().value(QStringLiteral("v")).toInt(), 61);
    QCOMPARE(takeSteps(health, markMs).value(day(1)), 20);
    QCOMPARE(take(health, "hr", markMs)
                 .value(QStringLiteral("item_count")).toInt(), 0);
}

void TestPhoneHealth::testHubCorrectionIsSent()
{
    HealthStore store(m_tempDir.path() + QStringLiteral("/hub.db"));
    QVERIFY(store.open());
    PhoneHealth health(&store);
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    const auto pull = [&](const QVector<HealthStore::Sample> &rows) {
        return store.importMcuRange(QStringLiteral("act"), at(2, 8), at(2, 9),
                                    rows).ok;
    };
    const auto at8 = row("steps", at(2, 8), 100, "mcu_hist");
    QVERIFY(pull({at8, row("steps", at(2, 8, 1), 50, "mcu_hist")}));
    QCOMPARE(takeSteps(health).value(day(2)), 150);
    // The same pull again is no news.
    QVERIFY(pull({at8, row("steps", at(2, 8, 1), 50, "mcu_hist")}));
    QCOMPARE(takeSteps(health, nowMs).size(), 1);
    // Another value at a known time.
    QVERIFY(pull({at8, row("steps", at(2, 8, 1), 70, "mcu_hist")}));
    QCOMPARE(takeSteps(health, nowMs).value(day(2)), 170);
    // One that is gone.
    QVERIFY(pull({at8}));
    QCOMPARE(takeSteps(health, nowMs).value(day(2)), 100);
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

QJsonArray TestPhoneHealth::sync(PhoneHealth &health, const char *category,
                                 qint64 &markMs)
{
    QJsonArray all;
    qint64 reached = 0;
    for (int round = 0; round < 20; ++round) {
        const QJsonObject data =
            health.request(QLatin1String(category), markMs / 1000 * 1000);
        if (QJsonDocument(data).toJson(QJsonDocument::Compact).size() > 65536)
            return {};
        const qint64 toMs =
            static_cast<qint64>(data.value(QStringLiteral("to_ms")).toDouble());
        markMs = toMs;
        if (!health.acknowledge(data))
            return {};
        const QJsonArray items =
            data.value(data.contains(QStringLiteral("samples"))
                           ? QStringLiteral("samples")
                           : QStringLiteral("sessions")).toArray();
        for (const QJsonValue &item : items)
            all.append(item);
        if (items.isEmpty() || toMs <= reached ||
            QDateTime::currentMSecsSinceEpoch() - toMs < 600000)
            break;
        reached = toMs;
    }
    return all;
}

void TestPhoneHealth::testPagesEndAndLoseNothing()
{
    HealthStore store(m_tempDir.path() + QStringLiteral("/page.db"));
    QVERIFY(store.open());
    // Long values, a second with 999 samples across the end of a page, and
    // more rows with one timestamp than a page has.
    const qint64 startMs = at(1, 0);
    QVector<HealthStore::Sample> rows;
    for (int i = 0; i < 900; ++i)
        rows.append(row("hr", startMs + i * 1000, 60 + i / 7.0));
    for (int i = 1; i < 1000; ++i)
        rows.append(row("hr", startMs + 900000 + i, 60 + i / 7.0));
    for (int i = 0; i < 1500; ++i)
        rows.append(row("hr", startMs + 902000, i));
    for (int i = 0; i < 1100; ++i)
        rows.append(row("hr", startMs + 903000 + i * 1000, 60));
    QVERIFY(store.writeSamples(rows));
    QMap<QString, double> expected;
    for (const HealthStore::Sample &sample : qAsConst(rows))
        expected[QDateTime::fromMSecsSinceEpoch(sample.ts, Qt::UTC)
                     .toString(Qt::ISODateWithMs)] = sample.value;

    PhoneHealth health(&store);
    qint64 markMs = 0;
    QMap<QString, double> phone;
    const QJsonArray samples = sync(health, "hr", markMs);
    QString before;
    for (const QJsonValue &value : samples) {
        const QJsonObject sample = value.toObject();
        const QString time = sample.value(QStringLiteral("t")).toString();
        QVERIFY(time > before);
        before = time;
        phone[time] = sample.value(QStringLiteral("v")).toDouble();
    }
    QCOMPARE(phone, expected);
    QCOMPARE(sync(health, "hr", markMs).size(), 0);
}

void TestPhoneHealth::testSamplesStoredBehindThePhone()
{
    HealthStore store(m_tempDir.path() + QStringLiteral("/behind.db"));
    QVERIFY(store.open());
    PhoneHealth health(&store);
    take(health, "hr");
    // HealthMonitor writes in batches: this was measured before the sync.
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    QVERIFY(store.writeSamples({row("hr", nowMs - 600000, 70)}));
    QCOMPARE(take(health, "hr", nowMs)
                 .value(QStringLiteral("item_count")).toInt(), 1);
    QCOMPARE(take(health, "hr", nowMs)
                 .value(QStringLiteral("item_count")).toInt(), 0);
}

void TestPhoneHealth::testWorkoutStoredLate()
{
    HealthStore store(m_tempDir.path() + QStringLiteral("/workout.db"));
    QVERIFY(store.open());
    PhoneHealth health(&store);
    take(health, "workout_sessions");
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    // Ended days ago, imported now.
    QVERIFY(store.saveWorkoutState(
        workout(QStringLiteral("a"), at(3, 8), nowMs - 10)));
    qint64 markMs = nowMs;
    const QJsonArray sessions = sync(health, "workout_sessions", markMs);
    QCOMPARE(sessions.size(), 1);
    QVERIFY(!sessions.first().toObject().contains(
        QStringLiteral("workout_payload")));
    markMs += 2000;
    QCOMPARE(sync(health, "workout_sessions", markMs).size(), 0);
}

void TestPhoneHealth::testWorkoutPagesAreBounded()
{
    HealthStore store(m_tempDir.path() + QStringLiteral("/workouts.db"));
    QVERIFY(store.open());
    // Stored within one second, as by an import.
    for (int i = 0; i < 30; ++i)
        QVERIFY(store.saveWorkoutState(workout(
            QString::number(i), at(1, 8), at(1, 9) + i, 10000)));
    PhoneHealth health(&store);
    qint64 markMs = 0;
    const QJsonArray sessions = sync(health, "workout_sessions", markMs);
    QCOMPARE(sessions.size(), 30);
    for (int i = 0; i < 30; ++i)
        QCOMPARE(sessions.at(i).toObject()
                     .value(QStringLiteral("session_id")).toString(),
                 QString::number(i));
}

void TestPhoneHealth::testLargeWorkoutBacklog_data()
{
    QTest::addColumn<int>("perMs");
    QTest::newRow("apart") << 1;
    QTest::newRow("all at once") << 1200;
}

void TestPhoneHealth::testLargeWorkoutBacklog()
{
    QFETCH(int, perMs);
    HealthStore store(m_tempDir.path() +
                      QStringLiteral("/backlog%1.db").arg(perMs));
    QVERIFY(store.open());
    QStringList expected;
    for (int i = 0; i < 1200; ++i) {
        const QString id = QStringLiteral("w%1").arg(i, 4, 10, QLatin1Char('0'));
        expected << id;
        QJsonObject state = workout(id, at(1, 8), at(1, 9) + i / perMs, 300);
        state.remove(QStringLiteral("workout_payload"));
        QVERIFY(store.saveWorkoutState(state));
    }
    PhoneHealth health(&store);
    qint64 markMs = 0;
    QStringList received;
    for (const QJsonValue &session :
         sync(health, "workout_sessions", markMs))
        received << session.toObject()
                        .value(QStringLiteral("session_id")).toString();
    QCOMPARE(received, expected);
    QCOMPARE(sync(health, "workout_sessions", markMs).size(), 0);
}

void TestPhoneHealth::testWorkoutStoredBehindTheMark()
{
    HealthStore store(m_tempDir.path() + QStringLiteral("/behindmark.db"));
    QVERIFY(store.open());
    for (int i = 1; i <= 8; ++i)
        QVERIFY(store.saveWorkoutState(workout(
            QString::number(i), at(1, 8), at(1, 9), 10000)));
    PhoneHealth health(&store);
    const QJsonObject page = take(health, "workout_sessions");
    QVERIFY(page.value(QStringLiteral("item_count")).toInt() < 8);
    // Same time, and an id the first page has passed already.
    QVERIFY(store.saveWorkoutState(workout(
        QStringLiteral("0"), at(1, 8), at(1, 9), 10000)));
    qint64 markMs =
        static_cast<qint64>(page.value(QStringLiteral("to_ms")).toDouble());
    QSet<QString> ids;
    for (const QJsonValue &session :
         sync(health, "workout_sessions", markMs))
        ids << session.toObject()
                   .value(QStringLiteral("session_id")).toString();
    QVERIFY(ids.contains(QStringLiteral("0")));
    QVERIFY(ids.contains(QStringLiteral("8")));
}

void TestPhoneHealth::testWorkoutPagesGoOnThroughWritesAndRestarts()
{
    const QString path = m_tempDir.path() + QStringLiteral("/goon.db");
    QStringList expected;
    QStringList received;
    {
        HealthStore store(path);
        QVERIFY(store.open());
        for (int i = 0; i < 20; ++i) {
            expected << QStringLiteral("a%1").arg(i, 2, 10, QLatin1Char('0'));
            QVERIFY(store.saveWorkoutState(
                workout(expected.last(), at(1, 8), at(1, 9), 10000)));
        }
    }
    qint64 markMs = 0;
    for (int page = 0; page < 9; ++page) {
        HealthStore store(path);
        PhoneHealth health(&store);
        QVERIFY(store.open());
        const QJsonObject data = health.request(
            QStringLiteral("workout_sessions"), markMs / 1000 * 1000);
        markMs = static_cast<qint64>(
            data.value(QStringLiteral("to_ms")).toDouble());
        // Another one ends before the phone has answered.
        const QString late = QStringLiteral("b%1").arg(page);
        if (page < 3) {
            QVERIFY(store.saveWorkoutState(workout(
                late, at(1, 8), at(0, 0) + page)));
            expected << late;
        }
        QVERIFY(health.acknowledge(data));
        const QJsonArray sessions =
            data.value(QStringLiteral("sessions")).toArray();
        for (const QJsonValue &session : sessions)
            received << session.toObject()
                            .value(QStringLiteral("session_id")).toString();
        if (!data.value(QStringLiteral("has_more")).toBool())
            break;
    }
    QCOMPARE(received, expected);
}

void TestPhoneHealth::testHasMore()
{
    HealthStore store(m_tempDir.path() + QStringLiteral("/more.db"));
    QVERIFY(store.open());
    PhoneHealth health(&store);
    const auto more = [](const QJsonObject &data) {
        return data.value(QStringLiteral("has_more"));
    };
    for (const char *category :
         {"hr", "steps", "sleep", "measurements", "workout_sessions"})
        QCOMPARE(more(take(health, category)), QJsonValue(false));

    // Exactly one full page is all there is.
    QVector<HealthStore::Sample> rows;
    for (int i = 0; i < 1000; ++i)
        rows.append(row("hr", at(1, 0) + i * 1000, 60));
    QVERIFY(store.writeSamples(rows));
    QCOMPARE(more(health.request(QStringLiteral("hr"), 0)), QJsonValue(false));
    QVERIFY(store.writeSamples({row("hr", at(1, 1), 61)}));
    const QJsonObject page = take(health, "hr");
    QCOMPARE(more(page), QJsonValue(true));
    const QJsonObject rest = take(health, "hr", static_cast<qint64>(
        page.value(QStringLiteral("to_ms")).toDouble()));
    QCOMPARE(rest.value(QStringLiteral("item_count")).toInt(), 1);
    QCOMPARE(more(rest), QJsonValue(false));

    // Stored at the same moment, more than fit one reply.
    for (int i = 0; i < 6; ++i)
        QVERIFY(store.saveWorkoutState(workout(
            QString::number(i), at(1, 8), at(1, 9), 10000)));
    const QJsonObject first = take(health, "workout_sessions");
    QCOMPARE(more(first), QJsonValue(true));
    QCOMPARE(more(take(health, "workout_sessions", static_cast<qint64>(
                 first.value(QStringLiteral("to_ms")).toDouble()))),
             QJsonValue(false));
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
    QCOMPARE(update, (Totals{{day(2), 2500}, {day(1), 0}, {day(0), 10}}));
    QCOMPARE(takeSteps(health, QDateTime::currentMSecsSinceEpoch()),
             (Totals{{day(0), 10}}));
    for (auto it = update.cbegin(); it != update.cend(); ++it)
        phone[it.key()] = it.value();
    QCOMPARE(phone,
             (Totals{{day(3), 1000}, {day(2), 2500}, {day(1), 0},
                     {day(0), 10}}));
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
    QCOMPARE(takeSteps(health), (Totals{{day(1), 12000}, {day(0), 0}}));
}

void TestPhoneHealth::testStepsCountedTwiceAreCorrected()
{
    HealthStore store(m_tempDir.path() + QStringLiteral("/twice.db"));
    QVERIFY(store.open());
    QVERIFY(store.writeSamples({row("steps", at(1, 10), 300)}));
    PhoneHealth health(&store);
    QCOMPARE(takeSteps(health), (Totals{{day(1), 300}, {day(0), 0}}));
    // The sensor hub's history says there were none.
    QVERIFY(store.importMcuRange(
        QStringLiteral("act"), at(1, 9), at(1, 11),
        {row("steps", at(1, 9), 0, "mcu_hist")}).ok);
    QCOMPARE(takeSteps(health, QDateTime::currentMSecsSinceEpoch()),
             (Totals{{day(1), 0}, {day(0), 0}}));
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
    QCOMPARE(takeSteps(health, nowMs).size(), 1);

    qputenv("TZ", after);
    tzset();
    // By the new clock every day has another total: all come again, once.
    const Totals totals = takeSteps(health, nowMs);
    int sum = 0;
    for (auto it = totals.cbegin(); it != totals.cend(); ++it) {
        const QDate date = QDate::fromString(it.key(), Qt::ISODate);
        int expected = 0;
        for (const HealthStore::Sample &sample : qAsConst(rows))
            expected += QDateTime::fromMSecsSinceEpoch(sample.ts).date() ==
                date;
        QCOMPARE(it.value(), expected);
        sum += it.value();
    }
    QCOMPARE(sum, rows.size());
    QCOMPARE(takeSteps(health, nowMs).size(), 1);

    // Pruned at the old midnight, the first day may now be cut in two. It
    // would replace the right total.
    qputenv("TZ", before);
    tzset();
    takeSteps(health);
    QVERIFY(store.pruneOlderThan(2));
    const qint64 prunedMs =
        QDate::currentDate().addDays(-2).startOfDay().toMSecsSinceEpoch();
    qputenv("TZ", after);
    tzset();
    const Totals rest = takeSteps(health, nowMs);
    QVERIFY(rest.size() >= 2);
    QVERIFY(QDate::fromString(rest.firstKey(), Qt::ISODate).startOfDay()
                .toMSecsSinceEpoch() >= prunedMs);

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
    QVERIFY(days.size() >= 3);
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
    QCOMPARE(takeSteps(health),
             (Totals{{day(3), 6}, {day(2), 0}, {day(1), 0}, {day(0), 0}}));
}

void TestPhoneHealth::testUpgradeOfThePreviousVersion()
{
    const QString path = m_tempDir.path() + QStringLiteral("/previous.db");
    {
        HealthStore store(path);
        QVERIFY(store.open());
        QVERIFY(store.writeSamples({row("steps", at(3, 20), 5),
                                    row("steps", at(2, 8), 7)}));
    }
    sqlite3 *db = nullptr;
    QCOMPARE(sqlite3_open(path.toUtf8().constData(), &db), SQLITE_OK);
    QCOMPARE(sqlite3_exec(db,
        "DROP TABLE phone_unsent;"
        "CREATE TABLE phone_unsent (category TEXT PRIMARY KEY,"
        " from_ms INTEGER NOT NULL DEFAULT 0,"
        " revision INTEGER NOT NULL DEFAULT 0, zone TEXT,"
        " complete_from_ms INTEGER NOT NULL DEFAULT 0);"
        "INSERT INTO phone_unsent (category) VALUES ('hr'), ('steps');",
        nullptr, nullptr, nullptr), SQLITE_OK);
    sqlite3_close(db);
    HealthStore store(path);
    store.setRetentionDays(3);
    PhoneHealth health(&store);
    const Totals expected{{day(2), 7}, {day(1), 0}, {day(0), 0}};
    QCOMPARE(takeSteps(health), expected);
    // A day it has seen from the start stays, whatever is opened or pruned.
    store.close();
    QVERIFY(store.open());
    QVERIFY(store.pruneOlderThan(3));
    QCOMPARE(takeSteps(health), expected);

    HealthStore fresh(m_tempDir.path() + QStringLiteral("/fresh.db"));
    QVERIFY(fresh.open());
    QVERIFY(fresh.writeSamples({row("steps", at(1, 8), 3)}));
    fresh.close();
    PhoneHealth freshHealth(&fresh);
    QCOMPARE(takeSteps(freshHealth), (Totals{{day(1), 3}, {day(0), 0}}));
}

// An earlier powerd with the database of this one.
class OldHealthStore
{
public:
    OldHealthStore(const OldHealthSql &sql, const QString &path)
        : m_sql(sql)
    {
        m_ok = sqlite3_open(path.toUtf8().constData(), &m_db) == SQLITE_OK;
        for (const char *statement : sql.schema) {
            if (statement)
                m_ok = m_ok && run(statement, {});
        }
    }
    ~OldHealthStore() { sqlite3_close(m_db); }
    bool isOpen() const { return m_ok; }

    bool run(const char *sql, const QVariantList &values)
    {
        sqlite3_stmt *stmt = nullptr;
        bool ok = sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) ==
            SQLITE_OK;
        for (int i = 0; ok && i < values.size(); ++i) {
            const QVariant &value = values.at(i);
            if (value.isNull())
                sqlite3_bind_null(stmt, i + 1);
            else if (value.type() == QVariant::Double)
                sqlite3_bind_double(stmt, i + 1, value.toDouble());
            else if (value.type() == QVariant::LongLong ||
                     value.type() == QVariant::Int)
                sqlite3_bind_int64(stmt, i + 1, value.toLongLong());
            else
                sqlite3_bind_text(stmt, i + 1,
                                  value.toByteArray().constData(), -1,
                                  SQLITE_TRANSIENT);
        }
        ok = ok && sqlite3_step(stmt) == SQLITE_DONE;
        sqlite3_finalize(stmt);
        return ok;
    }

    bool write(const HealthStore::Sample &sample)
    {
        return run(m_sql.insertSample,
                   {sample.ts, sample.metric, sample.value, 0, sample.source,
                    sample.ts, QVariant(), QVariant()}) &&
            note(sample.metric, sample.ts);
    }

    bool save(const QJsonObject &workout)
    {
        const auto number = [&workout](const char *key) {
            return static_cast<qint64>(
                workout.value(QLatin1String(key)).toDouble());
        };
        return note(QStringLiteral("workout_sessions"),
                    number("updated_at_ms")) &&
            run(m_sql.saveWorkout,
                {workout.value(QStringLiteral("session_id")).toString(), 0, 0,
                 QStringLiteral("completed"), QStringLiteral("run"),
                 QStringLiteral("week"), QVariant(),
                 number("start_timestamp_ms"), number("updated_at_ms"),
                 number("updated_at_ms"),
                 QJsonDocument(workout).toJson(QJsonDocument::Compact)});
    }

    bool prune(int days)
    {
        const qint64 cutoff = m_sql.prunesWholeDays
            ? QDate::currentDate().addDays(-days).startOfDay()
                  .toMSecsSinceEpoch()
            : QDateTime::currentMSecsSinceEpoch() - days * 86400000LL;
        return run(m_sql.prune, {cutoff}) &&
            (!m_sql.notePrune || run(m_sql.notePrune, {cutoff}));
    }

private:
    bool note(const QString &category, qint64 fromMs)
    {
        return !m_sql.note || run(m_sql.note, {fromMs, category});
    }

    const OldHealthSql &m_sql;
    sqlite3 *m_db = nullptr;
    bool m_ok = false;
};

void TestPhoneHealth::testFirstDayOfAnOldDatabase_data()
{
    QTest::addColumn<int>("version");
    QTest::addColumn<int>("firstDay");
    QTest::addColumn<int>("keptDays");
    QTest::addColumn<bool>("whole");
    for (int i = 0; i < 2; ++i) {
        const auto add = [i](const char *name, int firstDay, int keptDays,
                             bool whole) {
            QTest::newRow(qPrintable(QStringLiteral("%1, %2").arg(
                QLatin1String(kOldHealthSql[i].commit), QLatin1String(name))))
                << i << firstDay << keptDays << whole;
        };
        add("far from pruned", 2, 30, true);
        add("29 of 30 days", 29, 30, true);
        add("began before the limit", 30, 30, false);
        add("older", 31, 30, false);
    }
}

// Steps on Monday and Tuesday, and this version from Wednesday on.
void TestPhoneHealth::testFirstDayOfAnOldDatabase()
{
    QFETCH(int, version);
    QFETCH(int, firstDay);
    QFETCH(int, keptDays);
    QFETCH(bool, whole);
    const QString path = m_tempDir.path() +
        QStringLiteral("/first%1-%2.db").arg(version).arg(firstDay);
    {
        OldHealthStore old(kOldHealthSql[version], path);
        QVERIFY(old.isOpen());
        // It adds this where it is missing.
        QVERIFY(old.run("ALTER TABLE health_samples "
                        "ADD COLUMN workout_session_id TEXT", {}));
        QVERIFY(old.write(row("steps", at(firstDay, 8), 100)));
        QVERIFY(old.write(row("steps", at(1, 8), 200)));
    }
    HealthStore store(path);
    store.setRetentionDays(keptDays);
    PhoneHealth health(&store);
    // Nor does it change with the next start.
    for (int start = 0; start < 2; ++start) {
        const Totals totals = takeSteps(health);
        QCOMPARE(totals.contains(day(firstDay)), whole);
        QCOMPARE(totals.value(day(firstDay)), whole ? 100 : 0);
        QCOMPARE(totals.value(day(1)), 200);
        store.close();
    }
}

void TestPhoneHealth::testAnotherVersionRanInBetween_data()
{
    QTest::addColumn<int>("version");
    for (int i = 0; i < 2; ++i)
        QTest::newRow(kOldHealthSql[i].commit) << i;
}

void TestPhoneHealth::testAnotherVersionRanInBetween()
{
    QFETCH(int, version);
    const OldHealthSql &sql = kOldHealthSql[version];
    const QString path =
        m_tempDir.path() + QLatin1Char('/') + QLatin1String(sql.commit);
    HealthStore store(path);
    QVERIFY(store.open());
    // Pruning day 6 to the minute takes its first row but not its last.
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    QVERIFY(store.writeSamples({row("steps", at(6, 0), 10),
                                row("steps", at(6, 23, 59), 20),
                                row("steps", at(5, 8), 100),
                                row("steps", at(1, 8), 200),
                                row("hr", at(1, 8), 60)}));
    QVERIFY(store.saveWorkoutState(
        workout(QStringLiteral("known"), at(1, 9), at(1, 9))));
    PhoneHealth health(&store);
    QCOMPARE(takeSteps(health).value(day(6)), 30);
    qint64 hrMark = 0, workoutMark = 0;
    QCOMPARE(sync(health, "hr", hrMark).size(), 1);
    QCOMPARE(sync(health, "workout_sessions", workoutMark).size(), 1);
    QCOMPARE(sync(health, "hr", hrMark).size(), 0);

    // A new database of this version, and all of it behind the marks.
    store.close();
    {
        OldHealthStore old(sql, path);
        QVERIFY(old.isOpen());
        QVERIFY(old.write(row("steps", at(3, 8), 50)));
        QVERIFY(old.write(row("hr", at(2, 8), 61)));
        QVERIFY(old.save(
            workout(QStringLiteral("between"), at(2, 9), at(2, 9))));
        QVERIFY(old.prune(6));
    }

    QVERIFY(store.open());
    const Totals totals = takeSteps(health, nowMs);
    // Pruned to the minute it is cut, so the phone keeps the total it has.
    QCOMPARE(totals.contains(day(6)), sql.prunesWholeDays);
    QCOMPARE(totals.value(day(6)), sql.prunesWholeDays ? 30 : 0);
    QCOMPARE(totals.value(day(5)), 100);
    QCOMPARE(totals.value(day(3)), 50);
    QCOMPARE(totals.value(day(1)), 200);
    QCOMPARE(sync(health, "hr", hrMark).size(), 2);
    QCOMPARE(sync(health, "workout_sessions", workoutMark).size(), 2);

    // Only once, whatever this version stores and prunes itself.
    QVERIFY(store.writeSamples({row("steps", at(4, 8), 1)}));
    QVERIFY(store.pruneOlderThan(5));
    QCOMPARE(takeSteps(health, nowMs).value(day(4)), 1);
    store.close();
    QVERIFY(store.open());
    QCOMPARE(sync(health, "hr", hrMark).size(), 0);
    QCOMPARE(sync(health, "workout_sessions", workoutMark).size(), 0);
    QCOMPARE(takeSteps(health, nowMs), (Totals{{day(0), 0}}));
}

void TestPhoneHealth::testAnotherVersionOnlyReplaced_data()
{
    QTest::addColumn<QString>("what");
    QTest::newRow("a reading") << "hr";
    QTest::newRow("a workout") << "workout";
    QTest::newRow("nothing, but pruned") << "prune";
}

// The number of rows and the highest row id stay the same.
void TestPhoneHealth::testAnotherVersionOnlyReplaced()
{
    QFETCH(QString, what);
    const QString path = m_tempDir.path() + QStringLiteral("/replaced-") + what;
    HealthStore store(path);
    QVERIFY(store.open());
    QVERIFY(store.writeSamples({row("steps", at(6, 0), 10),
                                row("steps", at(3, 8), 15),
                                row("steps", at(1, 8), 20),
                                row("hr", at(1, 8), 60)}));
    QVERIFY(store.saveWorkoutState(
        workout(QStringLiteral("a"), at(1, 9), at(1, 9))));
    PhoneHealth health(&store);
    takeSteps(health);
    qint64 hrMark = 0, workoutMark = 0;
    sync(health, "hr", hrMark);
    sync(health, "workout_sessions", workoutMark);
    store.close();
    {
        OldHealthStore old(kOldHealthSql[0], path);
        if (what == QLatin1String("hr")) {
            QVERIFY(old.run("DELETE FROM health_samples WHERE metric='hr'",
                            {}));
            QVERIFY(old.write(row("hr", at(1, 8), 61)));
        } else if (what == QLatin1String("workout")) {
            QVERIFY(old.save(
                workout(QStringLiteral("a"), at(1, 9), at(1, 10))));
        } else {
            QVERIFY(old.prune(5));
        }
    }
    QVERIFY(store.open());
    const Totals totals = takeSteps(health);
    QCOMPARE(totals.value(day(1)), 20);
    // The oldest day may be cut now, but only by pruning.
    QCOMPARE(totals.contains(day(3)), what != QLatin1String("prune"));
    QCOMPARE(totals.value(day(6)), what == QLatin1String("prune") ? 0 : 10);
    QCOMPARE(sync(health, "hr", hrMark).size(), 1);
    QCOMPARE(sync(health, "workout_sessions", workoutMark).size(), 1);
}

// The place among workouts stored at one time says nothing about another.
void TestPhoneHealth::testAnotherVersionMovedTheMark()
{
    const QString path = m_tempDir.path() + QStringLiteral("/moved.db");
    HealthStore store(path);
    QVERIFY(store.open());
    for (int i = 0; i < 16; ++i)
        QVERIFY(store.saveWorkoutState(workout(
            QStringLiteral("%1%2").arg(i < 8 ? QLatin1Char('m')
                                             : QLatin1Char('a')).arg(i),
            at(1, 8), at(1, i < 8 ? 9 : 10), 10000)));
    PhoneHealth health(&store);
    QVERIFY(take(health, "workout_sessions")
                .value(QStringLiteral("has_more")).toBool());
    store.close();
    {
        // settleUnsent() of b281dc9
        OldHealthStore old(kOldHealthSql[1], path);
        QVERIFY(old.run(
            "UPDATE phone_unsent SET from_ms=? WHERE category=? AND revision=?",
            {at(1, 10), QStringLiteral("workout_sessions"), 0}));
    }
    QVERIFY(store.open());
    qint64 markMs = at(1, 10);
    QCOMPARE(sync(health, "workout_sessions", markMs).size(), 8);
}

void TestPhoneHealth::testPruningIsAllOrNothing()
{
    HealthStore store(m_tempDir.path() + QStringLiteral("/atomic.db"));
    QVERIFY(store.open());
    QVERIFY(store.writeSamples({row("steps", at(4, 8), 1),
                                row("steps", at(1, 8), 2)}));
    sqlite3 *db = nullptr;
    QCOMPARE(sqlite3_open(store.databasePath().toUtf8().constData(), &db),
             SQLITE_OK);
    const auto run = [db](const char *sql) {
        return sqlite3_exec(db, sql, nullptr, nullptr, nullptr);
    };
    QCOMPARE(run("CREATE TRIGGER broken BEFORE UPDATE OF complete_from_ms "
                 "ON phone_unsent BEGIN SELECT RAISE(ABORT, 'x'); END"),
             SQLITE_OK);
    QVERIFY(!store.pruneOlderThan(3));
    PhoneHealth health(&store);
    QCOMPARE(takeSteps(health).value(day(4)), 1);
    QCOMPARE(run("DROP TRIGGER broken"), SQLITE_OK);
    sqlite3_close(db);
    QVERIFY(store.pruneOlderThan(3));
    QVERIFY(!takeSteps(health).contains(day(4)));
}

QTEST_MAIN(TestPhoneHealth)
#include "tst_phonehealth.moc"
