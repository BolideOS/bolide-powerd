#ifndef BATTERYMONITOR_H
#define BATTERYMONITOR_H

#include <QObject>
#include <QString>
#include <QVector>
#include <QTimer>
#include <QJsonObject>
#include <QJsonArray>

class PowerSupplyObserver;

class BatteryMonitor : public QObject
{
    Q_OBJECT
    Q_PROPERTY(int level READ level NOTIFY levelChanged)
    Q_PROPERTY(bool charging READ charging NOTIFY chargingChanged)
    Q_PROPERTY(bool chargerConnected READ chargerConnected NOTIFY chargerConnectedChanged)
    Q_PROPERTY(int healthPercent READ healthPercent NOTIFY healthChanged)
    Q_PROPERTY(int learnedCapacityMah READ learnedCapacityMah NOTIFY healthChanged)
    Q_PROPERTY(int designCapacityMah READ designCapacityMah NOTIFY healthChanged)
    Q_PROPERTY(int cycleCount READ cycleCount NOTIFY healthChanged)
    Q_PROPERTY(bool chargeLimitEnabled READ chargeLimitEnabled NOTIFY chargeLimitChanged)
    Q_PROPERTY(int chargeLimitPercent READ chargeLimitPercent NOTIFY chargeLimitChanged)

    friend class TestBatteryMonitor;
    friend class TestDBusInterface;
    friend class TestAutomationEngine;
    friend class TestDisplayController;

public:
    explicit BatteryMonitor(const QString &configDir, QObject *parent = nullptr);
    explicit BatteryMonitor(
        const QString &configDir, const QString &powerSupplyRoot,
        QObject *parent = nullptr);

    void start();
    void stop();
    void startChargerObserver();
    void refreshForHealthGate();
    QJsonObject chargerObservationDiagnostics() const;

    int level() const;
    bool charging() const;
    bool chargerConnected() const;
    QString chargerType() const;
    int healthPercent() const;
    int learnedCapacityMah() const;
    int designCapacityMah() const;
    int cycleCount() const;
    int voltageNowMv() const;
    int currentNowMa() const;
    int temperatureDeci() const;
    QString hardwareRevision() const;
    QString capacitySource() const;
    QString healthConfidence() const;
    QJsonObject healthInfo() const;
    // Coulomb counter reading in µAh (0 if the sysfs node is unavailable).
    // Used only for cheap consumption telemetry; callers compute their own
    // deltas between samples.
    int chargeCounterUah() const { return m_chargeCounterUah; }

    static QString normalizeHardwareRevision(const QByteArray &deviceTreeValue);
    static QString normalizeHardwareRevisionName(const QString &revision);
    static int designCapacityForBelugaRevision(const QString &hardwareRevision);

    // Charge limit (battery protection)
    bool chargeLimitEnabled() const;
    int chargeLimitPercent() const;
    // True while the charger input is held off by the limit.
    bool chargingPaused() const { return m_chargingSuspended; }
    // As full as the limit allows, including the short top-ups on the charger.
    bool heldAtChargeLimit() const { return m_heldAtLimit; }
    void setChargeLimitEnabled(bool enabled);
    void setChargeLimitPercent(int percent);

    struct BatteryEntry {
        qint64 timestamp;
        int level;
        bool charging;
        bool chargerConnected;
        QString activeProfile;
        bool screenOn;
        bool workoutActive;

        BatteryEntry()
            : timestamp(0), level(0), charging(false),
              chargerConnected(false), screenOn(false),
              workoutActive(false) {}

        BatteryEntry(qint64 ts, int lvl, bool chrg,
                     const QString &profile, bool screen, bool workout,
                     bool connected = false)
            : timestamp(ts), level(lvl), charging(chrg),
              chargerConnected(connected), activeProfile(profile),
              screenOn(screen), workoutActive(workout) {}
    };

    QVector<BatteryEntry> history(int hours) const;
    QJsonObject prediction() const;

