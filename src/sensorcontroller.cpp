#include "sensorcontroller.h"

namespace {

QString motionGateSourceName(SensorController::MotionGateSource source)
{
    switch (source) {
    case SensorController::MotionGateSource::ApRaw:
        return QStringLiteral("ap_raw");
    case SensorController::MotionGateSource::HubEvent:
        return QStringLiteral("hub_event");
    case SensorController::MotionGateSource::HubBatch:
        return QStringLiteral("hub_batch");
    case SensorController::MotionGateSource::HardwareResident:
        return QStringLiteral("hardware_resident");
    case SensorController::MotionGateSource::Unknown:
        return QStringLiteral("unknown");
    }
    return QStringLiteral("unknown");
}

} // namespace

SensorController::SensorController(QObject *parent)
    : QObject(parent)
{
}

SensorController::~SensorController()
{
}

bool SensorController::MotionGateCapabilities::qualifiedForSuspendGate() const
{
    const bool qualifiedSource =
        source == MotionGateSource::HubEvent ||
        source == MotionGateSource::HubBatch ||
        source == MotionGateSource::HardwareResident;
    return available && qualifiedSource && hardwareResident &&
        retainedWhileApSuspended && lowPowerQualified &&
        maximumReadingAgeMs > 0;
}

QJsonObject SensorController::MotionGateCapabilities::toJson() const
{
    QJsonObject result;
    result[QStringLiteral("available")] = available;
    result[QStringLiteral("source")] = motionGateSourceName(source);
    result[QStringLiteral("hardware_resident")] = hardwareResident;
    result[QStringLiteral("retained_while_ap_suspended")] =
        retainedWhileApSuspended;
    result[QStringLiteral("low_power_qualified")] = lowPowerQualified;
    result[QStringLiteral("maximum_reading_age_ms")] =
        maximumReadingAgeMs;
    result[QStringLiteral("qualified_for_suspend_gate")] =
        qualifiedForSuspendGate();
    result[QStringLiteral("fault")] = fault;
    return result;
}

QJsonObject SensorController::MotionGateReading::toJson() const
{
    QJsonObject result;
    result[QStringLiteral("valid")] = valid;
    result[QStringLiteral("fresh")] = fresh;
    result[QStringLiteral("active")] = active;
    result[QStringLiteral("confidence")] = confidence;
    result[QStringLiteral("observed_at_ms")] =
        static_cast<double>(observedAtMs);
    result[QStringLiteral("sequence")] =
        static_cast<double>(sequence);
    result[QStringLiteral("backend_generation")] =
        static_cast<double>(backendGeneration);
    result[QStringLiteral("source")] = motionGateSourceName(source);
    result[QStringLiteral("fault")] = fault;
    return result;
}

SensorController::MotionGateCapabilities
SensorController::motionGateCapabilities() const
{
    MotionGateCapabilities capabilities;
    capabilities.fault =
        QStringLiteral("motion_gate_capability_unknown");
    return capabilities;
}

SensorController::MotionGateReading
SensorController::lastMotionGateReading() const
{
    MotionGateReading reading;
    reading.fault =
        QStringLiteral("motion_gate_reading_unavailable");
    return reading;
}
