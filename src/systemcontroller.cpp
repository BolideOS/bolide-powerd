#include "systemcontroller.h"
#include <QDBusConnection>
#include <QDBusError>
#include <QDebug>
#include <QFile>
#include <QDir>

// systemd D-Bus constants
static const char *SYSTEMD_SERVICE = "org.freedesktop.systemd1";
static const char *SYSTEMD_PATH = "/org/freedesktop/systemd1";
static const char *SYSTEMD_MANAGER_INTERFACE = "org.freedesktop.systemd1.Manager";

SystemController::SystemController(QObject *parent)
    : QObject(parent)
    , m_systemd(nullptr)
    , m_sysRoot(QStringLiteral("/sys"))
    , m_systemdAvailable(false)
    , m_radiosEnabled(false)
    , m_preBoostGovernor(CpuGovernor::Auto)
    , m_preBoostCores(0)
    , m_boosting(false)
{
    // Screen boost timer — restore CPU settings after boost period
    m_boostTimer.setSingleShot(true);
    m_boostTimer.setInterval(SCREEN_BOOST_DURATION_MS);
    m_boostTimer.setTimerType(Qt::CoarseTimer);
    connect(&m_boostTimer, &QTimer::timeout, this, [this]() {
        if (m_boosting) {
            m_boosting = false;
            // Restore the profile's intent, which may have changed (or a
            // hotplug write may have failed) while boosted.
            if (m_cpuRequested) {
                m_preBoostGovernor = m_requestedCpuConfig.governor;
                m_preBoostCores = m_requestedCpuConfig.max_cores;
            }
            qDebug() << "SystemController: Screen boost ended, restoring governor"
                     << cpuGovernorToString(m_preBoostGovernor);
            const bool governorRestored = setCpuGovernor(m_preBoostGovernor);
            const bool coresRestored = setCpuMaxCores(m_preBoostCores);
            restoreBoostBandwidth();
            if (!governorRestored || !coresRestored)
                scheduleCpuRetry();
        }
    });
    m_cpuRetryTimer.setSingleShot(true);
    m_cpuRetryTimer.setTimerType(Qt::CoarseTimer);
    connect(&m_cpuRetryTimer, &QTimer::timeout, this, [this]() {
        if (!m_cpuRequested)
            return;
        if (m_boosting) {
            // The boost restore re-applies the policy when it ends.
            m_cpuRetryTimer.start(SCREEN_BOOST_DURATION_MS);
            return;
        }
        qInfo() << "SystemController: retrying CPU policy, attempt"
                << m_cpuRetryAttempt;
        if (applyCpuPolicy(m_requestedCpuConfig))
            qInfo() << "SystemController: CPU policy recovered";
    });
    // Initialize system systemd D-Bus interface
    m_systemd = new QDBusInterface(
        SYSTEMD_SERVICE,
        SYSTEMD_PATH,
        SYSTEMD_MANAGER_INTERFACE,
        QDBusConnection::systemBus(),
        this
    );

    if (m_systemd->isValid()) {
        m_systemdAvailable = true;
        qDebug() << "SystemController: systemd interface available";
    } else {
        qWarning() << "SystemController: systemd not available:" << m_systemd->lastError().message();
        qWarning() << "SystemController: Service control features will be unavailable";
    }

    // Initialize current config to defaults
    m_currentConfig.background_sync = BackgroundSyncMode::Auto;
    m_currentConfig.always_on_display = false;
    m_currentConfig.tilt_to_wake = true;
}

SystemController::~SystemController()
{
    // QObject parent will clean up interfaces
}

bool SystemController::applyConfig(const SystemConfig &config)
{
    qDebug() << "SystemController: Applying system config";
    
    bool success = true;

    // Apply background sync setting
    if (config.background_sync != m_currentConfig.background_sync) {
        if (!setBackgroundSync(config.background_sync)) {
            qWarning() << "SystemController: Failed to set background sync mode";
            success = false;
        }
    }

    if (success) {
        m_currentConfig.background_sync = config.background_sync;
        emit configApplied(m_currentConfig);
        qDebug() << "SystemController: Config applied successfully";
    }

    return success;
}

SystemConfig SystemController::currentConfig() const
{
    return m_currentConfig;
}

bool SystemController::setBackgroundSync(BackgroundSyncMode mode)
{
    qDebug() << "SystemController: Setting background sync to" << bgSyncModeToString(mode);
    // The sync transport owns its own bounded radio window. btsyncd is not a
    // direct service-toggle target anymore.
    m_currentConfig.background_sync = mode;
    return true;
}

bool SystemController::isSystemdAvailable() const
{
    return m_systemdAvailable;
}

