#include "workoutsummary.h"

#include <QJsonArray>
#include <QtMath>
#include <algorithm>
#include <cmath>
#include <queue>
#include <vector>

namespace {

constexpr double kMaxAccuracyM = 50.0;
// The longest pause between fixes of the sparsest profile, plus some slack.
constexpr qint64 kMaxFixGapMs = 360000;
constexpr double kMovingMps = 0.5;
constexpr int kMedianWindow = 5;
// A heart rate reading stands for at most this long.
constexpr qint64 kMaxHeartRateCoverMs = 300000;
constexpr qint64 kDayMs = 86400000;

double number(const QJsonObject &object, const char *key)
{
    return object.value(QLatin1String(key)).toVariant().toDouble();
}

double rounded(double value, int decimals)
{
    const double scale = std::pow(10.0, decimals);
    return std::round(value * scale) / scale;
}

// The highest value a short running median reaches, so single spikes of a
// jumpy receiver do not count.
double peakSpeed(const QVector<double> &speeds)
{
    const int window = qMin(kMedianWindow, speeds.size());
    double peak = 0;
    for (int i = 0; window > 0 && i + window <= speeds.size(); ++i) {
        QVector<double> values = speeds.mid(i, window);
        std::sort(values.begin(), values.end());
        peak = qMax(peak, values.at((window - 1) / 2));
    }
    return peak;
}

double mean(const QVector<QPair<qint64, double>> &samples)
{
    double sum = 0;
    for (const auto &sample : samples)
        sum += sample.second;
    return samples.isEmpty() ? 0 : sum / samples.size();
}

// Edwards-style load: minutes in each zone times the zone number, so time
// below 100 bpm counts nothing.
QString effortLabel(int load)
{
    if (load < 40)
        return QStringLiteral("Easy");
    if (load < 100)
        return QStringLiteral("Moderate");
    if (load < 200)
        return QStringLiteral("Hard");
    return QStringLiteral("Very hard");
}

} // namespace

WorkoutSummary::WorkoutSummary(const QJsonObject &state)
    : m_state(state)
    , m_type(state.value(QStringLiteral("workout_type")).toString())
    , m_startMs(static_cast<qint64>(number(state, "start_timestamp_ms")))
    , m_endMs(static_cast<qint64>(number(state, "end_timestamp_ms")))
    , m_elapsedS(number(state, "elapsed_seconds"))
{
    if (m_elapsedS <= 0)
        m_elapsedS = number(state, "elapsed_ms") / 1000.0;
    if (m_elapsedS <= 0 && m_startMs > 0 && m_endMs > m_startMs)
        m_elapsedS = (m_endMs - m_startMs) / 1000.0;
    m_path.start(WorkoutTrack::maxSpeedFor(m_type));
    m_climb.start(WorkoutTrack::maxSpeedFor(m_type));
}

void WorkoutSummary::addHeartRate(qint64 timestampMs, double bpm)
{
    if (bpm >= 30 && bpm <= 240)
        m_heartRate.append(qMakePair(timestampMs, bpm));
}

void WorkoutSummary::addSteps(double count)
{
    if (count > 0 && count < 100000)
        m_steps += count;
}

void WorkoutSummary::addPosition(qint64 timestampMs, double latitude,
                                 double longitude, double accuracy)
{
    if (timestampMs <= 0 || (latitude == 0 && longitude == 0) ||
        qAbs(latitude) > 90 || qAbs(longitude) > 180 ||
        accuracy > kMaxAccuracyM)
        return;
    if (m_hasAnchor && timestampMs - m_lastFixMs > kMaxFixGapMs) {
        m_path.interrupt();
        m_hasAnchor = false;
    }
    m_lastFixMs = timestampMs;
    const double moved =
        m_path.addFix(timestampMs, latitude, longitude, accuracy);
    if (m_hasAnchor && moved <= 0)
        return;
    const double seconds = (timestampMs - m_anchorMs) / 1000.0;
    if (m_hasAnchor && seconds > 0) {
        const double speed = moved / seconds;
        m_segmentSpeeds.append(speed);
        if (speed > kMovingMps)
            m_pathMovingMs += seconds * 1000.0;
        m_pathDistance += moved;
    }
    m_hasAnchor = true;
    m_anchorMs = timestampMs;
    m_points.append({latitude, longitude});
}

void WorkoutSummary::addSpeed(qint64 timestampMs, double speedMps)
{
    if (speedMps < 0 || speedMps > WorkoutTrack::maxSpeedFor(m_type))
        return;
    const qint64 gap = timestampMs - m_lastSpeedMs;
    if (m_lastSpeedMs > 0 && gap > 0 && gap <= kMaxFixGapMs &&
        speedMps > kMovingMps)
        m_speedMovingMs += gap;
    m_lastSpeedMs = timestampMs;
    m_speeds.append(speedMps);
    m_hasSpeed = m_hasSpeed || speedMps > 0;
}