    int historyDays() const;
    void setHistoryDays(int days);

signals:
    void levelChanged(int level);
    void chargingChanged(bool charging);
    void chargerConnectedChanged(bool connected);
    void significantChange(int level, bool charging);
    void healthChanged();
    void chargeLimitChanged(bool enabled, int percent);

public slots:
    void setActiveProfile(const QString &profileId);
    void setWorkoutActive(bool active);
    void onDisplayStateChanged(const QString &state);

private slots:
    void pollBattery();
    void heartbeat();
    void onUsbUnplugTimeout();

private:
    void readBatteryLevel();
    void readBatteryHealth();
    void updatePollSchedule();
    bool needsHeartbeat() const;
    void updateHeartbeatSchedule();
    void recordEntry();
    bool persistCurrentEntry(qint64 observedAtMs = 0, bool force = false);
    void loadHistory();
    void saveHistory();
    void loadHealthData();
    void saveHealthData();
    void updateLearnedCapacity(int chargeFullUah);
    void trimHistory();
    int readSysfsInt(const QString &filename) const;
    int readSysfsIntFrom(const QString &basePath, const QString &filename) const;
    void discoverPowerSupplySources();
    bool readChargerConnected() const;
    void discoverHardwareRevision();
    int readBestSource(const QString &filename, bool allowNegative = false) const;
    int knownDesignCapacityUah() const;

    // Software coulomb counting fallback
    void coulombAccumulate();
    void coulombReset();
    void coulombTryEstimate();
    bool m_chargeFullAvailable;

    QString m_configDir;
    QString m_powerSupplyRoot;
    QString m_powerSupplyPath;          // Primary node for level/status (type=Battery)
    QStringList m_chargerPaths;         // USB/Mains/Wireless supply nodes
    PowerSupplyObserver *m_chargerObserver = nullptr;
    QStringList m_healthSourcePaths;    // Ranked list of nodes to try for health data
    QString m_hostname;                 // Device codename for known-capacity fallback
    QString m_hardwareRevision;         // Oppo DT property, e.g. "3" or "A"
    QString m_capacitySource;           // fuel_gauge_design / beluga_hardware_revision / unavailable
    int m_level;
    bool m_charging;
    bool m_chargerConnected;
    int m_lastRecordedLevel;
    qint64 m_lastInteractionRecordMs;
    QString m_activeProfile;
    bool m_workoutActive;
    int m_historyDays;

    QVector<BatteryEntry> m_history;
    QTimer *m_pollTimer;
    QTimer *m_heartbeatTimer;
    QTimer *m_powerSupplyRefreshTimer;
    bool m_running = false;

    // Battery health tracking
    int m_designCapacityUah;     // charge_full_design in µAh (0 = unavailable)
    int m_learnedCapacityUah;    // latest charge_full in µAh
    int m_voltageNowUv;          // voltage_now in µV
    int m_currentNowUa;          // current_now in µA
    int m_temperatureDeci;       // temp in 0.1°C
    int m_cycleCount;            // cycle_count
    int m_chargeCounterUah = 0;  // charge_counter in µAh (0 = unavailable)

    // Exponential moving average for smoothing
    double m_emaCapacityUah;     // smoothed learned capacity
    int m_emaSampleCount;        // number of samples averaged
    QVector<qint64> m_healthTimestamps; // timestamps of health samples
    QVector<int> m_healthSamples;       // charge_full values (µAh) at those times
    static const int MAX_HEALTH_SAMPLES = 200; // ~400 days of 2/day samples
    static const int INTERACTION_RECORD_DEBOUNCE_MS = 5000;

    // Software coulomb counting fallback (active when charge_full unavailable)
    double m_coulombAccUah;      // accumulated discharge in µAh (positive = discharged)
    int m_coulombStartSoc;       // SoC% when accumulation started
    qint64 m_coulombLastMs;      // timestamp (ms) of last accumulation step
    int m_coulombEstimateCount;  // how many fallback estimates produced

    // Charge limit (battery protection)
    void enforceChargeLimit();
    void adoptStaleInputSuspend();
    void loadSettings();
    void saveSettings();
    bool writeInputSuspend(bool suspend);
    QString m_inputSuspendPath;  // sysfs path for input_suspend (empty = unavailable)
    bool m_chargeLimitEnabled;
    int m_chargeLimitPercent;    // 0-100, default 90
    bool m_chargingSuspended;    // true when we've written input_suspend=1
    bool m_heldAtLimit = false;
    static const int CHARGE_LIMIT_HYSTERESIS = 2; // resume charging at (limit - 2)%

    // USB wakeup control — disable USB wakelock when cable unplugged
    void setUsbWakeup(bool enabled);
    QTimer *m_usbUnplugTimer;
    bool m_usbWakeupDisabled;
    static constexpr const char *USB_WAKEUP_PATH = "/sys/devices/platform/soc/78d9000.usb/power/wakeup";

    // Screen state for adaptive polling
    bool m_screenOn;
};

#endif // BATTERYMONITOR_H
