#include "bandcontroller.h"

#include "kernelwakelock.h"
#include "statefile.h"

#include <QDBusArgument>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSocketNotifier>
#include <QTime>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <linux/capability.h>
#include <memory>
#include <sys/epoll.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

namespace {

// The longest time one BAND may last.
const qint64 kMaxBandS = 25200;
// E is never nearer than this: the helper and the RTC alarm need time.
const qint64 kMinBandS = 240;
// The helper checks kMinBandS against its own clock some seconds after the
// request, so a manual wake at the floor needs this much slack.
const qint64 kLaunchMarginS = 60;
// A user alarm closer than this is not planned around: the watch stays up.
const qint64 kAlarmRefuseS = 360;
// The RTC wake comes this long before a user alarm.
const qint64 kAlarmMarginS = 120;
// Under this the exit costs more than the BAND saves.
const qint64 kMinWindowS = 45 * 60;
const qint64 kRetryBackoffS = 30 * 60;
const qint64 kDefaultManualS = 600;
// An RTC wake inside the window was a user alarm or the BAND cap: once it is
// handled, go back after this much quiet rather than the bedtime wait.
const int kAfterRtcWakeIdleS = 120;
// The watch boots from the RTC alarm this long before E at the latest.
const qint64 kRtcSlackS = 180;
const qint64 kRequestTtlS = 60;
// An "idle" entry is dropped if the panel is not off within this.
const qint64 kIdleEntryTtlS = 10;
// Held (timed, so it needs no release) from the launch until the helper runs.
const QByteArray kLaunchWakeLockName = QByteArrayLiteral("bolide-band-enter-launch");
const int kLaunchWakeLockMs = 90 * 1000;
const qint64 kExitLogTailBytes = 64 * 1024;

const QString kUnitName = QStringLiteral("bolide-band-enter.service");
const QString kTimedService = QStringLiteral("com.nokia.time");
const QString kTimedPath = QStringLiteral("/com/nokia/time");

const QString kCauseRtc = QStringLiteral("rtc");
const QString kCauseKey = QStringLiteral("key");
const QString kCauseCharger = QStringLiteral("charger");
const QString kUnknown = QStringLiteral("unknown");

QString systemError(const char *what, int error)
{
    return QStringLiteral("%1: %2").arg(QLatin1String(what),
        QString::fromLocal8Bit(std::strerror(error)));
}

bool canBlockSuspend()
{
    __user_cap_header_struct header{};
    header.version = _LINUX_CAPABILITY_VERSION_3;
    __user_cap_data_struct capabilities[2]{};
    if (::syscall(SYS_capget, &header, capabilities) != 0)
        return false;
    return capabilities[CAP_BLOCK_SUSPEND / 32].effective &
           (1U << (CAP_BLOCK_SUSPEND % 32));
}

qint64 defaultBootMs()
{
    timespec now{};
    if (::clock_gettime(CLOCK_BOOTTIME, &now) != 0)
        return 0;
    return static_cast<qint64>(now.tv_sec) * 1000 + now.tv_nsec / 1000000;
}

// Seconds since the epoch of the day this build was made: a clock earlier
// than that has not been set.
qint64 defaultMinValidEpoch()
{
#ifdef POWERD_BUILD_EPOCH
    return static_cast<qint64>(POWERD_BUILD_EPOCH);
#else
    return 1767225600; // 2026-01-01
#endif
}

qint64 localMs(const QDate &date, int minute)
{
    const QTime time(minute / 60, minute % 60);
    QDateTime at(date, time);
    // A time inside the skipped hour of a clock change counts an hour later.
    if (!at.isValid())
        at = QDateTime(date, time.addSecs(3600));
    return at.isValid() ? at.toMSecsSinceEpoch() : -1;
}

bool intValue(const QJsonValue &value, int *out)
{
    if (!value.isDouble())
        return false;
    const double number = value.toDouble();
    if (number != std::floor(number) || number < -1e9 || number > 1e9)
        return false;
    *out = static_cast<int>(number);
    return true;
}

bool inMinuteRange(int minute)
{
    return minute >= 0 && minute < 24 * 60;
}

bool inBatteryRange(int percent)
{
    return percent >= 5 && percent <= 90;
}

bool executableFile(const QString &path)
{
    const QFileInfo info(path);
    return info.isFile() && info.isExecutable();
}

} // namespace

// ── TimerFdAlarm ──────────────────────────────────────────────────────────

TimerFdAlarm::TimerFdAlarm(QObject *parent)
    : BandTimer(parent)
{
}

TimerFdAlarm::~TimerFdAlarm()
{
    close();
}

bool TimerFdAlarm::open()
{
    if (m_timerFd >= 0)
        return true;

    m_wakesFromSuspend = false;
    m_timerFd = ::timerfd_create(CLOCK_REALTIME_ALARM,
                                 TFD_CLOEXEC | TFD_NONBLOCK);
    if (m_timerFd >= 0) {
        m_wakesFromSuspend = true;
    } else {
        qWarning() << "BAND: no suspend-waking alarm,"
                   << systemError("timerfd_create", errno);
        m_timerFd = ::timerfd_create(CLOCK_REALTIME,
                                     TFD_CLOEXEC | TFD_NONBLOCK);
    }
    if (m_timerFd < 0) {
        qWarning() << "BAND: timer unavailable,"
                   << systemError("timerfd_create", errno);
        return false;
    }

    epoll_event event{};
    event.events = EPOLLIN;
    event.data.fd = m_timerFd;
    // EPOLLWAKEUP keeps the system awake from the alarm until it has been
    // handled, so suspend cannot slip in before the entry is tried.
    if (m_wakesFromSuspend && canBlockSuspend())
        event.events |= EPOLLWAKEUP;
    m_epollFd = ::epoll_create1(EPOLL_CLOEXEC);
    if (m_epollFd < 0 ||
        ::epoll_ctl(m_epollFd, EPOLL_CTL_ADD, m_timerFd, &event) != 0) {
        qWarning() << "BAND: timer unavailable," << systemError("epoll", errno);
        close();
        return false;
    }
    m_notifier = new QSocketNotifier(m_epollFd, QSocketNotifier::Read, this);
    connect(m_notifier, &QSocketNotifier::activated,
            this, &TimerFdAlarm::onTimerEvents);
    return true;
}

void TimerFdAlarm::close()
{
    if (m_notifier) {
        m_notifier->setEnabled(false);
        m_notifier->deleteLater();
        m_notifier = nullptr;
    }
    if (m_epollFd >= 0) {
        ::close(m_epollFd);
        m_epollFd = -1;
    }
    if (m_timerFd >= 0) {
        ::close(m_timerFd);
        m_timerFd = -1;
    }
    m_wakesFromSuspend = false;
}

