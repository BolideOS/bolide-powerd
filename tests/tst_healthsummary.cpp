#include <QtTest>

#include "healthstore.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QJsonDocument>

namespace {

QString legacyBatch(
    const QJsonObject &payload)
{
    const QByteArray payloadBytes =
        QJsonDocument(payload).toJson(QJsonDocument::Compact);
    QJsonObject row{
        {QStringLiteral("kind"),
         QStringLiteral("sleep_session")},
        {QStringLiteral("source_id"),
         QStringLiteral("fitness:test:sleep")},
        {QStringLiteral("source_hash"),
         QString::fromLatin1(
             QCryptographicHash::hash(
                 payloadBytes,
                 QCryptographicHash::Sha256).toHex())},
        {QStringLiteral("payload"), payload}};
    QJsonObject batch{
        {QStringLiteral("migration_version"), 1},
        {QStringLiteral("kind"),
         QStringLiteral("sleep_session")},
        {QStringLiteral("offset"), 0},
        {QStringLiteral("limit"), 100},
        {QStringLiteral("source_path"),
         QStringLiteral("fitness-test")},
        {QStringLiteral("rows"), QJsonArray{row}},
        {QStringLiteral("row_count"), 1},
        {QStringLiteral("state"),
         QStringLiteral("prepared_no_transport")},
        {QStringLiteral("contract_available"), true}};
    const QString sourceHash(64, QLatin1Char('a'));
    batch[QStringLiteral("source_sha256")] = sourceHash;
    batch[QStringLiteral("source_sha256_after")] = sourceHash;
    QJsonObject unsignedBatch = batch;
    batch[QStringLiteral("batch_sha256")] =
        QString::fromLatin1(
            QCryptographicHash::hash(
                QJsonDocument(unsignedBatch)
                    .toJson(QJsonDocument::Compact),
                QCryptographicHash::Sha256)
                .toHex());
    return QString::fromUtf8(
        QJsonDocument(batch)
            .toJson(QJsonDocument::Compact));
}

} // namespace

class TestHealthSummary : public QObject
{
    Q_OBJECT

private slots:
    void aggregatesPersistedStepsHrAndSleepPhases()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        HealthStore store(
            dir.filePath(QStringLiteral("health.db")));
        QVERIFY(store.open());

        const qint64 now =
            QDateTime::currentMSecsSinceEpoch();
        const qint64 start =
            QDateTime(QDate::currentDate(), QTime(0, 0))
                .toMSecsSinceEpoch();
        QVector<HealthStore::Sample> samples;
        for (const auto &row :
             QVector<QPair<QString, double>>{
                 {QStringLiteral("steps"), 420},
                 {QStringLiteral("steps"), 37},
                 {QStringLiteral("hr"), 71}}) {
            HealthStore::Sample sample;
            sample.ts =
                row.first == QLatin1String("hr")
                    ? now - 120000
                    : now - 60000;
            sample.metric = row.first;
            sample.value = row.second;
            sample.quality = 0;
            sample.source = QStringLiteral("sensorfw");
            sample.sourceTs = sample.ts;
            samples.append(sample);
        }
        QVERIFY(store.writeSamples(samples));

        const QJsonObject sleep{
            {QStringLiteral("duration_minutes"), 458},
            {QStringLiteral("deep_minutes"), 88},
            {QStringLiteral("light_minutes"), 244},
            {QStringLiteral("rem_minutes"), 104},
            {QStringLiteral("awake_minutes"), 22},
            {QStringLiteral("quality_score"), 82.5},
            {QStringLiteral("start_time"),
             static_cast<double>((now - 8 * 3600000LL) / 1000)},
            {QStringLiteral("end_time"),
             static_cast<double>(now / 1000)}};
        const QJsonObject imported =
            store.importLegacyHealthBatch(
                legacyBatch(sleep));
        QVERIFY(imported.value(
            QStringLiteral("accepted")).toBool());

