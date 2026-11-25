#include "subsystempolicy.h"

QSet<QString> profileSubsystemRequirements(const PowerProfile &profile)
{
    QSet<QString> result;

    if (profile.radios.ble.state == RadioState::On &&
        profile.radios.ble.sync_mode == SyncMode::Manual)
        result.insert(QStringLiteral("bluetooth"));
    if (profile.radios.wifi.state == RadioState::On &&
        profile.radios.wifi.sync_mode == SyncMode::Manual)
        result.insert(QStringLiteral("wifi"));
    if (profile.radios.lte.state != LteState::Off)
        result.insert(QStringLiteral("modem"));

    if (profile.processes.audio_enabled ||
        profile.processes.pulseaudio != ServiceState::Stopped)
        result.insert(QStringLiteral("audio"));

    if (profile.sensors.gps != GpsMode::Off) {
        result.insert(QStringLiteral("gnss"));
        result.insert(QStringLiteral("sensors"));
    }

    const bool needsSensors =
        profile.sensors.accelerometer != SensorMode::Off ||
        profile.sensors.gyroscope != SensorMode::Off ||
        profile.sensors.heart_rate != SensorMode::Off ||
        profile.sensors.hrv != HrvMode::Off ||
        profile.sensors.spo2 != Spo2Mode::Off ||
        profile.sensors.barometer != BaroMode::Off ||
        profile.sensors.compass != CompassMode::Off ||
        profile.sensors.ambient_light != AmbientLightMode::Off;
    if (needsSensors)
        result.insert(QStringLiteral("sensors"));

    return result;
}

QSet<QString> healthSubsystemRequirements(const HealthSettings &settings)
{
    QSet<QString> result;
    if (!settings.enabled)
        return result;

    if (settings.steps.enabled ||
        settings.heartRate.enabled ||
        settings.hrv.enabled ||
        settings.spo2.enabled)
        result.insert(QStringLiteral("sensors"));
    return result;
}
