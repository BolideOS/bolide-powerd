#include "activityclassifier.h"

#include <QtMath>
#include <cmath>

ActivityClassifier::ActivityClassifier()
    : ActivityClassifier(Policy())
{
}

ActivityClassifier::ActivityClassifier(const Policy &policy)
    : m_policy(policy)
{
    reset();
}

void ActivityClassifier::setPolicy(const Policy &policy)
{
    m_policy = policy;
    reset();
}

void ActivityClassifier::reset()
{
    m_hasGravity = false;
    m_gravityMagnitude = 0.0;
    m_peakDeviationMg = 0.0;
    m_samples = 0;
    m_activeSamples = 0;
    m_quietSamples = 0;
    m_activeStreak = 0;
    m_maxActiveStreak = 0;
    m_lastTimestampUs = 0;
}

void ActivityClassifier::addSample(
    quint64 timestampUs, double x, double y, double z)
{
    const double magnitude =
        qSqrt(x * x + y * y + z * z);
    if (timestampUs == 0 || timestampUs <= m_lastTimestampUs ||
        !std::isfinite(magnitude) || magnitude < 0.0 ||
        magnitude > 16000.0) {
        return;
    }
    m_lastTimestampUs = timestampUs;
    if (!m_hasGravity) {
        m_gravityMagnitude = magnitude;
        m_hasGravity = true;
        ++m_samples;
        ++m_quietSamples;
        return;
    }

    const double deviation = qAbs(magnitude - m_gravityMagnitude);
    const double alpha = qBound(0.01, m_policy.gravityAlpha, 1.0);
    m_gravityMagnitude += alpha * (magnitude - m_gravityMagnitude);
    m_peakDeviationMg = qMax(m_peakDeviationMg, deviation);
    ++m_samples;
    if (deviation >= m_policy.activeDeviationMg) {
        ++m_activeSamples;
        ++m_activeStreak;
        m_maxActiveStreak = qMax(m_maxActiveStreak, m_activeStreak);
    } else {
        m_activeStreak = 0;
        if (deviation <= m_policy.quietDeviationMg)
            ++m_quietSamples;
    }
}

ActivityClassifier::Result ActivityClassifier::finish() const
{
    Result result;
    result.samples = m_samples;
    result.activeSamples = m_activeSamples;
    result.quietSamples = m_quietSamples;
    result.peakDeviationMg = m_peakDeviationMg;
    if (m_samples < m_policy.minimumSamples) {
        return result;
    }

    const double activeRatio =
        static_cast<double>(m_activeSamples) / m_samples;
    const double quietRatio =
        static_cast<double>(m_quietSamples) / m_samples;
    if (activeRatio >= m_policy.activeRatio &&
        m_maxActiveStreak >= m_policy.minimumActiveStreak) {
        result.state = State::Active;
        result.confidence = qMin(1.0, qMax(
            0.0,
            0.5 * (activeRatio / m_policy.activeRatio) +
            0.5 * (static_cast<double>(m_maxActiveStreak) /
                   m_policy.minimumActiveStreak)));
    } else if (quietRatio >= m_policy.quietRatio &&
               m_peakDeviationMg < m_policy.activeDeviationMg) {
        result.state = State::Still;
        result.confidence = quietRatio;
    }
    return result;
}

QString ActivityClassifier::stateName(State state)
{
    switch (state) {
    case State::Still:
        return QStringLiteral("still");
    case State::Active:
        return QStringLiteral("active");
    case State::Unknown:
        return QStringLiteral("unknown");
    }
    return QStringLiteral("unknown");
}

QJsonObject ActivityClassifier::toJson(const Result &result)
{
    QJsonObject object;
    object[QStringLiteral("state")] = stateName(result.state);
    object[QStringLiteral("confidence")] = result.confidence;
    object[QStringLiteral("samples")] = result.samples;
    object[QStringLiteral("active_samples")] = result.activeSamples;
    object[QStringLiteral("quiet_samples")] = result.quietSamples;
    object[QStringLiteral("peak_deviation_mg")] =
        result.peakDeviationMg;
    return object;
}
