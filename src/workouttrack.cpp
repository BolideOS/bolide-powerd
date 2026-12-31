#include "workouttrack.h"

#include <QtMath>
#include <cmath>

namespace {

constexpr double kEarthRadiusM = 6371000.0;
constexpr double kMaxAccuracyM = 50.0;
constexpr double kMinStepM = 5.0;
constexpr double kMinPaceDistanceM = 10.0;
constexpr qint64 kPaceWindowMs = 30000;
constexpr int kMaxHeights = 120;

double distanceBetween(double latitude1, double longitude1,
                       double latitude2, double longitude2)
{
    const double phi1 = qDegreesToRadians(latitude1);
    const double phi2 = qDegreesToRadians(latitude2);
    const double halfPhi = (phi2 - phi1) / 2;
    const double halfLambda = qDegreesToRadians(longitude2 - longitude1) / 2;
    const double a = std::pow(std::sin(halfPhi), 2) +
        std::cos(phi1) * std::cos(phi2) * std::pow(std::sin(halfLambda), 2);
    return 2 * kEarthRadiusM * std::asin(std::sqrt(qMin(1.0, a)));
}

} // namespace

double WorkoutTrack::maxSpeedFor(const QString &workoutType)
{
    return workoutType == QLatin1String("cycling") ? 30.0 : 12.0;
}

double WorkoutTrack::pressureAltitude(double pascal)
{
    return 44330.0 * (1.0 - std::pow(pascal / 101325.0, 0.190295));
}

void WorkoutTrack::start(double maxSpeedMps)
{
    *this = WorkoutTrack();
    m_maxSpeedMps = maxSpeedMps;
}

void WorkoutTrack::interrupt()
{
    m_hasAnchor = false;
    m_hasAltitude = false;
    m_recent.clear();
    m_paceSecondsPerKm = 0;
}

void WorkoutTrack::resumeFrom(
    qint64 timestampMs, double latitude, double longitude)
{
    m_hasAnchor = true;
    m_anchorMs = timestampMs;
    m_anchorLatitude = latitude;
    m_anchorLongitude = longitude;
}

double WorkoutTrack::addFix(qint64 timestampMs, double latitude,
                            double longitude, double accuracy)
{
    if (accuracy > kMaxAccuracyM)
        return 0;
    double moved = 0;
    if (!m_hasAnchor) {
        resumeFrom(timestampMs, latitude, longitude);
    } else {
        const double distance = distanceBetween(
            m_anchorLatitude, m_anchorLongitude, latitude, longitude);
        const double seconds = (timestampMs - m_anchorMs) / 1000.0;
        if (seconds > 0 && distance > m_maxSpeedMps * seconds + accuracy)
            return 0;
        if (distance >= qMax(kMinStepM, accuracy / 2)) {
            moved = distance;
            m_distance += distance;
            resumeFrom(timestampMs, latitude, longitude);
        }
    }
    updatePace(timestampMs);
    return moved;
}

void WorkoutTrack::updatePace(qint64 timestampMs)
{
    m_recent.append({timestampMs, m_distance});
    while (m_recent.size() > 2 &&
           m_recent.at(1).timestampMs <= timestampMs - kPaceWindowMs)
        m_recent.removeFirst();
    const double distance = m_distance - m_recent.first().distance;
    const double seconds =
        (timestampMs - m_recent.first().timestampMs) / 1000.0;
    m_paceSecondsPerKm = distance >= kMinPaceDistanceM && seconds > 0
        ? seconds * 1000.0 / distance : 0;
}

double WorkoutTrack::addGpsAltitude(double altitudeM)
{
    // 0 is what the receiver reports without an altitude.
    if (m_usesPressure || altitudeM == 0)
        return 0;
    return climb(altitudeM, 0.1, 10.0);
}

double WorkoutTrack::addPressure(double pascal)
{
    if (pascal < 30000 || pascal > 120000)
        return 0;
    if (!m_usesPressure) {
        m_usesPressure = true;
        m_hasAltitude = false;
        m_heights.clear();
        m_nextHeightMs = 0;
    }
    // Height above sea level in the standard atmosphere. Only differences
    // matter here, so today's sea level pressure does not.
    return climb(pressureAltitude(pascal), 0.5, 3.0);
}

void WorkoutTrack::recordHeight(qint64 timestampMs)
{
    if (!m_hasAltitude || timestampMs < m_nextHeightMs)
        return;
    m_heights.append(m_altitude);
    if (m_heights.size() > kMaxHeights) {
        for (int i = m_heights.size() - 2; i > 0; i -= 2)
            m_heights.remove(i);
        m_heightStepMs *= 2;
    }
    m_nextHeightMs = timestampMs + m_heightStepMs;
}

double WorkoutTrack::climb(double altitudeM, double smoothing, double step)
{
    if (!m_hasAltitude) {
        m_hasAltitude = true;
        m_altitude = altitudeM;
        m_lowPoint = altitudeM;
        m_highPoint = altitudeM;
        return 0;
    }
    m_altitude += (altitudeM - m_altitude) * smoothing;
    if (m_altitude > m_highPoint)
        m_highPoint = m_altitude;
    if (m_highPoint - m_altitude >= step) {
        m_descent += m_highPoint - m_altitude;
        m_highPoint = m_altitude;
    }
    if (m_altitude < m_lowPoint)
        m_lowPoint = m_altitude;
    const double gained = m_altitude - m_lowPoint;
    if (gained < step)
        return 0;
    m_lowPoint = m_altitude;
    return gained;
}
