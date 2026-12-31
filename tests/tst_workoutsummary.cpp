#include <QtTest>

#include <QJsonArray>
#include <QJsonDocument>

#include "workoutsummary.h"

namespace {

constexpr qint64 kStart = 1765000000000;
// One metre of latitude.
constexpr double kMetre = 1.0 / 111195.0;

QJsonObject state(int seconds, const QString &type = QStringLiteral("hike"),
                  const QJsonObject &metrics = QJsonObject())
{
    return QJsonObject {
        {QStringLiteral("session_id"), QStringLiteral("workout-1")},
        {QStringLiteral("workout_type"), type},
        {QStringLiteral("start_timestamp_ms"), static_cast<double>(kStart)},
        {QStringLiteral("end_timestamp_ms"),
         static_cast<double>(kStart + seconds * 1000)},
        {QStringLiteral("elapsed_seconds"), seconds},
        {QStringLiteral("metrics"), metrics}};
}

} // namespace

class TestWorkoutSummary : public QObject
{
    Q_OBJECT

private slots:
    void emptyWorkoutReportsOnlyWhatIsKnown();
    void singlePointGivesNoMap();
    void heartRateIsDownsampledWithGaps();
    void sparseHeartRateGivesNoEffort();
    void gpsGivesMovingTimeSpeedAndTrack();
    void recordedSpeedSpikeDoesNotSetTheMaximum();
    void climbAndDescentFollowPressure();
    void hugeTrackIsCappedAndKeepsCorners();
    void replyStaysSmall();
};

void TestWorkoutSummary::emptyWorkoutReportsOnlyWhatIsKnown()
{
    const QJsonObject result = WorkoutSummary(state(
        600, QStringLiteral("indoor_run"),
        QJsonObject {{QStringLiteral("steps"), 900}})).result();
    QCOMPARE(result.value("v").toInt(), 1);
    QVERIFY(result.value("found").toBool());
    QCOMPARE(result.value("elapsed_s").toInt(), 600);
    QCOMPARE(result.value("steps").toInt(), 900);
    QCOMPARE(result.value("cadence_spm").toInt(), 90);
    for (const char *key : {"avg_hr", "hr", "hr_zone_s", "effort", "track",
                            "bounds", "moving_s", "max_speed_mps",
                            "avg_pace_s_per_km", "distance_m", "elevation",
                            "ascent_m", "calories"})
        QVERIFY2(!result.contains(QLatin1String(key)), key);
}

void TestWorkoutSummary::singlePointGivesNoMap()
{
    WorkoutSummary summary(state(60));
    summary.addPosition(kStart, 47.6, -122.3, 5);
    summary.addHeartRate(kStart + 1000, 101);
    const QJsonObject result = summary.result();
    QVERIFY(!result.contains("track"));
    QVERIFY(!result.contains("moving_s"));
    QCOMPARE(result.value("avg_hr").toInt(), 101);
    QCOMPARE(result.value("hr").toArray().size(), 1);
}

void TestWorkoutSummary::heartRateIsDownsampledWithGaps()
{
    WorkoutSummary summary(state(3600));
    // Every second, with nothing from minute 20 to minute 30.
    for (int i = 0; i < 3600; ++i) {
        if (i < 1200 || i >= 1800)
            summary.addHeartRate(kStart + i * 1000, i < 1800 ? 110 : 150);
    }
    const QJsonObject result = summary.result();
    const QJsonArray hr = result.value("hr").toArray();
    QCOMPARE(hr.size(), 60);
    QCOMPARE(hr.at(0).toInt(), 110);
    QVERIFY(hr.at(25).isNull());
    QCOMPARE(hr.at(59).toInt(), 150);
    QCOMPARE(result.value("max_hr").toInt(), 150);
    QCOMPARE(result.value("min_hr").toInt(), 110);
    const QJsonArray zones = result.value("hr_zone_s").toArray();
    QCOMPARE(zones.at(1).toInt(), 1200 + 299); // The pause counts 5 min.
    QCOMPARE(zones.at(3).toInt(), 1800);
    const QJsonObject effort = result.value("effort").toObject();
    QCOMPARE(effort.value("load").toInt(), qRound(1499 / 60.0 + 30 * 3));
    QCOMPARE(effort.value("label").toString(), QStringLiteral("Hard"));
}

void TestWorkoutSummary::sparseHeartRateGivesNoEffort()
{
    WorkoutSummary summary(state(7200));
    for (int i = 0; i < 4; ++i)
        summary.addHeartRate(kStart + i * 1800000, 120);
    const QJsonObject result = summary.result();
    QCOMPARE(result.value("avg_hr").toInt(), 120);
    QVERIFY(result.contains("hr_zone_s"));
    QVERIFY(!result.contains("effort"));
}