void TimerFdAlarm::arm(qint64 wallMs)
{
    if (m_armed && m_timerFd >= 0 && m_atMs == wallMs)
        return;
    if (!open()) {
        m_armed = false;
        return;
    }
    itimerspec timer{};
    timer.it_value.tv_sec = wallMs / 1000;
    timer.it_value.tv_nsec = (wallMs % 1000) * 1000000;
    // Cancel-on-set tells us when the clock is set, as the phone does after
    // a connection, so the due time can be worked out again.
    // A clock set that this descriptor has not reported yet makes the call
    // fail once with ECANCELED. The due time was just worked out from the
    // current clock, so ask again.
    int result;
    int attempts = 0;
    do {
        result = ::timerfd_settime(
            m_timerFd, TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET, &timer,
            nullptr);
    } while (result != 0 && errno == ECANCELED && ++attempts < 3);
    if (result != 0) {
        qWarning() << "BAND: cannot arm the alarm,"
                   << systemError("timerfd_settime", errno);
        close();
        m_armed = false;
        return;
    }
    m_armed = true;
    m_atMs = wallMs;
}

void TimerFdAlarm::disarm()
{
    m_armed = false;
    close();
}

void TimerFdAlarm::onTimerEvents()
{
    // The system stays awake from the moment epoll_wait reports the alarm
    // until the next call, so handle it between two calls and finish with
    // one that finds nothing.
    while (m_epollFd >= 0) {
        epoll_event event{};
        int ready;
        do {
            ready = ::epoll_wait(m_epollFd, &event, 1, 0);
        } while (ready < 0 && errno == EINTR);
        if (ready <= 0)
            break;

        std::uint64_t expirations = 0;
        ssize_t bytes;
        do {
            bytes = ::read(m_timerFd, &expirations, sizeof(expirations));
        } while (bytes < 0 && errno == EINTR);
        if (bytes < 0 && errno == ECANCELED) {
            m_armed = false;
            emit fired(true);
            continue;
        }
        if (bytes != static_cast<ssize_t>(sizeof(expirations)))
            break;
        m_armed = false;
        emit fired(false);
    }
    // Hold no descriptor when the handler left nothing scheduled.
    if (!m_armed)
        close();
}

// ── TimedAlarmWatcher ─────────────────────────────────────────────────────

TimedAlarmWatcher::TimedAlarmWatcher(const QDBusConnection &bus,
                                     QObject *parent)
    : QObject(parent)
    , m_bus(bus)
    , m_serviceWatcher(kTimedService, bus,
                       QDBusServiceWatcher::WatchForRegistration |
                           QDBusServiceWatcher::WatchForUnregistration,
                       this)
{
    connect(&m_serviceWatcher, &QDBusServiceWatcher::serviceRegistered,
            this, &TimedAlarmWatcher::refresh);
    connect(&m_serviceWatcher, &QDBusServiceWatcher::serviceUnregistered,
            this, &TimedAlarmWatcher::onServiceUnregistered);
}

void TimedAlarmWatcher::start()
{
    // Both signals only say that something changed: the times are read
    // again each time.
    m_bus.connect(kTimedService, kTimedPath, kTimedService,
                  QStringLiteral("alarm_triggers_changed"),
                  this, SLOT(refresh()));
    m_bus.connect(kTimedService, kTimedPath, kTimedService,
                  QStringLiteral("alarm_present_changed"),
                  this, SLOT(refresh()));
    refresh();
}

void TimedAlarmWatcher::onServiceUnregistered()
{
    if (m_known || !m_triggers.isEmpty()) {
        m_known = false;
        m_triggers.clear();
        emit changed();
    }
}

void TimedAlarmWatcher::refresh()
{
    if (m_pending) {
        m_dirty = true;
        return;
    }
    m_pending = true;
    const QDBusMessage call = QDBusMessage::createMethodCall(
        kTimedService, kTimedPath, kTimedService,
        QStringLiteral("get_alarm_triggers"));
    auto *watcher =
        new QDBusPendingCallWatcher(m_bus.asyncCall(call), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this](QDBusPendingCallWatcher *replyWatcher) {
        m_pending = false;
        parseReply(replyWatcher->reply());
        replyWatcher->deleteLater();
        if (m_dirty) {
            m_dirty = false;
            refresh();
        }
    });
}

void TimedAlarmWatcher::parseReply(const QDBusMessage &reply)
{
    bool known = false;
    QList<qint64> triggers;
    const QList<QVariant> arguments = reply.arguments();
    if (reply.type() == QDBusMessage::ReplyMessage &&
        arguments.size() == 1 &&
        arguments.first().canConvert<QDBusArgument>()) {
        const QDBusArgument argument =
            arguments.first().value<QDBusArgument>();
        const QString signature = reply.signature();
        if (signature == QLatin1String("a{uu}")) {
            argument.beginMap();
            while (!argument.atEnd()) {
                uint cookie = 0;
                uint epoch = 0;
                argument.beginMapEntry();
                argument >> cookie >> epoch;
                argument.endMapEntry();
                triggers.append(epoch);
            }
            argument.endMap();
            known = true;
        } else if (signature == QLatin1String("a(uu)")) {
            argument.beginArray();
            while (!argument.atEnd()) {
                uint cookie = 0;
                uint epoch = 0;
                argument.beginStructure();
                argument >> cookie >> epoch;
                argument.endStructure();
                triggers.append(epoch);
            }
            argument.endArray();
            known = true;
        }
    }
    // Any other answer, or none, leaves the alarm times unknown.
    std::sort(triggers.begin(), triggers.end());
    if (known == m_known && triggers == m_triggers)
        return;
    m_known = known;
    m_triggers = triggers;
    emit changed();
}

BandAlarmInfo TimedAlarmWatcher::info(qint64 nowEpoch)
{
    BandAlarmInfo result;
    if (!m_known)
        return result;
    qint64 next = 0;
    bool stale = false;
    for (qint64 trigger : m_triggers) {
        if (trigger <= nowEpoch)
            stale = true;
        else if (next == 0 || trigger < next)
            next = trigger;
    }
    if (stale) {
        // A time that has passed is a ringing alarm or a missed change:
        // read the times again rather than trust the list.
        if (!m_pending)
            QTimer::singleShot(0, this, &TimedAlarmWatcher::refresh);
        return result;
    }
    result.known = true;
    result.nextEpoch = next;
    return result;
}

// ── BandController ────────────────────────────────────────────────────────