void SystemController::updateBackgroundSyncServices(BackgroundSyncMode mode, bool radiosEnabled)
{
    Q_UNUSED(mode);
    m_radiosEnabled = radiosEnabled;
}

// ─── Display state handling ─────────────────────────────────────────────────

void SystemController::onDisplayStateChanged(const QString &state)
{
    if (state == QLatin1String("on")) {
        triggerScreenBoost();
        // Retries are bounded; a wake re-arms them if the policy is still
        // unverified. Deferred, so the wake path pays nothing.
        if (m_cpuRequested && !m_boosting && !m_cpuRetryTimer.isActive()
            && m_currentCpuConfig.max_cores == kCpuCoresUnknown) {
            m_cpuRetryAttempt = 0;
            scheduleCpuRetry();
        }
    }
}

// ─── Sysfs helpers ──────────────────────────────────────────────────────────

bool SystemController::writeSysfs(const QString &path, const QString &value)
{
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Text)) {
        qWarning() << "SystemController: Failed to open" << path << "for writing";
        return false;
    }
    qint64 written = f.write(value.toUtf8());
    bool ok = f.flush();
    if (written != value.toUtf8().size() || !ok ||
        f.error() != QFile::NoError) {
        qWarning() << "SystemController: Failed to write" << value << "to" << path
                   << "error:" << f.errorString();
        f.close();
        return false;
    }
    f.close();
    return true;
}

QString SystemController::readSysfs(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) {
        return QString();
    }
    return QString::fromUtf8(f.readAll()).trimmed();
}

// ─── CPU Governor control ───────────────────────────────────────────────────

QString SystemController::detectBestGovernor()
{
    QString avail = readSysfs(m_sysRoot + QStringLiteral("/devices/system/cpu/cpu0/cpufreq/scaling_available_governors"));
    if (avail.isEmpty()) return QStringLiteral("schedutil");

    // Prefer schedutil > ondemand > conservative > powersave
    for (const auto &gov : {QStringLiteral("schedutil"), QStringLiteral("ondemand"),
                            QStringLiteral("conservative"), QStringLiteral("powersave")}) {
        if (avail.contains(gov)) return gov;
    }
    return QStringLiteral("schedutil");
}

bool SystemController::setCpuGovernor(CpuGovernor governor)
{
    QString govStr;
    switch (governor) {
    case CpuGovernor::Performance: govStr = QStringLiteral("performance"); break;
    case CpuGovernor::Schedutil:   govStr = QStringLiteral("schedutil"); break;
    case CpuGovernor::Ondemand:    govStr = QStringLiteral("ondemand"); break;
    case CpuGovernor::Powersave:   govStr = QStringLiteral("powersave"); break;
    case CpuGovernor::Auto:        govStr = detectBestGovernor(); break;
    }
    
    // Validate that requested governor is actually available on this hardware
    QString avail = readSysfs(m_sysRoot + QStringLiteral("/devices/system/cpu/cpu0/cpufreq/scaling_available_governors"));
    if (!avail.isEmpty() && !avail.contains(govStr)) {
        QString fallback = detectBestGovernor();
        qWarning() << "SystemController: Governor" << govStr << "not available (have:" << avail.trimmed()
                   << "), falling back to" << fallback;
        govStr = fallback;
    }

    qDebug() << "SystemController: Setting CPU governor to" << govStr;

    bool success = true;
    QDir cpuDir(m_sysRoot + QStringLiteral("/devices/system/cpu/"));
    const auto entries = cpuDir.entryList({QStringLiteral("cpu[0-9]*")}, QDir::Dirs);
    for (const QString &cpu : entries) {
        QString path = (m_sysRoot + QStringLiteral("/devices/system/cpu/%1/cpufreq/scaling_governor")).arg(cpu);
        if (QFile::exists(path)) {
            if (!writeSysfs(path, govStr)) {
                qWarning() << "SystemController: Failed to set governor for" << cpu;
                success = false;
            }
        }
    }

    if (success) {
        m_currentCpuConfig.governor = governor;
    }
    return success;
}

bool SystemController::writeVerifiedSysfs(const QString &path, const QString &value)
{
    if (!writeSysfs(path, value)) {
        return false;
    }
    const QString actual = readSysfs(path);
    if (actual != value) {
        qWarning() << "SystemController: Readback mismatch for" << path
                   << "wrote" << value << "read" << actual;
        return false;
    }
    return true;
}