void TestWorkoutSummary::gpsGivesMovingTimeSpeedAndTrack()
{
    WorkoutSummary summary(state(300));
    // Walk 2 m/s north for 100 s, stand for 100 s, walk on for 100 s.
    double north = 0;
    for (int i = 0; i <= 300; ++i) {
        if (i > 0 && (i <= 100 || i > 200))
            north += 2;
        summary.addPosition(kStart + i * 1000, 47.6 + north * kMetre, -122.3,
                            4);
    }
    const QJsonObject result = summary.result();
    QVERIFY(qAbs(result.value("distance_m").toInt() - 400) <= 6);
    QVERIFY(qAbs(result.value("moving_s").toInt() - 200) <= 5);
    QVERIFY(qAbs(result.value("avg_speed_mps").toDouble() - 2) < 0.1);
    QVERIFY(qAbs(result.value("max_speed_mps").toDouble() - 2) < 0.1);
    QVERIFY(qAbs(result.value("avg_pace_s_per_km").toInt() - 500) <= 15);
    QVERIFY(result.value("track").toArray().size() >= 2);
    const QJsonArray bounds = result.value("bounds").toArray();
    QCOMPARE(bounds.size(), 4);
    QVERIFY(bounds.at(2).toDouble() > bounds.at(0).toDouble());
}

void TestWorkoutSummary::recordedSpeedSpikeDoesNotSetTheMaximum()
{
    WorkoutSummary summary(state(60));
    for (int i = 0; i < 60; ++i)
        summary.addSpeed(kStart + i * 1000,
                         i == 30 ? 11.0 : i < 10 ? 0.1 : 3.0);
    summary.addPosition(kStart, 47.6, -122.3, 5);
    const QJsonObject result = summary.result();
    QCOMPARE(result.value("moving_s").toInt(), 50);
    QCOMPARE(result.value("distance_m").toInt(), 0);
    QVERIFY(!result.contains("max_speed_mps"));

    WorkoutSummary measured(state(
        60, QStringLiteral("hike"),
        QJsonObject {{QStringLiteral("distance_m"), 150}}));
    for (int i = 0; i < 60; ++i)
        measured.addSpeed(kStart + i * 1000, i == 30 ? 11.0 : 3.0);
    QCOMPARE(measured.result().value("max_speed_mps").toDouble(), 3.0);
}

void TestWorkoutSummary::climbAndDescentFollowPressure()
{
    WorkoutSummary summary(state(1200));
    // Down about 8 Pa per metre: 100 m up, then back down.
    for (int i = 0; i <= 120; ++i) {
        const double metres = i <= 60 ? i * 100.0 / 60 : (120 - i) * 100.0 / 60;
        summary.addPressure(kStart + i * 10000, 101325 - metres * 12.0);
    }
    summary.addGpsAltitude(kStart, 200);
    const QJsonObject result = summary.result();
    QVERIFY(qAbs(result.value("ascent_m").toInt() - 100) <= 8);
    QVERIFY(qAbs(result.value("descent_m").toInt() - 100) <= 8);
    const QJsonArray elevation = result.value("elevation").toArray();
    QCOMPARE(elevation.size(), 60);
    // Shifted to the height the receiver reports.
    QVERIFY(elevation.at(0).toDouble() < 200);
    QVERIFY(elevation.at(30).toDouble() > elevation.at(0).toDouble() + 80);
}

void TestWorkoutSummary::hugeTrackIsCappedAndKeepsCorners()
{
    QVector<WorkoutSummary::Point> square;
    for (int i = 0; i < 20000; ++i) {
        const int side = i / 5000;
        const double t = (i % 5000) * kMetre;
        const double edge = 5000 * kMetre;
        square.append(side == 0 ? WorkoutSummary::Point {t, 0}
            : side == 1 ? WorkoutSummary::Point {edge, t}
            : side == 2 ? WorkoutSummary::Point {edge - t, edge}
                        : WorkoutSummary::Point {0, edge - t});
    }
    const auto simple = WorkoutSummary::simplify(square, 150);
    QVERIFY(simple.size() <= 150);
    for (int corner : {0, 5000, 10000, 15000, 19999}) {
        bool found = false;
        for (const auto &point : simple) {
            found = found ||
                (point.latitude == square.at(corner).latitude &&
                 point.longitude == square.at(corner).longitude);
        }
        QVERIFY(found);
    }
}

void TestWorkoutSummary::replyStaysSmall()
{
    WorkoutSummary summary(state(36000));
    for (int i = 0; i < 36000; ++i) {
        summary.addHeartRate(kStart + i * 1000, 100 + i % 70);
        summary.addPosition(kStart + i * 1000,
                            47.6 + i * 2 * kMetre,
                            -122.3 + (i % 100) * kMetre, 4);
        summary.addPressure(kStart + i * 1000, 101000 + i % 500);
    }
    const QJsonObject result = summary.result();
    QCOMPARE(result.value("track").toArray().size(), 150);
    QCOMPARE(result.value("hr").toArray().size(), 60);
    QCOMPARE(result.value("elevation").toArray().size(), 60);
    QVERIFY(QJsonDocument(result).toJson(QJsonDocument::Compact).size() < 8000);
}

QTEST_GUILESS_MAIN(TestWorkoutSummary)
#include "tst_workoutsummary.moc"
