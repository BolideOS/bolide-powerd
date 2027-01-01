#include "radioidlewatch.h"
#include "kernelwakelock.h"
#include "monotonic.h"
#include <QDebug>
#include <QPointer>

namespace {
// Slack past the idle deadline, so the lock never lapses before it.
constexpr qint64 kWakeLockMarginMs = 2000;
// After a cue (an audio lease ended) the radio is watched this long even if
// still in use, since a speaker drops its link a little after the sound ends.
constexpr qint64 kKickHoldMs = 40 * 1000;

qint64 nowMs()
{
    return monotonicNanoseconds() / 1000000;
}
}

// qBound() binds these by reference, so C++14 needs a definition.
constexpr int RadioIdleWatch::DEFAULT_TIMEOUT_MS;
constexpr int RadioIdleWatch::DEFAULT_POLL_MS;
constexpr int RadioIdleWatch::SWITCH_OFF_MS;

RadioIdleWatch::RadioIdleWatch(const QString &radio,
                               const QByteArray &wakeLockName, Owner owner,
                               QObject *parent)
    : QObject(parent)
    , m_radio(radio)
    , m_wakeLockName(wakeLockName)
    , m_owner(std::move(owner))
{
    m_timer.setTimerType(Qt::CoarseTimer);
    m_timer.setInterval(m_pollMs);
    connect(&m_timer, &QTimer::timeout, this, &RadioIdleWatch::poll);
}

void RadioIdleWatch::setHelper(const QString &program)
{
    if (program.isEmpty()) {
        setProbe(nullptr);
        return;
    }
    QPointer<RadioIdleWatch> self(this);
    setProbe([self, program](Report report) {
        if (self)
            HelperProbe::run(self, program, std::move(report));
    });
}

void RadioIdleWatch::setProbe(Probe probe)
{
    m_probe = std::move(probe);
    sync(m_owner.requested());
}

void RadioIdleWatch::setTimeoutMs(int ms)
{
    m_timeoutMs = qMax(1, ms);
}

void RadioIdleWatch::setPollMs(int ms)
{
    m_pollMs = qMax(1, ms);
    m_timer.setInterval(m_pollMs);
}

void RadioIdleWatch::setMostUnclear(int checks)
{
    m_mostUnclear = checks;
}

void RadioIdleWatch::setBusyGuard(std::function<bool()> busy)
{
    m_busy = std::move(busy);
}

void RadioIdleWatch::setWakeLockDirectory(const QString &directory)
{
    releaseWakeLock();
    m_wakeLockDirectory = directory;
    if (m_timer.isActive() && m_idleSinceMs >= 0)
        holdWakeLock(m_idleSinceMs + m_timeoutMs - nowMs() + m_pollMs);
}

// The idle clock starts at the request itself: a radio that was switched on
// and never used should not outlive the timeout.
void RadioIdleWatch::sync(bool restart)
{
    if (!m_owner.requested() || !m_probe) {
        const bool switchedOff = m_timer.isActive() && !m_owner.requested();
        m_timer.stop();
        m_probeInFlight = false;
        ++m_probeGeneration;
        m_idleSinceMs = -1;
        m_kickUntilMs = 0;
        if (switchedOff) {
            m_wakeLockUntilMs = 0;
            holdWakeLock(SWITCH_OFF_MS);
        } else if (m_owner.requested()) {
            releaseWakeLock();
        }
        return;
    }
    m_timer.setInterval(m_pollMs);
    if (!m_timer.isActive()) {
        m_timer.start();
        restart = true;
    }
    if (restart)
        restartClock();
}

void RadioIdleWatch::noteSettled()
{
    if (!m_timer.isActive())
        releaseWakeLock();
}

void RadioIdleWatch::restartClock()
{
    m_idleSinceMs = nowMs();
    m_unclear = 0;
    m_kickUntilMs = 0;
    holdWakeLock(m_timeoutMs + m_pollMs);
}

void RadioIdleWatch::activityMayHaveChanged()
{
    if (!m_owner.requested() || !m_probe)
        return;
    m_kickUntilMs = nowMs() + kKickHoldMs;
    holdWakeLock(kKickHoldMs);
    poll();
}

