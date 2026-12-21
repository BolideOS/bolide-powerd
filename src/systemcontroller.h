#ifndef SYSTEMCONTROLLER_H
#define SYSTEMCONTROLLER_H

#include <QObject>
#include <QDBusInterface>
#include <QMap>
#include <QTimer>
#include "profilemodel.h"

class SystemController : public QObject
{
    Q_OBJECT
    Q_DISABLE_COPY(SystemController)

public:
    explicit SystemController(QObject *parent = nullptr);
    ~SystemController() override;

    bool applyConfig(const SystemConfig &config);
    bool applyCpuConfig(const CpuConfig &config);
    bool applyProcessConfig(const ProcessConfig &config);
    SystemConfig currentConfig() const;

    bool setBackgroundSync(BackgroundSyncMode mode);

    // CPU control
    bool setCpuGovernor(CpuGovernor governor);
    bool setCpuMaxCores(int maxCores);
    bool requestInteractionBoost(int durationMs);
    void triggerScreenBoost();

    // Process/service control
    bool setAudioModules(bool enabled);

    // Query availability
    bool isSystemdAvailable() const;

    // Called by RadioController when radio state changes
    void updateBackgroundSyncServices(BackgroundSyncMode mode, bool radiosEnabled);

public slots:
    // MCE display state change — triggers screen boost
    void onDisplayStateChanged(const QString &state);

signals:
    void systemError(const QString &component, const QString &error);
    void configApplied(const SystemConfig &config);
    void cpuConfigApplied(const CpuConfig &config);
    void processConfigApplied(const ProcessConfig &config);

private:
    bool writeSysfs(const QString &path, const QString &value);
    bool writeVerifiedSysfs(const QString &path, const QString &value);
    QString readSysfs(const QString &path);
    QString detectBestGovernor();
    // CPU-to-DDR bandwidth votes (devfreq "*cpubw*"); idle policy pins them to powersave
    void raiseBoostBandwidth(bool remember);
    void restoreBoostBandwidth();

    // systemd D-Bus for system service control
    QDBusInterface *m_systemd;

    // Overridden only by tests to avoid live /sys writes
    QString m_sysRoot;
    static constexpr int kCpuCoresUnknown = -1;

    SystemConfig m_currentConfig;
    CpuConfig m_currentCpuConfig;
    ProcessConfig m_currentProcessConfig;
    
    // State tracking
    bool m_systemdAvailable;
    bool m_radiosEnabled;

    // Screen boost
    QTimer m_boostTimer;
    CpuGovernor m_preBoostGovernor;
    int m_preBoostCores;
    QMap<QString, QString> m_preBoostBandwidth;
    bool m_boosting;
    static constexpr int SCREEN_BOOST_DURATION_MS = 1000;

    // A CPU hotplug write can fail transiently (EBUSY). Remember what the
    // profile asked for so a failed write is retried and a boost can still
    // restore the intended policy.
    void scheduleCpuRetry();
    bool applyCpuPolicy(const CpuConfig &config);
    CpuConfig m_requestedCpuConfig;
    bool m_cpuRequested = false;
    QTimer m_cpuRetryTimer;
    int m_cpuRetryAttempt = 0;

    friend class TestControllers;
};

#endif // SYSTEMCONTROLLER_H
