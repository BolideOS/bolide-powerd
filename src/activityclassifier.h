#ifndef ACTIVITYCLASSIFIER_H
#define ACTIVITYCLASSIFIER_H

#include <QJsonObject>
#include <QString>

class ActivityClassifier
{
public:
    enum class State {
        Unknown,
        Still,
        Active
    };

    struct Policy {
        int minimumSamples = 8;
        int minimumActiveStreak = 4;
        double activeDeviationMg = 150.0;
        double quietDeviationMg = 60.0;
        double activeRatio = 0.25;
        double quietRatio = 0.75;
        double gravityAlpha = 0.1;
    };

    struct Result {
        State state = State::Unknown;
        double confidence = 0.0;
        int samples = 0;
        int activeSamples = 0;
        int quietSamples = 0;
        double peakDeviationMg = 0.0;
    };

    ActivityClassifier();
    explicit ActivityClassifier(const Policy &policy);

    void setPolicy(const Policy &policy);
    void reset();
    void addSample(quint64 timestampUs, double x, double y, double z);
    Result finish() const;

    static QString stateName(State state);
    static QJsonObject toJson(const Result &result);

private:
    Policy m_policy;
    bool m_hasGravity;
    double m_gravityMagnitude;
    double m_peakDeviationMg;
    int m_samples;
    int m_activeSamples;
    int m_quietSamples;
    int m_activeStreak;
    int m_maxActiveStreak;
    quint64 m_lastTimestampUs;
};

#endif