void RadioIdleWatch::poll()
{
    if (!m_owner.requested() || !m_probe) {
        sync(false);
        return;
    }
    if (m_busy && m_busy()) {
        noteBusy(QStringLiteral("busy"));
        return;
    }
    if (m_owner.heldByPolicy()) {
        noteBusy(QStringLiteral("held"));
        return;
    }
    if (m_probeInFlight)
        return;
    m_probeInFlight = true;
    const quint64 generation = ++m_probeGeneration;
    QPointer<RadioIdleWatch> self(this);
    m_probe([self, generation](Activity activity) {
        if (self)
            self->onProbeResult(generation, activity);
    });
}

void RadioIdleWatch::noteBusy(const QString &why)
{
    m_lastActivity = why;
    m_idleSinceMs = -1;
    m_unclear = 0;
    // After a cue the lock rides out the window in which a disconnect is
    // still expected; past it, a busy radio does not need the system awake.
    if (nowMs() >= m_kickUntilMs)
        releaseWakeLock();
}

void RadioIdleWatch::onProbeResult(quint64 generation, Activity activity)
{
    if (generation != m_probeGeneration || !m_owner.requested())
        return;
    m_probeInFlight = false;
    const bool busy = m_busy && m_busy();
    if (m_owner.heldByPolicy()) {
        noteBusy(QStringLiteral("held"));
        return;
    }
    if (!busy && activity == Activity::Unknown && m_mostUnclear > 0) {
        m_lastActivity = QStringLiteral("unknown");
        m_idleSinceMs = -1;
        if (++m_unclear >= m_mostUnclear)
            shutdown(QStringLiteral("radio use unclear %1 times")
                         .arg(m_unclear));
        else
            // Up to the next answer, or the system suspends with the radio on.
            holdWakeLock(m_pollMs + HelperProbe::kTimeoutMs);
        return;
    }
    if (busy || activity != Activity::Idle) {
        // An idle stretch has to be seen end to end.
        if (busy)
            noteBusy(QStringLiteral("busy"));
        else if (activity == Activity::Active)
            noteBusy(QStringLiteral("active"));
        else
            noteBusy(QStringLiteral("unknown"));
        return;
    }
    m_lastActivity = QStringLiteral("idle");
    const qint64 now = nowMs();
    if (m_idleSinceMs < 0) {
        m_idleSinceMs = now;
        holdWakeLock(m_timeoutMs + m_pollMs);
    }
    const qint64 idleMs = now - m_idleSinceMs;
    if (idleMs >= m_timeoutMs)
        shutdown(QStringLiteral("radio idle for %1 s").arg(idleMs / 1000));
}

void RadioIdleWatch::shutdown(const QString &why)
{
    qWarning().noquote() << m_radio << why + QStringLiteral(", switching it off");
    ++m_shutdowns;
    m_owner.shutdown();
}

// A timed kernel wake lock, so a lapse in this process cannot hold the
// system awake longer than the countdown it serves.
void RadioIdleWatch::holdWakeLock(qint64 ms)
{
    if (m_wakeLockDirectory.isEmpty())
        return;
    const qint64 until = nowMs() + ms;
    if (m_wakeLockHeld && until <= m_wakeLockUntilMs)
        return;
    QString error;
    if (KernelWakeLock::acquire(m_wakeLockDirectory, m_wakeLockName,
                                static_cast<int>(ms + kWakeLockMarginMs),
                                &error)) {
        m_wakeLockHeld = true;
        m_wakeLockUntilMs = until;
    } else {
        qWarning().noquote() << m_radio
                             << "idle wake-lock acquire failed:" << error;
    }
}

void RadioIdleWatch::releaseWakeLock()
{
    if (!m_wakeLockHeld)
        return;
    m_wakeLockHeld = false;
    m_wakeLockUntilMs = 0;
    QString error;
    if (!KernelWakeLock::release(m_wakeLockDirectory, m_wakeLockName, &error))
        qWarning().noquote() << m_radio
                             << "idle wake-lock release failed:" << error;
}

QJsonObject RadioIdleWatch::diagnostics() const
{
    QJsonObject idle;
    idle[QStringLiteral("watching")] = m_timer.isActive();
    idle[QStringLiteral("last_activity")] = m_lastActivity;
    idle[QStringLiteral("idle_ms")] = m_idleSinceMs >= 0
        ? static_cast<double>(nowMs() - m_idleSinceMs) : 0.0;
    idle[QStringLiteral("timeout_ms")] = m_timeoutMs;
    idle[QStringLiteral("shutdowns")] = m_shutdowns;
    idle[QStringLiteral("wake_lock_held")] = m_wakeLockHeld;
    return idle;
}
