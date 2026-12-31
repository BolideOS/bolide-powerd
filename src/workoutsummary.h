#ifndef WORKOUTSUMMARY_H
#define WORKOUTSUMMARY_H

#include "workouttrack.h"

#include <QJsonObject>
#include <QPair>
#include <QString>
#include <QVector>

// Condenses the samples of one workout into the figures and short series a
// watch screen shows. Feed each kind of sample in time order, pressure before
// GPS altitude.
class WorkoutSummary
{
public:
    static constexpr int kSeriesPoints = 60;
    static constexpr int kTrackPoints = 150;

    // The stored workout state gives the time span, totals and import fields.
    explicit WorkoutSummary(const QJsonObject &state);

    void addHeartRate(qint64 timestampMs, double bpm);
    void addSteps(double count);
    void addPosition(qint64 timestampMs, double latitude, double longitude,
                     double accuracy);
    // For receivers that record a speed with the position.
    void addSpeed(qint64 timestampMs, double speedMps);
    void addPressure(qint64 timestampMs, double pascal);
    void addGpsAltitude(qint64 timestampMs, double altitudeM);

    QJsonObject result() const;

    struct Point { double latitude; double longitude; };
    // Keeps the corners: always adds the point furthest off the line first.
    static QVector<Point> simplify(const QVector<Point> &points, int maxPoints);

private:
    typedef QVector<QPair<qint64, double>> Series;

    QJsonArray series(const Series &samples, int decimals) const;

    QJsonObject m_state;
    QString m_type;
    qint64 m_startMs = 0;
    qint64 m_endMs = 0;
    double m_elapsedS = 0;

    Series m_heartRate;
    double m_steps = 0;

    WorkoutTrack m_path;
    bool m_hasAnchor = false;
    qint64 m_anchorMs = 0;
    qint64 m_lastFixMs = 0;
    Point m_anchor {0, 0};
    double m_pathDistance = 0;
    double m_pathMovingMs = 0;
    QVector<double> m_segmentSpeeds;
    QVector<Point> m_points;

    qint64 m_lastSpeedMs = 0;
    bool m_hasSpeed = false;
    double m_speedMovingMs = 0;
    QVector<double> m_speeds;

    WorkoutTrack m_climb;
    double m_climbGain = 0;
    Series m_pressureHeights;
    Series m_gpsHeights;
};

#endif // WORKOUTSUMMARY_H
