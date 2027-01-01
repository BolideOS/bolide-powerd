#include "radiosyncscheduler.h"
#include "statefile.h"

#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QSaveFile>
#include <QSocketNotifier>
#include <QTime>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <linux/capability.h>
#include <sys/epoll.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <unistd.h>

namespace {

const QString kBluetooth = QStringLiteral("bluetooth");
const QString kWifi = QStringLiteral("wifi");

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

} // namespace

RadioSyncScheduler::RadioSyncScheduler(const QString &statePath,
                                       QObject *parent)
    : QObject(parent)
    , m_statePath(statePath)
{
    m_clock = [] { return QDateTime::currentMSecsSinceEpoch(); };
    m_schedules.insert(kBluetooth, Schedule());
    m_schedules.insert(kWifi, Schedule());
}

RadioSyncScheduler::~RadioSyncScheduler()
{
    closeTimer();
}

QList<int> RadioSyncScheduler::intervals()
{
    return {30, 60, 120, 240, 360, 480, 720, 1440};
}

bool RadioSyncScheduler::isRadio(const QString &radio)
{
    return radio == kBluetooth || radio == kWifi;
}

qint64 RadioSyncScheduler::nextFireMs(const Schedule &schedule, qint64 afterMs)
{
    if (!schedule.enabled() || !intervals().contains(schedule.intervalMinutes) ||
        schedule.startMinute < 0 || schedule.startMinute >= 24 * 60)
        return -1;

    // Every interval divides the day, so the fire times are the same each
    // day: the minutes of the day that are the start time plus a whole
    // number of intervals.
    const int first = schedule.startMinute % schedule.intervalMinutes;
    const QDate today = QDateTime::fromMSecsSinceEpoch(afterMs).date();
    qint64 best = -1;
    // Today and the days after cover a clock change that skips or repeats
    // an hour.
    for (int day = -1; day <= 2; ++day) {
        const QDate date = today.addDays(day);
        for (int minute = first; minute < 24 * 60;
             minute += schedule.intervalMinutes) {
            QDateTime at(date, QTime(minute / 60, minute % 60));
            // A time inside the skipped hour fires an hour later, as soon
            // as the clock gets past the gap.
            if (!at.isValid())
                at = QDateTime(date, QTime(minute / 60, minute % 60).addSecs(3600));
            if (!at.isValid())
                continue;
            const qint64 ms = at.toMSecsSinceEpoch();
            if (ms > afterMs && (best < 0 || ms < best))
                best = ms;
        }
    }
    return best;
}

void RadioSyncScheduler::setStarter(Starter starter)
{
    m_starter = std::move(starter);
}

void RadioSyncScheduler::setClock(Clock clock)
{
    m_clock = std::move(clock);
}

void RadioSyncScheduler::start()
{
    load();
    reschedule();
}

void RadioSyncScheduler::reschedule()
{
    const qint64 now = m_clock();
    for (auto it = m_schedules.constBegin(); it != m_schedules.constEnd(); ++it)
        m_nextMs[it.key()] = nextFireMs(it.value(), now);
    arm();
}

RadioSyncScheduler::Schedule RadioSyncScheduler::schedule(
    const QString &radio) const
{
    return m_schedules.value(radio);
}

bool RadioSyncScheduler::isAllowed(const QString &radio,
                                   const Schedule &schedule) const
{
    const int interval = schedule.intervalMinutes;
    return isRadio(radio) && schedule.startMinute >= 0 &&
        schedule.startMinute < 24 * 60 &&
        (interval == 0 || intervals().contains(interval) ||
         (interval == INSTANT && m_instantAllowed && radio == kBluetooth));
}

bool RadioSyncScheduler::setSchedule(const QString &radio, int intervalMinutes,
                                     int startMinute)
{
    Schedule next;
    next.intervalMinutes = intervalMinutes;
    next.startMinute = startMinute;
    if (!isAllowed(radio, next))
        return false;
    const Schedule previous = m_schedules.value(radio);
    m_schedules[radio] = next;
    if (!save()) {
        m_schedules[radio] = previous;
        return false;
    }
    m_nextMs[radio] = nextFireMs(next, m_clock());
    arm();
    emit scheduleChanged();
    return true;
}