bool SystemController::setCpuMaxCores(int maxCores)
{
    // 0 = auto (core_ctl manages hotplug), 1-4 = force exactly N cores
    qDebug() << "SystemController: Setting max cores to" << maxCores
             << (maxCores == 0 ? "(core_ctl auto)" : "(manual)");

    bool success = true;
    bool wrote = false;
    const QString cpuBase = m_sysRoot + QStringLiteral("/devices/system/cpu/");
    const QString coreCtlBase = cpuBase + QStringLiteral("cpu0/core_ctl/");
    const bool hasCoreCtl = QFile::exists(coreCtlBase + QStringLiteral("enable"));
    QDir cpuDir(cpuBase);
    const auto entries = cpuDir.entryList({QStringLiteral("cpu[0-9]*")}, QDir::Dirs | QDir::NoDotAndDotDot);

    if (maxCores == 0 && hasCoreCtl) {
        // Verify online state before re-enabling autonomous hotplug.
        if (!writeVerifiedSysfs(coreCtlBase + QStringLiteral("enable"),
                                QStringLiteral("0"))) {
            m_currentCpuConfig.max_cores = kCpuCoresUnknown;
            emit systemError(QStringLiteral("cpu"),
                             QStringLiteral("Cannot disable core_ctl for setup"));
            return false;
        }
        // Bring all cores online so core_ctl can manage them.
        for (const QString &cpuName : entries) {
            const QString onlinePath = cpuBase + cpuName + QStringLiteral("/online");
            if (!QFile::exists(onlinePath)) continue;
            wrote = true;
            if (!writeVerifiedSysfs(onlinePath, QStringLiteral("1"))) {
                qWarning() << "SystemController: Failed to set" << cpuName << "online=1";
                success = false;
            }
        }

        const QPair<QString, QString> required[] = {
            {QStringLiteral("min_cpus"), QStringLiteral("1")},
            {QStringLiteral("max_cpus"), QStringLiteral("4")},
            {QStringLiteral("enable"), QStringLiteral("1")},
        };
        // Thresholds are tuning only; failures are logged but not fatal.
        writeSysfs(coreCtlBase + QStringLiteral("busy_up_thres"), QStringLiteral("60 60 60 60"));
        writeSysfs(coreCtlBase + QStringLiteral("busy_down_thres"), QStringLiteral("25 25 25 25"));
        writeSysfs(coreCtlBase + QStringLiteral("offline_delay_ms"), QStringLiteral("100"));
        for (const auto &item : required) {
            wrote = true;
            if (!writeVerifiedSysfs(coreCtlBase + item.first, item.second)) {
                qWarning() << "SystemController: Failed to set core_ctl" << item.first;
                success = false;
            }
        }
    } else {
        // Manual mode: disable core_ctl and force exactly N cores.
        if (hasCoreCtl) {
            wrote = true;
            if (!writeVerifiedSysfs(coreCtlBase + QStringLiteral("enable"), QStringLiteral("0"))) {
                qWarning() << "SystemController: Failed to disable core_ctl";
                m_currentCpuConfig.max_cores = kCpuCoresUnknown;
                emit systemError(QStringLiteral("cpu"),
                                 QStringLiteral("Cannot disable core_ctl"));
                return false;
            }
        }

        for (const QString &cpuName : entries) {
            const QString onlinePath = cpuBase + cpuName + QStringLiteral("/online");
            if (!QFile::exists(onlinePath)) continue;

            const int cpuNum = cpuName.midRef(3).toInt();
            if (cpuNum == 0) continue;

            const bool shouldBeOnline = (maxCores <= 0) || (cpuNum < maxCores);
            const QString value = shouldBeOnline ? QStringLiteral("1") : QStringLiteral("0");
            wrote = true;
            if (!writeVerifiedSysfs(onlinePath, value)) {
                qWarning() << "SystemController: Failed to set" << cpuName << "online=" << value;
                success = false;
            }
        }
    }

    if (success) {
        m_currentCpuConfig.max_cores = maxCores;
    } else if (wrote) {
        // Hardware may be partially changed; force the next apply to retry.
        m_currentCpuConfig.max_cores = kCpuCoresUnknown;
        emit systemError(QStringLiteral("cpu"),
                         QStringLiteral("CPU policy write or readback failed"));
    }
    return success;
}

bool SystemController::applyCpuConfig(const CpuConfig &config)
{
    m_requestedCpuConfig = config;
    m_cpuRequested = true;
    m_cpuRetryAttempt = 0;
    m_cpuRetryTimer.stop();
    return applyCpuPolicy(config);
}

