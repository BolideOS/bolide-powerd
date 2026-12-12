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
    }
};

QTEST_MAIN(TestHealthSummary)
#include "tst_healthsummary.moc"