QJsonObject RadioSyncScheduler::toJson() const
{
    QJsonObject root;
    for (auto it = m_schedules.constBegin(); it != m_schedules.constEnd(); ++it) {
        const qint64 next = m_nextMs.value(it.key(), -1);
        root.insert(it.key(), QJsonObject{
            {QStringLiteral("interval_minutes"), it.value().intervalMinutes},
            {QStringLiteral("start_minute"), it.value().startMinute},
            {QStringLiteral("next_fire"),
             static_cast<double>(next > 0 ? next / 1000 : -1)},
        });
    }
    return root;
}

QJsonObject RadioSyncScheduler::diagnostics() const
{
    QJsonObject root;
    root.insert(QStringLiteral("armed"), m_timerFd >= 0);
    root.insert(QStringLiteral("wakes_from_suspend"), m_wakesFromSuspend);
    if (!m_fault.isEmpty())
        root.insert(QStringLiteral("fault"), m_fault);
    QJsonObject radios = toJson();
    for (auto it = m_lastOutcome.constBegin(); it != m_lastOutcome.constEnd();
         ++it) {
        QJsonObject entry = radios.value(it.key()).toObject();
        entry.insert(QStringLiteral("last_fire"),
                     static_cast<double>(it.value().atMs / 1000));
        entry.insert(QStringLiteral("last_result"), it.value().result);
        radios.insert(it.key(), entry);
    }
    root.insert(QStringLiteral("radios"), radios);
    return root;
}

void RadioSyncScheduler::load()
{
    QFile file(m_statePath);
    if (!file.open(QIODevice::ReadOnly))
        return;
    QJsonParseError error;
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll(), &error);
    if (error.error != QJsonParseError::NoError || !doc.isObject()) {
        qWarning() << "Radio sync: ignoring unreadable" << m_statePath;
        return;
    }
    const QJsonObject root = doc.object();
    for (const QString &radio : {kBluetooth, kWifi}) {
        const QJsonObject entry = root.value(radio).toObject();
        Schedule schedule;
        schedule.intervalMinutes =
            entry.value(QStringLiteral("interval_minutes")).toInt(0);
        schedule.startMinute =
            entry.value(QStringLiteral("start_minute")).toInt(0);
        if (isAllowed(radio, schedule))
            m_schedules[radio] = schedule;
    }
}

bool RadioSyncScheduler::save() const
{
    QJsonObject root;
    for (auto it = m_schedules.constBegin(); it != m_schedules.constEnd(); ++it) {
        root.insert(it.key(), QJsonObject{
            {QStringLiteral("interval_minutes"), it.value().intervalMinutes},
            {QStringLiteral("start_minute"), it.value().startMinute},
        });
    }
    QDir().mkpath(QFileInfo(m_statePath).absolutePath());
    QSaveFile file(m_statePath);
    if (!openStateFile(file)) {
        qWarning() << "Radio sync: cannot save" << m_statePath
                   << file.errorString();
        return false;
    }
    file.write(QJsonDocument(root).toJson(QJsonDocument::Compact));
    if (!file.commit()) {
        qWarning() << "Radio sync: cannot save" << m_statePath
                   << file.errorString();
        return false;
    }
    return true;
}

