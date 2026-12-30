#include "gnssreceiver.h"

#include "bandcontroller.h"
#include "kernelwakelock.h"

#include <QDateTime>
#include <QDebug>
#include <QList>

namespace {
const char kWakeLockName[] = "bolide-gnss";
constexpr int kMaxRestMs = 10 * 60 * 1000;
constexpr int kMaxRetryMs = 5 * 60 * 1000;
// The helper waits for the receiver to fall asleep, which takes ten seconds.
// Killing it earlier leaves the receiver on.
constexpr int kStopTimeoutMs = 60000;
constexpr int kWakeLockMs = 30000;
constexpr double kGoodAccuracyM = 15.0;
}

GnssReceiver::GnssReceiver(QObject *parent)
    : QObject(parent)
    , m_program(qEnvironmentVariable(
          "BOLIDE_GNSS", QStringLiteral("/usr/bin/bolide-gnss")))
    , m_wakeAlarm(new TimerFdAlarm(this))
{
    for (QTimer *timer : {&m_killTimer, &m_retryTimer, &m_searchTimer,
                          &m_settleTimer})
        timer->setSingleShot(true);
    m_process.setProcessChannelMode(QProcess::ForwardedErrorChannel);
    connect(&m_process, &QProcess::readyReadStandardOutput,
            this, &GnssReceiver::onOutput);
    connect(&m_process,
            QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
            this, &GnssReceiver::onFinished);
    connect(&m_process, &QProcess::errorOccurred,
            this, [this](QProcess::ProcessError error) {
        // Every other error is followed by finished().
        if (error == QProcess::FailedToStart)
            onFinished();
    });
    connect(&m_killTimer, &QTimer::timeout, &m_process, &QProcess::kill);
    connect(&m_retryTimer, &QTimer::timeout, this, &GnssReceiver::begin);
    connect(m_wakeAlarm, &BandTimer::fired, this, &GnssReceiver::begin);
    connect(&m_searchTimer, &QTimer::timeout,
            this, &GnssReceiver::onSearchLimit);
    connect(&m_settleTimer, &QTimer::timeout,
            this, [this] { restAfterSearch(true); });
}

GnssReceiver::~GnssReceiver()
{
    m_process.disconnect(this);
    if (running()) {
        m_process.terminate();
        if (!m_process.waitForFinished(4000)) {
            m_process.kill();
            m_process.waitForFinished(1000);
        }
    }
    allowSuspend();
}

void GnssReceiver::setInterval(int intervalMs)
{
    intervalMs = qMax(0, intervalMs);
    if (intervalMs == m_intervalMs)
        return;
    const bool wasOff = m_intervalMs == 0;
    m_intervalMs = intervalMs;
    m_restMs = 0;
    m_searchTimer.stop();
    m_settleTimer.stop();
    if (intervalMs == 0) {
        m_retryTimer.stop();
        m_wakeAlarm->disarm();
        m_hadFix = false;
        requestStop();
        return;
    }
    if (wasOff)
        m_retryMs = 0;
    else if (m_retryTimer.isActive())
        return;
    begin();
}

void GnssReceiver::begin()
{
    if (m_intervalMs == 0)
        return;
    m_wakeAlarm->disarm();
    m_retryTimer.stop();
    m_searchClock.start();
    if (!continuous())
        m_searchTimer.start(m_hadFix ? m_searchLimitMs : m_firstSearchLimitMs);
    holdAwake();
    // A session that is stopping starts again from onFinished().
    if (running()) {
        if (m_stopping)
            m_process.terminate();
        return;
    }
    m_stopping = false;
    m_buffer.clear();
    m_process.start(m_program, QStringList());
}

void GnssReceiver::onOutput()
{
    m_buffer += m_process.readAllStandardOutput();
    int end;
    while ((end = m_buffer.indexOf('\n')) >= 0) {
        const QByteArray line = m_buffer.left(end);
        m_buffer.remove(0, end + 1);
        parseLine(line);
    }
    if (m_buffer.size() > 4096)
        m_buffer.clear();
}

void GnssReceiver::parseLine(const QByteArray &line)
{
    if (m_intervalMs == 0 || m_stopping)
        return;
    const QList<QByteArray> fields = line.split(' ');
    const auto numbers = [&fields](int count, double *values) {
        if (fields.size() <= count)
            return false;
        bool ok = true;
        for (int i = 0; ok && i < count; ++i)
            values[i] = fields.at(i + 1).toDouble(&ok);
        return ok;
    };
    double v[4];
    if (fields.first() == "sats") {
        m_retryMs = 0;
        m_satellites = line;
        holdAwake();
    } else if (fields.first() == "fix" && numbers(4, v)) {
        if (!m_hadFix)
            qInfo() << "GNSS: first fix after" << m_searchClock.elapsed()
                    << "ms, accuracy" << v[3] << "m," << m_satellites;
        m_hadFix = true;
        emit fix(v[0], v[1], v[2], v[3]);
        if (m_intervalMs == 0 || continuous())
            return;
        m_searchTimer.stop();
        if (v[3] <= kGoodAccuracyM)
            restAfterSearch(true);
        else if (!m_settleTimer.isActive())
            m_settleTimer.start(m_settleMs);
    }
}

void GnssReceiver::onSearchLimit()
{
    qInfo() << "GNSS: no fix after" << m_searchClock.elapsed() << "ms,"
            << m_satellites;
    emit fault(QStringLiteral("gps_no_signal"));
    restAfterSearch(false);
}

void GnssReceiver::restAfterSearch(bool found)
{
    m_searchTimer.stop();
    m_settleTimer.stop();
    m_restMs = found ? m_intervalMs
                     : qMin(qMax(m_restMs, m_intervalMs) * 2,
                            qMax(m_intervalMs, kMaxRestMs));
    m_wakeAlarm->arm(QDateTime::currentMSecsSinceEpoch() + m_restMs);
    requestStop();
}

void GnssReceiver::requestStop()
{
    if (!running()) {
        allowSuspend();
        return;
    }
    if (m_stopping)
        return;
    m_stopping = true;
    holdAwake();
    m_process.closeWriteChannel();
    m_killTimer.start(kStopTimeoutMs);
}

void GnssReceiver::onFinished()
{
    m_killTimer.stop();
    const bool asked = m_stopping;
    m_stopping = false;
    if (m_intervalMs == 0 || (asked && m_wakeAlarm->armed())) {
        allowSuspend();
        return;
    }
    if (asked) {
        begin();
        return;
    }
    m_searchTimer.stop();
    m_settleTimer.stop();
    allowSuspend();
    m_retryMs = m_retryMs == 0 ? m_firstRetryMs
                               : qMin(m_retryMs * 2, kMaxRetryMs);
    qWarning() << "GNSS receiver stopped, trying again in" << m_retryMs << "ms";
    m_retryTimer.start(m_retryMs);
    emit fault(QStringLiteral("gps_receiver_failed"));
}

void GnssReceiver::holdAwake()
{
    if (m_wakeLockDirectory.isEmpty())
        return;
    QString error;
    if (KernelWakeLock::acquire(m_wakeLockDirectory, kWakeLockName,
                                kWakeLockMs, &error))
        m_wakeLockHeld = true;
    else
        qWarning() << "GNSS wake lock not taken:" << error;
}

void GnssReceiver::allowSuspend()
{
    if (!m_wakeLockHeld)
        return;
    m_wakeLockHeld = false;
    QString error;
    if (!KernelWakeLock::release(m_wakeLockDirectory, kWakeLockName, &error))
        qWarning() << "GNSS wake lock not released:" << error;
}
