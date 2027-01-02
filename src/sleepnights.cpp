#include "sleepnights.h"

#include <QDateTime>

#include <algorithm>

namespace SleepNights {

namespace {

constexpr qint64 kMinuteMs = 60000;
constexpr qint64 kMaxAwakeMs = 90 * kMinuteMs;
constexpr int kMinAsleepMinutes = 180;
constexpr int kDeep = 2;

Night nightOf(const QVector<Sample> &minutes, int first, int last)
{
    Night night;
    night.startMs = minutes.at(first).first;
    night.endMs = minutes.at(last).first + kMinuteMs;

    int stage = -1;
    const auto enter = [&](qint64 ts, int next) {
        if (next == stage)
            return;
        stage = next;
        night.timeline.append(QJsonObject{
            {QStringLiteral("timestamp"), static_cast<double>(ts)},
            {QStringLiteral("stage"), stage}});
    };
    qint64 expected = night.startMs;
    for (int i = first; i <= last; ++i) {
        const qint64 ts = minutes.at(i).first;
        if (ts > expected)
            enter(expected, 0);
        const bool deep = qRound(minutes.at(i).second) == kDeep;
        enter(ts, deep ? 2 : 1);
        ++(deep ? night.deepMinutes : night.lightMinutes);
        expected = ts + kMinuteMs;
    }
    night.awakeMinutes = qMax(0, int((night.endMs - night.startMs) / kMinuteMs)
                                     - night.asleepMinutes());
    return night;
}

// The level the heart rate settles at: its 10th percentile, as Fitness has it.
int restingHeartRate(const Night &night, const QVector<Sample> &heartRates)
{
    QVector<double> bpm;
    for (const Sample &sample : heartRates) {
        if (sample.first >= night.startMs && sample.first < night.endMs)
            bpm.append(sample.second);
    }
    if (bpm.size() < 10)
        return 0;
    std::sort(bpm.begin(), bpm.end());
    return qRound(bpm.at(bpm.size() / 10));
}

} // namespace

QVector<Night> fromMinutes(const QVector<Sample> &minutes,
                           const QVector<Sample> &heartRates)
{
    QVector<Night> nights;
    const auto endDay = [](const Night &night) {
        return QDateTime::fromMSecsSinceEpoch(night.endMs).date();
    };
    int first = 0;
    for (int i = 1; i <= minutes.size(); ++i) {
        if (i < minutes.size() &&
            minutes.at(i).first - minutes.at(i - 1).first <= kMaxAwakeMs)
            continue;
        const Night night = nightOf(minutes, first, i - 1);
        first = i;
        if (night.asleepMinutes() < kMinAsleepMinutes)
            continue;
        if (nights.isEmpty() || endDay(nights.last()) != endDay(night))
            nights.append(night);
        else if (night.asleepMinutes() > nights.last().asleepMinutes())
            nights.last() = night;
    }
    for (Night &night : nights)
        night.restingHr = restingHeartRate(night, heartRates);
    return nights;
}

QJsonObject payload(const Night &night)
{
    const int asleep = night.asleepMinutes();
    QJsonObject object{
        {QStringLiteral("start_time"),
         static_cast<double>(night.startMs / 1000)},
        {QStringLiteral("end_time"), static_cast<double>(night.endMs / 1000)},
        {QStringLiteral("duration_minutes"), asleep},
        {QStringLiteral("light_minutes"), night.lightMinutes},
        {QStringLiteral("deep_minutes"), night.deepMinutes},
        {QStringLiteral("rem_minutes"), 0},
        {QStringLiteral("awake_minutes"), night.awakeMinutes},
        {QStringLiteral("quality_score"),
         qRound(100.0 * asleep / (asleep + night.awakeMinutes))},
        {QStringLiteral("stage_timeline"), night.timeline},
        {QStringLiteral("method"), QStringLiteral("sensor_hub")}};
    if (night.restingHr > 0)
        object[QStringLiteral("overnight_resting_hr")] = night.restingHr;
    return object;
}

} // namespace SleepNights