void WorkoutSummary::addPressure(qint64 timestampMs, double pascal)
{
    if (pascal < 30000 || pascal > 120000)
        return;
    m_climbGain += m_climb.addPressure(pascal);
    m_pressureHeights.append(
        qMakePair(timestampMs, WorkoutTrack::pressureAltitude(pascal)));
}

void WorkoutSummary::addGpsAltitude(qint64 timestampMs, double altitudeM)
{
    if (altitudeM == 0 || qAbs(altitudeM) > 20000)
        return;
    m_gpsHeights.append(qMakePair(timestampMs, altitudeM));
    if (m_pressureHeights.isEmpty())
        m_climbGain += m_climb.addGpsAltitude(altitudeM);
}

QJsonArray WorkoutSummary::series(const Series &samples, int decimals) const
{
    qint64 first = samples.first().first;
    qint64 last = samples.last().first;
    if (m_startMs > 0 && m_startMs < first && first - m_startMs < kDayMs)
        first = m_startMs;
    if (m_endMs > last && m_endMs - last < kDayMs)
        last = m_endMs;
    const int count = qBound(1, samples.size(), static_cast<int>(kSeriesPoints));
    QVector<double> sums(count, 0);
    QVector<int> hits(count, 0);
    for (const auto &sample : samples) {
        const int index = static_cast<int>(qBound<qint64>(
            0, (sample.first - first) * count / qMax<qint64>(1, last - first),
            count - 1));
        sums[index] += sample.second;
        ++hits[index];
    }
    QJsonArray result;
    for (int i = 0; i < count; ++i) {
        result.append(hits.at(i)
            ? QJsonValue(rounded(sums.at(i) / hits.at(i), decimals))
            : QJsonValue(QJsonValue::Null));
    }
    return result;
}

QVector<WorkoutSummary::Point> WorkoutSummary::simplify(
    const QVector<Point> &points, int maxPoints)
{
    const int size = points.size();
    if (size <= maxPoints || maxPoints < 2)
        return points;
    const double scale =
        std::cos(qDegreesToRadians(points.first().latitude));
    struct Span {
        double offset;
        int from, to, split;
        bool operator<(const Span &other) const
        {
            return offset < other.offset;
        }
    };
    std::priority_queue<Span> spans;
    // Queue a span with the point that lies furthest from its straight line.
    const auto queue = [&](int from, int to) {
        if (to - from < 2)
            return;
        const double ax = points.at(from).longitude * scale;
        const double ay = points.at(from).latitude;
        const double dx = points.at(to).longitude * scale - ax;
        const double dy = points.at(to).latitude - ay;
        const double length = dx * dx + dy * dy;
        Span span {-1, from, to, from + 1};
        for (int i = from + 1; i < to; ++i) {
            const double px = points.at(i).longitude * scale - ax;
            const double py = points.at(i).latitude - ay;
            const double t = length > 0
                ? qBound(0.0, (px * dx + py * dy) / length, 1.0) : 0.0;
            const double ox = px - t * dx;
            const double oy = py - t * dy;
            if (ox * ox + oy * oy > span.offset) {
                span.offset = ox * ox + oy * oy;
                span.split = i;
            }
        }
        spans.push(span);
    };
    std::vector<bool> keep(size, false);
    keep[0] = keep[size - 1] = true;
    queue(0, size - 1);
    for (int kept = 2; kept < maxPoints && !spans.empty(); ++kept) {
        const Span span = spans.top();
        spans.pop();
        keep[span.split] = true;
        queue(span.from, span.split);
        queue(span.split, span.to);
    }
    QVector<Point> result;
    result.reserve(maxPoints);
    for (int i = 0; i < size; ++i) {
        if (keep[i])
            result.append(points.at(i));
    }
    return result;
}