        const QJsonObject summary =
            store.dailyHealthSummary(
                start, start + 24 * 3600000LL, now);
        QVERIFY(summary.value(
            QStringLiteral("available")).toBool());
        QCOMPARE(summary.value(
            QStringLiteral("steps")).toObject()
            .value(QStringLiteral("total")).toInt(), 457);
        QCOMPARE(summary.value(
            QStringLiteral("heart_rate")).toObject()
            .value(QStringLiteral("bpm")).toInt(), 71);
        QCOMPARE(summary.value(
            QStringLiteral("activity")).toObject()
            .value(QStringLiteral("recent_steps")).toInt(),
            457);
        QCOMPARE(summary.value(
            QStringLiteral("sleep")).toObject()
            .value(QStringLiteral("deep_minutes")).toInt(),
            88);
        QCOMPARE(summary.value(
            QStringLiteral("sleep")).toObject()
            .value(QStringLiteral("rem_minutes")).toInt(),
            104);
        QCOMPARE(summary.value(
            QStringLiteral("sleep")).toObject()
            .value(QStringLiteral("source")).toString(),
            QStringLiteral("legacy_import"));
    }

    void estimatesSleepLocallyFromMovementWhenNoImportExists()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        HealthStore store(
            dir.filePath(QStringLiteral("health.db")));
        QVERIFY(store.open());

        // Synthetic night: 22:00 to 05:50 next day at the same 10-minute
        // cadence as the periodic HR wake, mostly still with a single
        // isolated restless blip that must not split the session.
        const QDateTime nightStart(
            QDate(2024, 3, 1), QTime(22, 0));
        QVector<HealthStore::Sample> samples;
        const int slotCount = 48;
        const int restlessIndex = 24;
        for (int index = 0; index < slotCount; ++index) {
            HealthStore::Sample sample;
            sample.ts = nightStart.toMSecsSinceEpoch()
                + index * 10 * 60000LL;
            sample.metric = QStringLiteral("movement");
            sample.value = index == restlessIndex ? 2 : 1;
            sample.quality = 0;
            sample.source = QStringLiteral("accelerometer");
            sample.sourceTs = sample.ts;
            samples.append(sample);
        }
        QVERIFY(store.writeSamples(samples));

        const qint64 generatedAtMs =
            nightStart.toMSecsSinceEpoch()
            + (slotCount - 1) * 10 * 60000LL + 10 * 60000LL;
        const qint64 dayStart =
            QDateTime(QDate(2024, 3, 1), QTime(0, 0))
                .toMSecsSinceEpoch();
        const QJsonObject summary = store.dailyHealthSummary(
            dayStart, dayStart + 24 * 3600000LL, generatedAtMs);

        const QJsonObject sleep =
            summary.value(QStringLiteral("sleep")).toObject();
        QVERIFY(sleep.value(QStringLiteral("available")).toBool());
        QCOMPARE(sleep.value(QStringLiteral("source")).toString(),
            QStringLiteral("local_estimate"));
        QCOMPARE(sleep.value(
            QStringLiteral("duration_minutes")).toInt(), 470);
        QCOMPARE(sleep.value(
            QStringLiteral("still_minutes")).toInt(), 460);
        QCOMPARE(sleep.value(
            QStringLiteral("awake_minutes")).toInt(), 10);
        QCOMPARE(sleep.value(
            QStringLiteral("quality_score")).toInt(), 98);
        // Never fabricates sleep stages it did not actually measure.
        QCOMPARE(sleep.value(
            QStringLiteral("deep_minutes")).toInt(), 0);
        QCOMPARE(sleep.value(
            QStringLiteral("rem_minutes")).toInt(), 0);
    }

    void doesNotBridgeHoursWithoutDataOrShowAnOldImport()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        HealthStore store(
            dir.filePath(QStringLiteral("health.db")));
        QVERIFY(store.open());

        // Still 22:00-23:00, nothing for four hours, still 03:00-05:00.
        const qint64 nightStartMs =
            QDateTime(QDate(2024, 3, 1), QTime(22, 0))
                .toMSecsSinceEpoch();
        QVector<HealthStore::Sample> samples;
        for (int minute = 0; minute <= 420; minute += 10) {
            if (minute > 60 && minute < 300)
                continue;
            HealthStore::Sample sample;
            sample.ts = nightStartMs + minute * 60000LL;
            sample.metric = QStringLiteral("movement");
            sample.value = 1;
            sample.quality = 0;
            sample.source = QStringLiteral("accelerometer");
            sample.sourceTs = sample.ts;
            samples.append(sample);
        }
        QVERIFY(store.writeSamples(samples));
        const qint64 generatedAtMs = nightStartMs + 430 * 60000LL;

        // A night imported from the phone three days earlier.
        const qint64 oldEndMs = generatedAtMs - 72 * 3600000LL;
        const QJsonObject old{
            {QStringLiteral("duration_minutes"), 458},
            {QStringLiteral("start_time"),
             static_cast<double>((oldEndMs - 8 * 3600000LL) / 1000)},
            {QStringLiteral("end_time"),
             static_cast<double>(oldEndMs / 1000)}};
        QVERIFY(store.importLegacyHealthBatch(legacyBatch(old))
                    .value(QStringLiteral("accepted")).toBool());

        const qint64 dayStart =
            QDateTime(QDate(2024, 3, 2), QTime(0, 0))
                .toMSecsSinceEpoch();
        const QJsonObject sleep = store.dailyHealthSummary(
            dayStart, dayStart + 24 * 3600000LL, generatedAtMs)
            .value(QStringLiteral("sleep")).toObject();
        QCOMPARE(sleep.value(QStringLiteral("source")).toString(),
            QStringLiteral("local_estimate"));
        QCOMPARE(sleep.value(
            QStringLiteral("duration_minutes")).toInt(), 120);
    }

    void sleepUnavailableWithInsufficientMovementData()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        HealthStore store(
            dir.filePath(QStringLiteral("health.db")));
        QVERIFY(store.open());

        // Only a couple of overnight movement samples: far below the
        // minimum needed to honestly claim a detected sleep session.
        const QDateTime nightStart(
            QDate(2024, 3, 1), QTime(23, 0));
        QVector<HealthStore::Sample> samples;
        for (int index = 0; index < 3; ++index) {
            HealthStore::Sample sample;
            sample.ts = nightStart.toMSecsSinceEpoch()
                + index * 10 * 60000LL;
            sample.metric = QStringLiteral("movement");
            sample.value = 1;
            sample.quality = 0;
            sample.source = QStringLiteral("accelerometer");
            sample.sourceTs = sample.ts;
            samples.append(sample);
        }
        QVERIFY(store.writeSamples(samples));

        const qint64 generatedAtMs =
            nightStart.toMSecsSinceEpoch() + 3 * 10 * 60000LL;
        const qint64 dayStart =
            QDateTime(QDate(2024, 3, 1), QTime(0, 0))
                .toMSecsSinceEpoch();
        const QJsonObject summary = store.dailyHealthSummary(
            dayStart, dayStart + 24 * 3600000LL, generatedAtMs);

        const QJsonObject sleep =
            summary.value(QStringLiteral("sleep")).toObject();
        QVERIFY(!sleep.value(QStringLiteral("available")).toBool());
        QCOMPARE(sleep.value(QStringLiteral("source")).toString(),
            QStringLiteral("none"));
    }
};

QTEST_MAIN(TestHealthSummary)
#include "tst_healthsummary.moc"