BandController::Paths BandController::Paths::underRoot(
    const QString &root, const QString &statePath)
{
    Paths paths;
    paths.statePath = statePath;
    paths.requestDir = root + paths.requestDir;
    paths.exitLog = root + paths.exitLog;
    paths.helper = root + paths.helper;
    paths.exitHook = root + paths.exitHook;
    paths.heartRateMarker = root + paths.heartRateMarker;
    for (QString &unit : paths.unitFiles)
        unit = root + unit;
    return paths;
}

BandController::BandController(const Paths &paths, QObject *parent)
    : QObject(parent)
    , m_paths(paths)
    , m_unitCheckTimer(this)
    , m_requestWatcher(this)
{
    m_wallMs = [] { return QDateTime::currentMSecsSinceEpoch(); };
    m_bootMs = defaultBootMs;
    m_minValidEpoch = defaultMinValidEpoch();
    m_probes.displayOn = [] { return true; };
    m_probes.leaseActive = [] { return true; };
    m_probes.chargerPresent = [] { return true; };
    m_probes.batteryPercent = [] { return -1; };
    m_probes.alarm = [](qint64) { return BandAlarmInfo(); };
    m_launcher = [] {
        // An idle AP can suspend before systemd has run the unit (seen on the
        // watch: the helper then ran 10 minutes late and found the request
        // expired). The helper takes its own lock once it runs.
        QString lockError;
        if (!KernelWakeLock::acquire(QStringLiteral("/sys/power"),
                                     kLaunchWakeLockName, kLaunchWakeLockMs,
                                     &lockError)) {
            qWarning() << "BAND: launch wake lock failed:" << lockError;
        }
        return QProcess::startDetached(
            QStringLiteral("/bin/systemctl"),
            {QStringLiteral("start"), QStringLiteral("--no-block"),
             kUnitName});
    };
    m_unitProbe = [this](std::function<void(const QString &)> done) {
        auto *process = new QProcess(this);
        auto finished = std::make_shared<bool>(false);
        auto report = [process, done, finished](const QString &state) {
            if (*finished)
                return;
            *finished = true;
            done(state);
            process->deleteLater();
        };
        connect(process,
                QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
                process, [process, report](int, QProcess::ExitStatus) {
            report(QString::fromUtf8(process->readAllStandardOutput())
                       .trimmed());
        });
        connect(process, &QProcess::errorOccurred, process,
                [report](QProcess::ProcessError) {
            report(QStringLiteral("unknown"));
        });
        process->start(QStringLiteral("/bin/systemctl"),
                       {QStringLiteral("is-active"), kUnitName});
    };
    m_timerFactory = [](QObject *parent) { return new TimerFdAlarm(parent); };

    m_unitCheckTimer.setSingleShot(true);
    m_unitCheckTimer.setTimerType(Qt::VeryCoarseTimer);
    connect(&m_unitCheckTimer, &QTimer::timeout,
            this, &BandController::onUnitCheck);
    connect(&m_requestWatcher, &QFileSystemWatcher::directoryChanged,
            this, &BandController::onRequestDirChanged);

    setTimerFactory(m_timerFactory);
}

BandController::~BandController() = default;

void BandController::setClock(std::function<qint64()> wallMs,
                              std::function<qint64()> bootMs)
{
    m_wallMs = std::move(wallMs);
    m_bootMs = std::move(bootMs);
}

void BandController::setTimerFactory(
    std::function<BandTimer *(QObject *)> factory)
{
    m_timerFactory = std::move(factory);
    delete m_windowTimer;
    delete m_entryTimer;
    m_windowTimer = m_timerFactory(this);
    m_entryTimer = m_timerFactory(this);
    connect(m_windowTimer, &BandTimer::fired,
            this, &BandController::onWindowTimer);
    connect(m_entryTimer, &BandTimer::fired,
            this, &BandController::onEntryTimer);
}

void BandController::setProbes(const Probes &probes)
{
    if (probes.displayOn)
        m_probes.displayOn = probes.displayOn;
    if (probes.leaseActive)
        m_probes.leaseActive = probes.leaseActive;
    if (probes.chargerPresent)
        m_probes.chargerPresent = probes.chargerPresent;
    if (probes.batteryPercent)
        m_probes.batteryPercent = probes.batteryPercent;
    if (probes.alarm)
        m_probes.alarm = probes.alarm;
}

void BandController::setLauncher(std::function<bool()> launcher)
{
    m_launcher = std::move(launcher);
}

void BandController::setUnitStateProbe(
    std::function<void(std::function<void(const QString &)>)> probe)
{
    m_unitProbe = std::move(probe);
}

QString BandController::stateName(State state)
{
    switch (state) {
    case State::Disabled: return QStringLiteral("disabled");
    case State::Armed: return QStringLiteral("armed");
    case State::WaitingIdle: return QStringLiteral("waiting_idle");
    case State::Entering: return QStringLiteral("entering");
    case State::Failed: return QStringLiteral("failed");
    case State::Suppressed: return QStringLiteral("suppressed");
    }
    return QStringLiteral("disabled");
}

QString BandController::requestPath() const
{
    return m_paths.requestDir + QStringLiteral("/request");
}

QString BandController::abortPath() const
{
    return m_paths.requestDir + QStringLiteral("/abort");
}

// ── Window maths ──────────────────────────────────────────────────────────

BandController::Window BandController::windowAt(
    int bedtimeMinute, int wakeMinute, qint64 nowMs)
{
    Window result;
    if (!inMinuteRange(bedtimeMinute) || !inMinuteRange(wakeMinute) ||
        bedtimeMinute == wakeMinute) {
        return result;
    }
    const QDate today = QDateTime::fromMSecsSinceEpoch(nowMs).date();
    // The window ends the next day when the wake time is not after bedtime.
    const int endDays = wakeMinute <= bedtimeMinute ? 1 : 0;
    for (int day = -1; day <= 1; ++day) {
        const QDate date = today.addDays(day);
        const qint64 start = localMs(date, bedtimeMinute);
        const qint64 end = localMs(date.addDays(endDays), wakeMinute);
        if (start < 0 || end <= start)
            continue;
        if (start <= nowMs && nowMs < end) {
            result.valid = true;
            result.startMs = start;
            result.endMs = end;
            return result;
        }
    }
    return result;
}

qint64 BandController::nextStartMs(int bedtimeMinute, int wakeMinute,
                                   qint64 nowMs)
{
    if (!inMinuteRange(bedtimeMinute) || !inMinuteRange(wakeMinute) ||
        bedtimeMinute == wakeMinute) {
        return -1;
    }
    const QDate today = QDateTime::fromMSecsSinceEpoch(nowMs).date();
    qint64 best = -1;
    // Yesterday through the day after tomorrow cover a clock change that
    // skips or repeats an hour.
    for (int day = -1; day <= 2; ++day) {
        const qint64 start = localMs(today.addDays(day), bedtimeMinute);
        if (start > nowMs && (best < 0 || start < best))
            best = start;
    }
    return best;
}