QJsonObject WorkoutSummary::result() const
{
    const QJsonObject metrics =
        m_state.value(QStringLiteral("metrics")).toObject();
    QJsonObject result;
    // Unknown figures are left out rather than reported as zero.
    const auto put = [&result](const char *key, double value) {
        if (value > 0)
            result[QLatin1String(key)] = value;
    };
    const auto first = [](double a, double b) { return a > 0 ? a : b; };

    result[QStringLiteral("v")] = 1;
    result[QStringLiteral("found")] = true;
    result[QStringLiteral("session_id")] =
        m_state.value(QStringLiteral("session_id"));
    result[QStringLiteral("type")] = m_type;
    const QString name = m_state.value(QStringLiteral("name")).toString();
    if (!name.isEmpty())
        result[QStringLiteral("name")] = name.left(64);
    put("start_ms", m_startMs);
    put("end_ms", m_endMs);
    put("elapsed_s", std::round(m_elapsedS));

    Series heartRate = m_heartRate;
    std::stable_sort(heartRate.begin(), heartRate.end(),
                     [](const QPair<qint64, double> &a,
                        const QPair<qint64, double> &b) {
                         return a.first < b.first;
                     });
    double zones[5] = {0, 0, 0, 0, 0};
    double covered = 0, weighted = 0, low = 0, high = 0;
    for (int i = 0; i < heartRate.size(); ++i) {
        const qint64 at = heartRate.at(i).first;
        const double bpm = heartRate.at(i).second;
        qint64 next = i + 1 < heartRate.size()
            ? heartRate.at(i + 1).first
            : at + (i > 0 ? at - heartRate.at(i - 1).first : 0);
        if (i + 1 == heartRate.size() && m_endMs >= at)
            next = qMin(next, m_endMs);
        const double seconds =
            qBound<qint64>(0, next - at, kMaxHeartRateCoverMs) / 1000.0;
        const int zone = bpm < 100 ? 0 : bpm < 120 ? 1
            : bpm < 140 ? 2 : bpm < 160 ? 3 : 4;
        zones[zone] += seconds;
        covered += seconds;
        weighted += bpm * seconds;
        low = low > 0 ? qMin(low, bpm) : bpm;
        high = qMax(high, bpm);
    }
    const double average = covered > 0 ? weighted / covered : mean(heartRate);
    put("avg_hr", std::round(first(
        first(first(number(m_state, "avgHR"), number(m_state, "avg_hr")),
              number(metrics, "avg_hr")), average)));
    put("max_hr", std::round(first(
        first(first(number(m_state, "maxHR"), number(m_state, "max_hr")),
              number(metrics, "max_hr")), high)));
    put("min_hr", std::round(low));
    if (!heartRate.isEmpty()) {
        // Time while paused is not measured, so never report more than ran.
        const double fit = m_elapsedS > 0 && covered > m_elapsedS
            ? m_elapsedS / covered : 1.0;
        QJsonArray seconds;
        double load = 0;
        for (int zone = 0; zone < 5; ++zone) {
            seconds.append(std::round(zones[zone] * fit));
            load += zone * zones[zone] * fit / 60.0;
        }
        result[QStringLiteral("hr_zone_s")] = seconds;
        // Sparse readings say too little about the whole workout.
        if (covered > 0 && covered * fit >= m_elapsedS * 0.5) {
            QJsonObject effort;
            effort[QStringLiteral("load")] = qRound(load);
            effort[QStringLiteral("label")] = effortLabel(qRound(load));
            result[QStringLiteral("effort")] = effort;
        }
        result[QStringLiteral("hr")] = series(heartRate, 0);
    }

    const double distance = first(
        first(number(metrics, "distance_m"), number(m_state, "distance_m")),
        m_pathDistance);
    double moving = std::round(
        (m_hasSpeed ? m_speedMovingMs : m_pathMovingMs) / 1000.0);
    if (m_elapsedS > 0)
        moving = qMin(moving, std::round(m_elapsedS));
    put("distance_m", std::round(distance));
    put("moving_s", moving);
    if (distance >= 10) {
        double basis = moving > 0 ? moving : m_elapsedS;
        if (basis > 0 && distance / basis > WorkoutTrack::maxSpeedFor(m_type))
            basis = m_elapsedS;
        if (basis > 0) {
            const double speed = distance / basis;
            put("avg_speed_mps", rounded(speed, 2));
            put("avg_pace_s_per_km", std::round(1000.0 / speed));
            const double peak =
                peakSpeed(m_hasSpeed ? m_speeds : m_segmentSpeeds);
            if (moving > 0 && peak > 0)
                put("max_speed_mps", rounded(qMax(peak, speed), 2));
        }
    }

    const double steps = first(number(metrics, "steps"), m_steps);
    put("steps", std::round(steps));
    const double active = moving > 0 ? moving : m_elapsedS;
    if (m_type != QLatin1String("cycling") && active >= 60)
        put("cadence_spm", std::round(steps * 60.0 / active));
    put("calories", std::round(first(
        number(metrics, "calories"), number(m_state, "calories"))));

    put("ascent_m", std::round(first(
        number(metrics, "elevation_gain_m"), m_climbGain)));
    put("descent_m", std::round(m_climb.descentM()));
    Series heights = m_pressureHeights;
    if (heights.isEmpty()) {
        heights = m_gpsHeights;
    } else if (!m_gpsHeights.isEmpty()) {
        // Pressure gives the shape, the receiver the height above sea level.
        const double offset = mean(m_gpsHeights) - mean(heights);
        for (auto &sample : heights)
            sample.second += offset;
    }
    if (heights.size() >= 2)
        result[QStringLiteral("elevation")] = series(heights, 1);

    if (m_points.size() >= 2) {
        double south = m_points.first().latitude, north = south;
        double west = m_points.first().longitude, east = west;
        for (const Point &point : m_points) {
            south = qMin(south, point.latitude);
            north = qMax(north, point.latitude);
            west = qMin(west, point.longitude);
            east = qMax(east, point.longitude);
        }
        QJsonArray track;
        for (const Point &point : simplify(m_points, kTrackPoints)) {
            track.append(QJsonArray {rounded(point.latitude, 6),
                                     rounded(point.longitude, 6)});
        }
        result[QStringLiteral("track")] = track;
        result[QStringLiteral("bounds")] = QJsonArray {
            rounded(south, 6), rounded(west, 6),
            rounded(north, 6), rounded(east, 6)};
    }
    return result;
}