void SystemController::scheduleCpuRetry()
{
    static constexpr int kDelaysMs[] = {250, 500, 1000, 2000, 5000, 10000, 30000};
    static constexpr int kAttempts = int(sizeof(kDelaysMs) / sizeof(kDelaysMs[0]));
    if (!m_cpuRequested)
        return;
    if (m_cpuRetryAttempt >= kAttempts) {
        qWarning() << "SystemController: CPU policy still unverified, giving up until the next wake";
        return;
    }
    m_cpuRetryTimer.start(kDelaysMs[m_cpuRetryAttempt++]);
}

bool SystemController::applyCpuPolicy(const CpuConfig &config)
{
    qDebug() << "SystemController: Applying CPU config: governor="
             << cpuGovernorToString(config.governor)
             << "max_cores=" << config.max_cores
             << "screen_boost=" << config.screen_boost;

    bool success = true;

    if (config.governor != m_currentCpuConfig.governor || config.governor == CpuGovernor::Auto) {
        if (!setCpuGovernor(config.governor)) {
            success = false;
        }
    }

    if (config.max_cores != m_currentCpuConfig.max_cores || config.max_cores == 0) {
        if (!setCpuMaxCores(config.max_cores)) {
            success = false;
        }
    }

    m_currentCpuConfig.screen_boost = config.screen_boost;

    if (success) {
        m_cpuRetryAttempt = 0;
        m_cpuRetryTimer.stop();
        emit cpuConfigApplied(config);
    } else {
        scheduleCpuRetry();
    }
    return success;
}

void SystemController::triggerScreenBoost()
{
    if (!m_currentCpuConfig.screen_boost) return;
    requestInteractionBoost(SCREEN_BOOST_DURATION_MS);
}

bool SystemController::requestInteractionBoost(int durationMs)
{
    const int boundedDuration = qBound(500, durationMs, 10000);
    qDebug() << "SystemController: Screen boost triggered";
    const bool unverified = m_currentCpuConfig.max_cores == kCpuCoresUnknown;
    // A failed hotplug write must not disable the boost for the rest of the
    // boot: the boost brings every core online, and the restore below goes
    // back to what the profile asked for.
    if (!m_boosting && unverified && !m_cpuRequested) {
        emit systemError(QStringLiteral("cpu"),
                         QStringLiteral("Cannot boost an unverified CPU policy"));
        return false;
    }
    const bool firstBoost = !m_boosting;
    if (firstBoost) {
        m_boosting = true;
        m_preBoostGovernor = m_cpuRequested ? m_requestedCpuConfig.governor
                                            : m_currentCpuConfig.governor;
        m_preBoostCores = m_cpuRequested ? m_requestedCpuConfig.max_cores
                                         : m_currentCpuConfig.max_cores;
        m_cpuRetryTimer.stop();
    }

    const bool governorApplied =
        setCpuGovernor(CpuGovernor::Performance);
    const bool coresApplied = setCpuMaxCores(4);
    raiseBoostBandwidth(firstBoost);
    m_boostTimer.start(boundedDuration);
    return governorApplied && coresApplied;
}

void SystemController::raiseBoostBandwidth(bool remember)
{
    // Cold app start is memory-bound; the idle bandwidth floor costs ~300 ms
    const QString base = m_sysRoot + QStringLiteral("/class/devfreq/");
    const auto devices = QDir(base).entryList({QStringLiteral("*cpubw*")},
                                              QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QString &device : devices) {
        const QString gov = base + device + QStringLiteral("/governor");
        const QString current = readSysfs(gov);
        if (current.isEmpty() ||
            !readSysfs(base + device + QStringLiteral("/available_governors"))
                 .split(QLatin1Char(' ')).contains(QStringLiteral("performance"))) {
            continue;
        }
        if (remember && current != QLatin1String("performance")) {
            m_preBoostBandwidth.insert(gov, current);
        }
        if (current != QLatin1String("performance")) {
            writeSysfs(gov, QStringLiteral("performance"));
        }
    }
}

void SystemController::restoreBoostBandwidth()
{
    for (auto it = m_preBoostBandwidth.cbegin(); it != m_preBoostBandwidth.cend(); ++it) {
        writeSysfs(it.key(), it.value());
    }
    m_preBoostBandwidth.clear();
}

// ─── Audio module control ───────────────────────────────────────────────────

bool SystemController::setAudioModules(bool enabled)
{
    Q_UNUSED(enabled);
    qWarning() << "SystemController: audio modules are owned by"
               << "bolide-subsystem@audio.service";
    return false;
}

// ─── Process config ─────────────────────────────────────────────────────────

bool SystemController::applyProcessConfig(const ProcessConfig &config)
{
    qDebug() << "SystemController: Adopting process intent after subsystem"
             << "transaction";
    m_currentProcessConfig = config;
    emit processConfigApplied(config);
    return true;
}