// ── Persistence ───────────────────────────────────────────────────────────

bool BandController::loadState()
{
    m_policy = m_defaultPolicy;
    m_last = Last();
    m_cancelledWindowStartMs = 0;

    QFile file(m_paths.statePath);
    if (!file.exists() || !file.open(QIODevice::ReadOnly))
        return false;
    QJsonParseError error;
    const QJsonDocument document =
        QJsonDocument::fromJson(file.readAll(), &error);
    if (error.error != QJsonParseError::NoError || !document.isObject()) {
        qWarning() << "BAND: ignoring unreadable" << m_paths.statePath;
        return false;
    }
    const QJsonObject object = document.object();
    int value = 0;
    if (object.value(QStringLiteral("enabled")).isBool())
        m_policy.enabled = object.value(QStringLiteral("enabled")).toBool();
    if (intValue(object.value(QStringLiteral("bedtime_minute")), &value) &&
        inMinuteRange(value)) {
        m_policy.bedtimeMinute = value;
    }
    if (intValue(object.value(QStringLiteral("wake_minute")), &value) &&
        inMinuteRange(value)) {
        m_policy.wakeMinute = value;
    }
    if (m_policy.bedtimeMinute == m_policy.wakeMinute) {
        m_policy.bedtimeMinute = m_defaultPolicy.bedtimeMinute;
        m_policy.wakeMinute = m_defaultPolicy.wakeMinute;
    }
    if (intValue(object.value(QStringLiteral("min_battery_percent")),
                 &value) && inBatteryRange(value)) {
        m_policy.minBatteryPercent = value;
    }
    if (object.value(QStringLiteral("heart_rate")).isBool()) {
        m_policy.heartRate =
            object.value(QStringLiteral("heart_rate")).toBool();
    }
    if (object.value(QStringLiteral("tilt_to_wake")).isBool()) {
        m_policy.tiltToWake =
            object.value(QStringLiteral("tilt_to_wake")).toBool();
    }
    if (intValue(object.value(QStringLiteral("idle_before_enter_s")),
                 &value) && value >= 0 && value <= 24 * 3600) {
        m_policy.idleBeforeEnterS = value;
    }
    const QJsonObject last =
        object.value(QStringLiteral("last_entry")).toObject();
    m_last.entryEpoch = static_cast<qint64>(
        last.value(QStringLiteral("entry_epoch")).toDouble());
    m_last.wakeEpoch = static_cast<qint64>(
        last.value(QStringLiteral("wake_epoch")).toDouble());
    const QString reason = last.value(QStringLiteral("reason")).toString();
    if (reason == QLatin1String("window") || reason == QLatin1String("manual"))
        m_last.reason = reason;
    m_cancelledWindowStartMs = static_cast<qint64>(
        object.value(QStringLiteral("cancelled_window_start_ms")).toDouble());
    return true;
}

bool BandController::saveState() const
{
    QJsonObject last;
    last.insert(QStringLiteral("entry_epoch"),
                static_cast<double>(m_last.entryEpoch));
    last.insert(QStringLiteral("wake_epoch"),
                static_cast<double>(m_last.wakeEpoch));
    last.insert(QStringLiteral("reason"), m_last.reason);

    QJsonObject object;
    object.insert(QStringLiteral("enabled"), m_policy.enabled);
    object.insert(QStringLiteral("bedtime_minute"), m_policy.bedtimeMinute);
    object.insert(QStringLiteral("wake_minute"), m_policy.wakeMinute);
    object.insert(QStringLiteral("min_battery_percent"),
                  m_policy.minBatteryPercent);
    object.insert(QStringLiteral("heart_rate"), m_policy.heartRate);
    object.insert(QStringLiteral("tilt_to_wake"), m_policy.tiltToWake);
    object.insert(QStringLiteral("idle_before_enter_s"),
                  m_policy.idleBeforeEnterS);
    object.insert(QStringLiteral("last_entry"), last);
    object.insert(QStringLiteral("cancelled_window_start_ms"),
                  static_cast<double>(m_cancelledWindowStartMs));

    QDir().mkpath(QFileInfo(m_paths.statePath).absolutePath());
    QSaveFile file(m_paths.statePath);
    if (!openStateFile(file)) {
        qWarning() << "BAND: cannot save" << m_paths.statePath
                   << file.errorString();
        return false;
    }
    file.write(QJsonDocument(object).toJson(QJsonDocument::Indented));
    if (!file.commit()) {
        qWarning() << "BAND: cannot save" << m_paths.statePath
                   << file.errorString();
        return false;
    }
    return true;
}

// ── What the last BAND did ────────────────────────────────────────────────

BandController::Verdict BandController::readVerdict()
{
    const QFileInfo info(m_paths.exitLog);
    const qint64 size = info.exists() ? info.size() : -1;
    const qint64 mtime =
        info.exists() ? info.lastModified().toMSecsSinceEpoch() : -1;
    if (size == m_exitLogSize && mtime == m_exitLogMtimeMs)
        return m_verdict;
    m_exitLogSize = size;
    m_exitLogMtimeMs = mtime;
    m_verdict = Verdict();

    QFile file(m_paths.exitLog);
    if (size < 0 || !file.open(QIODevice::ReadOnly))
        return m_verdict;
    if (size > kExitLogTailBytes)
        file.seek(size - kExitLogTailBytes);
    const QList<QByteArray> lines = file.readAll().split('\n');
    static const QRegularExpression causePattern(
        QStringLiteral("\\bcause=(rtc|key|charger)\\b"));
    // The exit hook writes "<epoch> <text>"; its last PASS or FAIL line is
    // its verdict.
    for (int i = lines.size() - 1; i >= 0; --i) {
        const QString line = QString::fromUtf8(lines.at(i)).trimmed();
        const int space = line.indexOf(QLatin1Char(' '));
        if (space <= 0)
            continue;
        bool ok = false;
        const qint64 epoch = line.left(space).toLongLong(&ok);
        const QString text = line.mid(space + 1).trimmed();
        const bool pass = text.startsWith(QLatin1String("PASS"));
        const bool fail = text.startsWith(QLatin1String("FAIL"));
        if (!ok || (!pass && !fail))
            continue;
        m_verdict.present = true;
        m_verdict.epoch = epoch;
        m_verdict.pass = pass;
        m_verdict.text = text;
        const QRegularExpressionMatch match = causePattern.match(text);
        if (match.hasMatch())
            m_verdict.cause = match.captured(1);
        break;
    }
    return m_verdict;
}