bool RadioSyncScheduler::openTimer()
{
    if (m_timerFd >= 0)
        return true;

    m_wakesFromSuspend = false;
    m_timerFd = ::timerfd_create(CLOCK_REALTIME_ALARM,
                                 TFD_CLOEXEC | TFD_NONBLOCK);
    if (m_timerFd >= 0) {
        m_wakesFromSuspend = true;
    } else {
        // No right to set an alarm that wakes the system: still run on the
        // wall clock so the schedule works whenever the device is awake.
        qWarning() << "Radio sync: no suspend-waking alarm,"
                   << systemError("timerfd_create", errno);
        m_timerFd = ::timerfd_create(CLOCK_REALTIME,
                                     TFD_CLOEXEC | TFD_NONBLOCK);
    }
    if (m_timerFd < 0) {
        m_fault = systemError("timerfd_create", errno);
        qWarning() << "Radio sync: timer unavailable," << m_fault;
        return false;
    }

    epoll_event event{};
    event.events = EPOLLIN;
    event.data.fd = m_timerFd;
    // EPOLLWAKEUP keeps the system awake from the alarm until the event has
    // been handled, so suspend cannot slip in before the radio is requested.
    if (m_wakesFromSuspend && canBlockSuspend())
        event.events |= EPOLLWAKEUP;
    m_epollFd = ::epoll_create1(EPOLL_CLOEXEC);
    if (m_epollFd < 0 ||
        ::epoll_ctl(m_epollFd, EPOLL_CTL_ADD, m_timerFd, &event) != 0) {
        m_fault = systemError("epoll", errno);
        qWarning() << "Radio sync: timer unavailable," << m_fault;
        closeTimer();
        return false;
    }
    m_notifier = new QSocketNotifier(m_epollFd, QSocketNotifier::Read, this);
    connect(m_notifier, &QSocketNotifier::activated,
            this, &RadioSyncScheduler::onTimerEvents);
    m_fault.clear();
    return true;
}

void RadioSyncScheduler::closeTimer()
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

void RadioSyncScheduler::arm()
{
    qint64 earliest = -1;
    for (auto it = m_nextMs.constBegin(); it != m_nextMs.constEnd(); ++it) {
        if (it.value() > 0 && (earliest < 0 || it.value() < earliest))
            earliest = it.value();
    }
    if (earliest < 0) {
        // Nothing scheduled: hold no timer at all.
        closeTimer();
        return;
    }
    if (!openTimer())
        return;

    itimerspec timer{};
    timer.it_value.tv_sec = earliest / 1000;
    timer.it_value.tv_nsec = (earliest % 1000) * 1000000;
    // Cancel-on-set tells us when the clock is set, as the phone does after
    // a connection, so the fire times can be worked out again.
    // A clock set that this descriptor has not reported yet makes the call
    // fail once with ECANCELED, so ask again.
    int result;
    int attempts = 0;
    do {
        result = ::timerfd_settime(
            m_timerFd, TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET, &timer,
            nullptr);
    } while (result != 0 && errno == ECANCELED && ++attempts < 3);
    if (result != 0) {
        m_fault = systemError("timerfd_settime", errno);
        qWarning() << "Radio sync: cannot arm the alarm," << m_fault;
        closeTimer();
        return;
    }
    m_fault.clear();
}

void RadioSyncScheduler::onTimerEvents()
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
            return;

        std::uint64_t expirations = 0;
        ssize_t bytes;
        do {
            bytes = ::read(m_timerFd, &expirations, sizeof(expirations));
        } while (bytes < 0 && errno == EINTR);
        const qint64 now = m_clock();
        if (bytes < 0 && errno == ECANCELED) {
            reschedule();
            continue;
        }
        if (bytes != static_cast<ssize_t>(sizeof(expirations)))
            return;
        fireDue(now);
    }
}

void RadioSyncScheduler::fireDue(qint64 nowMs)
{
    for (auto it = m_schedules.constBegin(); it != m_schedules.constEnd(); ++it) {
        const QString radio = it.key();
        const qint64 due = m_nextMs.value(radio, -1);
        if (due <= 0 || due > nowMs)
            continue;
        const QString result = m_starter ? m_starter(radio)
                                         : QStringLiteral("failed");
        m_lastOutcome[radio] = Outcome{nowMs, result};
        qWarning() << "Radio sync:" << radio << "scheduled sync" << result;
        m_nextMs[radio] = nextFireMs(it.value(), nowMs);
    }
    arm();
    emit scheduleChanged();
}
