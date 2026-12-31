#ifndef WORKOUTTRACK_H
#define WORKOUTTRACK_H

#include <QString>
#include <QVector>
#include <QtGlobal>

// Turns the positions and altitudes of a workout into distance, pace and climb.
//
// A position counts once it is clearly away from the last one that counted, so
// the wander of a GPS that is standing still adds nothing, and positions that
// would need an impossible speed are dropped.
class WorkoutTrack
{
public:
    // The fastest a workout of this type plausibly moves.
    static double maxSpeedFor(const QString &workoutType);
    // Height in the standard atmosphere, in metres.
    static double pressureAltitude(double pascal);

    void start(double maxSpeedMps);
    // Forget where we were: the way covered while paused does not count.
    void interrupt();
    // Carry on from a known place after a restart of the daemon.
    void resumeFrom(qint64 timestampMs, double latitude, double longitude);

    // Each returns what to add to the total, in metres.
    double addFix(qint64 timestampMs, double latitude, double longitude,
                  double accuracy);
    double addGpsAltitude(double altitudeM);
    double addPressure(double pascal);

    // Heights in metres, evenly spread over the workout so far.
    void recordHeight(qint64 timestampMs);
    const QVector<double> &heights() const { return m_heights; }
    // Total way down, filtered like the climb.
    double descentM() const { return m_descent; }

    // Over the last half minute; 0 while standing still.
    double paceSecondsPerKm() const { return m_paceSecondsPerKm; }
    double speedMps() const
    {
        return m_paceSecondsPerKm > 0 ? 1000.0 / m_paceSecondsPerKm : 0.0;
    }

private:
    struct Point { qint64 timestampMs; double distance; };

    double climb(double altitudeM, double smoothing, double step);
    void updatePace(qint64 timestampMs);

    double m_maxSpeedMps = 12.0;
    bool m_hasAnchor = false;
    qint64 m_anchorMs = 0;
    double m_anchorLatitude = 0;
    double m_anchorLongitude = 0;
    double m_distance = 0;
    QVector<Point> m_recent;
    double m_paceSecondsPerKm = 0;

    bool m_usesPressure = false;
    bool m_hasAltitude = false;
    double m_altitude = 0;
    double m_lowPoint = 0;
    double m_highPoint = 0;
    double m_descent = 0;
    QVector<double> m_heights;
    qint64 m_heightStepMs = 5000;
    qint64 m_nextHeightMs = 0;
};

#endif // WORKOUTTRACK_H