void BandController::deriveExit()
{
    m_last.exitCause = kUnknown;
    m_last.hook = kUnknown;
    m_last.detail = m_abortDetail;
    if (m_last.entryEpoch <= 0)
        return;

    const Verdict verdict = readVerdict();
    const bool verdictFresh =
        verdict.present && verdict.epoch >= m_last.entryEpoch;
    // The AP is off for the whole BAND, so a boot that began after the entry
    // is the end of it.
    const qint64 bootStartS = m_wallMs() / 1000 - m_bootMs() / 1000;
    if (!verdictFresh && bootStartS <= m_last.entryEpoch)
        return;

    if (verdictFresh) {
        m_last.hook = verdict.pass ? QStringLiteral("pass")
                                   : QStringLiteral("fail");
        if (!verdict.pass)
            m_last.detail = verdict.text;
    }
    if (verdictFresh && !verdict.cause.isEmpty()) {
        m_last.exitCause = verdict.cause;
        return;
    }
    // The hook does not say why the watch woke. The RTC alarm brings it up
    // at the planned time; an earlier boot was the key, or the charger.
    const qint64 bootedS = verdictFresh ? verdict.epoch : bootStartS;
    if (bootedS >= m_last.wakeEpoch - kRtcSlackS)
        m_last.exitCause = kCauseRtc;
    else if (m_chargerAtStart || m_probes.chargerPresent())
        m_last.exitCause = kCauseCharger;
    else
        m_last.exitCause = kCauseKey;
}

bool BandController::suppressedIn(const Window &window)
{
    if (!window.valid)
        return false;
    if (m_cancelledWindowStartMs == window.startMs)
        return true;
    deriveExit();
    if (m_last.exitCause != kCauseKey && m_last.exitCause != kCauseCharger)
        return false;
    const qint64 entryMs = m_last.entryEpoch * 1000;
    return entryMs >= window.startMs && entryMs < window.endMs;
}

// ── Vetoes and the wake epoch ─────────────────────────────────────────────

bool BandController::helperPresent() const
{
    bool unit = false;
    for (const QString &path : m_paths.unitFiles)
        unit = unit || QFileInfo::exists(path);
    return unit && executableFile(m_paths.helper);
}

bool BandController::hookPresent() const
{
    return executableFile(m_paths.exitHook);
}

bool BandController::available() const
{
    return helperPresent() && hookPresent();
}

bool BandController::heartRateSupported() const
{
    return QFileInfo(m_paths.heartRateMarker).isFile();
}

bool BandController::isQuiet() const
{
    return !m_probes.displayOn() && !m_probes.chargerPresent() &&
           !m_probes.leaseActive();
}

void BandController::updateQuiet(bool reset)
{
    if (!isQuiet())
        m_quietSinceBootMs = -1;
    else if (reset || m_quietSinceBootMs < 0)
        m_quietSinceBootMs = m_bootMs();
}

qint64 BandController::wakeEpochFor(
    EntryKind kind, qint64 atMs, qint64 manualDeltaS, const Window &window,
    const BandAlarmInfo &alarm) const
{
    const qint64 atS = atMs / 1000;
    qint64 wake = atS + (kind == EntryKind::Manual ? manualDeltaS : kMaxBandS);
    if (kind == EntryKind::Window && window.valid)
        wake = std::min(wake, window.endMs / 1000);
    if (alarm.known && alarm.nextEpoch > atS)
        wake = std::min(wake, alarm.nextEpoch - kAlarmMarginS);
    const qint64 floorS =
        kMinBandS + (kind == EntryKind::Manual ? kLaunchMarginS : 0);
    return std::max(wake, atS + floorS);
}

BandController::Evaluation BandController::evaluate(
    EntryKind kind, qint64 nowMs, qint64 manualDeltaS)
{
    Evaluation result;
    const qint64 nowS = nowMs / 1000;
    Window window;
    if (kind == EntryKind::Window) {
        window = windowAt(m_policy.bedtimeMinute, m_policy.wakeMinute, nowMs);
        if (!window.valid)
            kind = EntryKind::Status;
    }

    if (m_probes.chargerPresent())
        result.vetoes << QStringLiteral("charger");
    if (m_probes.displayOn())
        result.vetoes << QStringLiteral("display_on");
    if (m_probes.leaseActive())
        result.vetoes << QStringLiteral("lease");
    const BandAlarmInfo alarm = m_probes.alarm(nowS);
    if (!alarm.known ||
        (alarm.nextEpoch > nowS && alarm.nextEpoch - nowS < kAlarmRefuseS)) {
        result.vetoes << QStringLiteral("alarm_soon");
    }
    if (nowS < m_minValidEpoch)
        result.vetoes << QStringLiteral("rtc_invalid");
    const int percent = m_probes.batteryPercent();
    if (percent < 0 || percent < m_policy.minBatteryPercent)
        result.vetoes << QStringLiteral("battery_low");
    if (!helperPresent())
        result.vetoes << QStringLiteral("helper_missing");
    if (kind != EntryKind::Status) {
        result.wakeEpoch =
            wakeEpochFor(kind, nowMs, manualDeltaS, window, alarm);
    }
    if (kind == EntryKind::Window && result.wakeEpoch - nowS < kMinWindowS)
        result.vetoes << QStringLiteral("window_too_short");
    if (!hookPresent())
        result.vetoes << QStringLiteral("exit_hook_missing");
    if (kind == EntryKind::Window && suppressedIn(window))
        result.vetoes << QStringLiteral("suppressed");
    return result;
}

// ── Policy ────────────────────────────────────────────────────────────────

bool BandController::setSchedule(const QString &json)
{
    QJsonParseError error;
    const QJsonDocument document =
        QJsonDocument::fromJson(json.toUtf8(), &error);
    if (error.error != QJsonParseError::NoError || !document.isObject())
        return false;

    Policy next = m_policy;
    const QJsonObject object = document.object();
    for (auto it = object.constBegin(); it != object.constEnd(); ++it) {
        const QString key = it.key();
        int value = 0;
        if (key == QLatin1String("enabled")) {
            if (!it.value().isBool())
                return false;
            next.enabled = it.value().toBool();
        } else if (key == QLatin1String("bedtime_minute")) {
            if (!intValue(it.value(), &value) || !inMinuteRange(value))
                return false;
            next.bedtimeMinute = value;
        } else if (key == QLatin1String("wake_minute")) {
            if (!intValue(it.value(), &value) || !inMinuteRange(value))
                return false;
            next.wakeMinute = value;
        } else if (key == QLatin1String("min_battery_percent")) {
            if (!intValue(it.value(), &value) || !inBatteryRange(value))
                return false;
            next.minBatteryPercent = value;
        } else if (key == QLatin1String("heart_rate")) {
            if (!it.value().isBool())
                return false;
            next.heartRate = it.value().toBool();
        } else if (key == QLatin1String("tilt_to_wake")) {
            if (!it.value().isBool())
                return false;
            next.tiltToWake = it.value().toBool();
        } else {
            return false;
        }
    }
    if (next.bedtimeMinute == next.wakeMinute)
        return false;
    const bool scheduleSame = next.enabled == m_policy.enabled &&
        next.bedtimeMinute == m_policy.bedtimeMinute &&
        next.wakeMinute == m_policy.wakeMinute &&
        next.minBatteryPercent == m_policy.minBatteryPercent;
    if (scheduleSame && next.heartRate == m_policy.heartRate &&
        next.tiltToWake == m_policy.tiltToWake) {
        return true;
    }
    if (scheduleSame) {
        // Read at the next entry: tonight's window, a cancel and the idle
        // wait are not touched by it.
        const Policy previous = m_policy;
        m_policy = next;
        if (!saveState()) {
            m_policy = previous;
            return false;
        }
        publish();
        return true;
    }

    const Policy previous = m_policy;
    const qint64 previousCancelled = m_cancelledWindowStartMs;
    m_policy = next;
    m_cancelledWindowStartMs = 0;
    if (!saveState()) {
        m_policy = previous;
        m_cancelledWindowStartMs = previousCancelled;
        return false;
    }

    // A new policy starts the window afresh: the idle wait runs from now.
    m_retryBootMs = 0;
    m_entryBlocked = false;
    m_quietSinceBootMs = -1;
    if (m_started) {
        if (m_policy.enabled)
            updateQuiet(true);
        reevaluate();
    }
    return true;
}

// ── Scheduling ────────────────────────────────────────────────────────────

void BandController::start()
{
    if (m_started)
        return;
    loadState();
    m_started = true;
    m_chargerAtStart = m_probes.chargerPresent();
    deriveExit();
    // Started inside the window counts as the window having just started.
    if (m_policy.enabled)
        updateQuiet(true);
    reevaluate();
}

void BandController::onEnvironmentChanged()
{
    if (!m_started)
        return;
    if (m_idleUntilBootMs > 0 && !m_probes.displayOn())
        enterPending();
    if (!m_policy.enabled)
        return;
    m_entryBlocked = false;
    updateQuiet(false);
    reevaluate();
}

void BandController::reevaluate()
{
    if (!m_started)
        return;
    if (m_entering) {
        publish();
        return;
    }
    m_entryDueWallMs = 0;
    if (!m_policy.enabled) {
        m_windowTimer->disarm();
        m_entryTimer->disarm();
        m_quietSinceBootMs = -1;
        m_state = State::Disabled;
        publish();
        return;
    }

    const qint64 nowWall = m_wallMs();
    const qint64 nowBoot = m_bootMs();
    const qint64 next =
        nextStartMs(m_policy.bedtimeMinute, m_policy.wakeMinute, nowWall);
    if (next > 0)
        m_windowTimer->arm(next);
    else
        m_windowTimer->disarm();

    const Window window =
        windowAt(m_policy.bedtimeMinute, m_policy.wakeMinute, nowWall);
    const bool backoff = m_retryBootMs > nowBoot;
    if (!window.valid) {
        if (m_entryTimer->armed())
            m_entryTimer->disarm();
        m_state = State::Armed;
        publish();
        return;
    }
    if (suppressedIn(window)) {
        if (m_entryTimer->armed())
            m_entryTimer->disarm();
        m_state = State::Suppressed;
        publish();
        return;
    }
    if (m_quietSinceBootMs < 0 || m_entryBlocked) {
        if (m_entryTimer->armed())
            m_entryTimer->disarm();
        m_state = backoff ? State::Failed : State::Armed;
        publish();
        return;
    }

    int idleS = m_policy.idleBeforeEnterS;
    // suppressedIn() above has derived the last exit.
    if (m_last.exitCause == kCauseRtc &&
        m_last.entryEpoch * 1000 >= window.startMs) {
        idleS = std::min(idleS, kAfterRtcWakeIdleS);
    }
    const qint64 dueBoot = std::max(
        m_quietSinceBootMs + qint64(idleS) * 1000,
        m_retryBootMs);
    const qint64 dueWall = std::max(nowWall + (dueBoot - nowBoot), nowWall + 1);
    // Too little of the window is left for a BAND to pay for itself.
    if (window.endMs - dueWall < kMinWindowS * 1000) {
        if (m_entryTimer->armed())
            m_entryTimer->disarm();
        m_state = backoff ? State::Failed : State::Armed;
        publish();
        return;
    }
    m_entryDueWallMs = dueWall;
    m_entryTimer->arm(dueWall);
    m_state = backoff ? State::Failed : State::WaitingIdle;
    publish();
}

void BandController::onWindowTimer(bool clockWasSet)
{
    if (!m_policy.enabled)
        return;
    if (!clockWasSet) {
        // A window begins: nothing from the last one carries over.
        m_retryBootMs = 0;
        m_entryBlocked = false;
    }
    updateQuiet(false);
    reevaluate();
}

void BandController::onEntryTimer(bool clockWasSet)
{
    if (clockWasSet) {
        reevaluate();
        return;
    }
    if (m_entering || !m_policy.enabled)
        return;

    const qint64 nowWall = m_wallMs();
    if (!isQuiet()) {
        updateQuiet(false);
        reevaluate();
        return;
    }
    const Window window =
        windowAt(m_policy.bedtimeMinute, m_policy.wakeMinute, nowWall);
    if (!window.valid || m_bootMs() < m_retryBootMs) {
        reevaluate();
        return;
    }
    const Evaluation evaluation = evaluate(EntryKind::Window, nowWall, 0);
    if (!evaluation.vetoes.isEmpty()) {
        // Wait for the next event instead of asking again.
        m_entryBlocked = true;
        reevaluate();
        return;
    }
    QString error;
    if (!commit(evaluation.wakeEpoch, QStringLiteral("window"), &error))
        failEntry(error, true);
}

// ── Entering ──────────────────────────────────────────────────────────────

bool BandController::commit(qint64 wakeEpoch, const QString &reason,
                            QString *error)
{
    const qint64 issued = m_wallMs() / 1000;
    const Last previous = m_last;
    const QString previousAbort = m_abortDetail;

    // Written before the helper starts: the helper powers the AP off, so
    // nothing runs afterwards to record it.
    m_last = Last();
    m_last.entryEpoch = issued;
    m_last.wakeEpoch = wakeEpoch;
    m_last.reason = reason;
    m_abortDetail.clear();
    if (!saveState()) {
        m_last = previous;
        m_abortDetail = previousAbort;
        *error = QStringLiteral("state_save_failed");
        return false;
    }

    // A request that never reached the helper is taken back, and so is the
    // entry saved for it.
    auto refuse = [&](const QString &detail) {
        QFile::remove(requestPath());
        m_last = previous;
        m_abortDetail = previousAbort;
        saveState();
        *error = detail;
        return false;
    };

    if (!QDir().mkpath(m_paths.requestDir))
        return refuse(QStringLiteral("request_dir_failed"));
    QFile::remove(abortPath());
    QSaveFile request(requestPath());
    if (!request.open(QIODevice::WriteOnly))
        return refuse(QStringLiteral("request_write_failed"));
    QString text =
        QStringLiteral("issued_unix=%1\nexpires_unix=%2\nwake_epoch=%3\n"
                       "reason=%4\n")
            .arg(issued)
            .arg(issued + kRequestTtlS)
            .arg(wakeEpoch)
            .arg(reason);
    // Only a watch with the patched MCU is told what to do with heart rate;
    // for any other the helper leaves the MCU's switch alone.
    if (heartRateSupported())
        text += QStringLiteral("hr=%1\n").arg(m_policy.heartRate ? 1 : 0);
    text += QStringLiteral("tilt=%1\n").arg(m_policy.tiltToWake ? 1 : 0);
    const QByteArray contents = text.toUtf8();
    request.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                           QFileDevice::ReadGroup | QFileDevice::ReadOther);
    if (request.write(contents) != contents.size() || !request.commit())
        return refuse(QStringLiteral("request_write_failed"));

    // Watch for the helper's abort line before it can have been written.
    m_requestWatcher.addPath(m_paths.requestDir);
    m_entering = true;
    m_entryTimer->disarm();
    m_entryDueWallMs = 0;
    m_state = State::Entering;
    qWarning() << "BAND: entering, wake at" << wakeEpoch << "reason" << reason;
    if (!m_launcher || !m_launcher()) {
        endEntering();
        return refuse(QStringLiteral("launch_failed"));
    }
    m_unitCheckTimer.start(m_unitCheckDelayMs);
    publish();
    return true;
}


void BandController::endEntering()
{
    m_unitCheckTimer.stop();
    if (!m_requestWatcher.directories().isEmpty())
        m_requestWatcher.removePaths(m_requestWatcher.directories());
    m_entering = false;
}

QString BandController::readAbortLine() const
{
    QFile file(abortPath());
    if (!file.open(QIODevice::ReadOnly))
        return QString();
    const QList<QByteArray> lines = file.readAll().split('\n');
    for (const QByteArray &line : lines) {
        const QString text = QString::fromUtf8(line).trimmed();
        if (!text.isEmpty())
            return text.left(120);
    }
    return QString();
}

void BandController::onRequestDirChanged()
{
    if (!m_entering || !QFile::exists(abortPath()))
        return;
    failEntry(QStringLiteral("aborted"),
              m_last.reason == QLatin1String("window"));
}

void BandController::onUnitCheck()
{
    if (!m_entering || !m_unitProbe)
        return;
    // The helper powers the AP off, so a unit that is no longer running
    // while powerd still is has not worked.
    m_unitProbe([this](const QString &state) {
        if (!m_entering)
            return;
        if (state == QLatin1String("failed") ||
            state == QLatin1String("inactive")) {
            failEntry(QStringLiteral("unit_") + state,
                      m_last.reason == QLatin1String("window"));
        }
    });
}

void BandController::failEntry(const QString &detail, bool automatic)
{
    endEntering();
    QFile::remove(requestPath());
    const QString line = readAbortLine();
    m_abortDetail = line.isEmpty() ? detail : line;
    qWarning() << "BAND: entry failed:" << m_abortDetail;
    // A failed automatic entry waits before it is tried again in the same
    // window; a manual one is the caller's to repeat.
    if (automatic)
        m_retryBootMs = m_bootMs() + kRetryBackoffS * 1000;
    m_entryBlocked = false;
    reevaluate();
}

void BandController::enterPending()
{
    const bool expired = m_bootMs() > m_idleUntilBootMs;
    m_idleUntilBootMs = 0;
    if (expired || m_entering)
        return;
    const Evaluation evaluation =
        evaluate(EntryKind::Manual, m_wallMs(), m_idleDeltaS);
    if (!evaluation.vetoes.isEmpty()) {
        qWarning() << "BAND: not entering:" << evaluation.vetoes;
        return;
    }
    QString error;
    if (!commit(evaluation.wakeEpoch, QStringLiteral("manual"), &error)) {
        qWarning() << "BAND: not entering:" << error;
        reevaluate();
    }
}

QJsonObject BandController::enterBand(const QString &reason)
{
    static const QRegularExpression pattern(
        QStringLiteral("^(manual|idle)(?::(\\d{1,6}))?$"));
    QJsonObject reply;
    reply.insert(QStringLiteral("ok"), false);
    const QRegularExpressionMatch match = pattern.match(reason);
    if (!match.hasMatch()) {
        reply.insert(QStringLiteral("detail"), QStringLiteral("bad_reason"));
        return reply;
    }
    if (m_entering) {
        reply.insert(QStringLiteral("detail"),
                     QStringLiteral("already_entering"));
        return reply;
    }
    qint64 delta = kDefaultManualS;
    if (!match.captured(2).isEmpty())
        delta = match.captured(2).toLongLong();
    delta = std::max(kMinBandS + kLaunchMarginS, std::min(kMaxBandS, delta));

    m_idleUntilBootMs = 0;
    const qint64 now = m_wallMs();
    const Evaluation evaluation = evaluate(EntryKind::Manual, now, delta);
    // Asked from a lit screen: blank it, then enter once it reports off.
    if (match.captured(1) == QLatin1String("idle") && m_blank &&
        evaluation.vetoes == QStringList{QStringLiteral("display_on")}) {
        m_idleDeltaS = delta;
        m_idleUntilBootMs = m_bootMs() + kIdleEntryTtlS * 1000;
        m_blank();
        reply.insert(QStringLiteral("ok"), true);
        reply.insert(QStringLiteral("detail"),
                     QStringLiteral("waiting_display_off"));
        return reply;
    }
    if (!evaluation.vetoes.isEmpty()) {
        reply.insert(QStringLiteral("detail"),
                     QStringLiteral("vetoes=") +
                         evaluation.vetoes.join(QLatin1Char(',')));
        return reply;
    }
    QString error;
    if (!commit(evaluation.wakeEpoch, QStringLiteral("manual"), &error)) {
        reply.insert(QStringLiteral("detail"), error);
        reevaluate();
        return reply;
    }
    reply.insert(QStringLiteral("ok"), true);
    reply.insert(QStringLiteral("detail"),
                 QStringLiteral("entering wake_epoch=%1")
                     .arg(evaluation.wakeEpoch));
    return reply;
}

bool BandController::cancel()
{
    const bool automatic = m_last.reason == QLatin1String("window");
    bool cancelled = QFile::remove(requestPath());
    // The request is written before the helper starts, so one that is gone
    // has been taken by it and the watch is about to power off.
    if (m_entering && !cancelled)
        return false;
    if (m_idleUntilBootMs > 0) {
        m_idleUntilBootMs = 0;
        cancelled = true;
    }
    bool automaticEntry = false;
    if (m_entering) {
        endEntering();
        cancelled = true;
        automaticEntry = automatic;
    } else if (m_entryTimer->armed()) {
        m_entryTimer->disarm();
        m_entryBlocked = true;
        cancelled = true;
        automaticEntry = true;
    }
    if (!cancelled)
        return false;

    if (automaticEntry) {
        // Cancelling an automatic entry leaves this window alone: asking
        // again at the next event would undo the cancel.
        const Window window =
            windowAt(m_policy.bedtimeMinute, m_policy.wakeMinute, m_wallMs());
        if (window.valid) {
            m_cancelledWindowStartMs = window.startMs;
            saveState();
        }
    }
    reevaluate();
    return true;
}

// ── Reporting ─────────────────────────────────────────────────────────────

QJsonObject BandController::toJson()
{
    const qint64 nowWall = m_wallMs();
    const qint64 nowBoot = m_bootMs();
    deriveExit();

    const Window window =
        windowAt(m_policy.bedtimeMinute, m_policy.wakeMinute, nowWall);
    qint64 nextEntryMs = 0;
    qint64 nextWakeEpoch = 0;
    switch (m_state) {
    case State::WaitingIdle:
    case State::Failed:
        nextEntryMs = m_entryDueWallMs;
        if (m_state == State::Failed && m_retryBootMs > nowBoot) {
            nextEntryMs = std::max(
                nextEntryMs, nowWall + (m_retryBootMs - nowBoot));
        }
        if (m_entryDueWallMs > 0) {
            nextWakeEpoch = wakeEpochFor(
                EntryKind::Window, m_entryDueWallMs, 0, window,
                m_probes.alarm(nowWall / 1000));
        }
        break;
    case State::Suppressed:
    case State::Armed:
        if (m_state == State::Suppressed || !window.valid) {
            nextEntryMs = std::max<qint64>(
                0, nextStartMs(m_policy.bedtimeMinute, m_policy.wakeMinute,
                               nowWall));
        }
        break;
    case State::Entering:
        nextWakeEpoch = m_last.wakeEpoch;
        break;
    case State::Disabled:
        break;
    }

    QStringList vetoes;
    if (m_state != State::Entering) {
        const EntryKind kind = m_policy.enabled && window.valid
            ? EntryKind::Window : EntryKind::Status;
        vetoes = evaluate(kind, nowWall, 0).vetoes;
    }

    QJsonObject last;
    last.insert(QStringLiteral("entry_epoch"),
                static_cast<double>(m_last.entryEpoch));
    last.insert(QStringLiteral("wake_epoch"),
                static_cast<double>(m_last.wakeEpoch));
    last.insert(QStringLiteral("reason"), m_last.reason);
    last.insert(QStringLiteral("exit_cause"), m_last.exitCause);
    last.insert(QStringLiteral("hook"), m_last.hook);
    last.insert(QStringLiteral("detail"), m_last.detail);

    QJsonObject object;
    object.insert(QStringLiteral("available"), available());
    object.insert(QStringLiteral("enabled"), m_policy.enabled);
    object.insert(QStringLiteral("bedtime_minute"), m_policy.bedtimeMinute);
    object.insert(QStringLiteral("wake_minute"), m_policy.wakeMinute);
    object.insert(QStringLiteral("min_battery_percent"),
                  m_policy.minBatteryPercent);
    object.insert(QStringLiteral("heart_rate"), m_policy.heartRate);
    object.insert(QStringLiteral("tilt_to_wake"), m_policy.tiltToWake);
    object.insert(QStringLiteral("heart_rate_supported"),
                  heartRateSupported());
    object.insert(QStringLiteral("state"), stateName(m_state));
    object.insert(QStringLiteral("next_entry_epoch"),
                  static_cast<double>(nextEntryMs / 1000));
    object.insert(QStringLiteral("next_wake_epoch"),
                  static_cast<double>(nextWakeEpoch));
    object.insert(QStringLiteral("vetoes"),
                  QJsonArray::fromStringList(vetoes));
    object.insert(QStringLiteral("last"), last);
    object.insert(QStringLiteral("estimated_percent_per_hour_min"), 0.06);
    object.insert(QStringLiteral("estimated_percent_per_hour_max"), 0.31);
    return object;
}

void BandController::publish()
{
    // Waiting for the idle period and being armed differ only in a time
    // that moves with every screen wake, so they are one state here: a
    // reader that shows the times asks for them when it is shown.
    const State shown =
        m_state == State::WaitingIdle ? State::Armed : m_state;
    QJsonObject object;
    object.insert(QStringLiteral("enabled"), m_policy.enabled);
    object.insert(QStringLiteral("bedtime_minute"), m_policy.bedtimeMinute);
    object.insert(QStringLiteral("wake_minute"), m_policy.wakeMinute);
    object.insert(QStringLiteral("min_battery_percent"),
                  m_policy.minBatteryPercent);
    object.insert(QStringLiteral("heart_rate"), m_policy.heartRate);
    object.insert(QStringLiteral("tilt_to_wake"), m_policy.tiltToWake);
    object.insert(QStringLiteral("state"), stateName(shown));
    object.insert(QStringLiteral("wake"),
                  static_cast<double>(m_last.wakeEpoch));
    object.insert(QStringLiteral("entry"),
                  static_cast<double>(m_last.entryEpoch));
    object.insert(QStringLiteral("detail"), m_abortDetail);
    const QByteArray snapshot =
        QJsonDocument(object).toJson(QJsonDocument::Compact);
    if (snapshot == m_published)
        return;
    m_published = snapshot;
    emit changed();
}
