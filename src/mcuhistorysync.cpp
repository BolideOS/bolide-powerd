#include "mcuhistorysync.h"

#include <QDateTime>
#include <QDebug>
#include <QFileInfo>

namespace {

const char kSource[] = "mcu_hist";
const qint64 kMinEpoch = 1700000000;     // before this the RTC was not set
const qint64 kChunkSeconds = 86400;      // one request covers at most a day
const qint64 kRetentionSeconds = 3 * 86400;
const qint64 kSlackSeconds = 600;        // re-pull the tail an earlier run saw late
const int kMaxAttempts = 3;
const int kFailureBackoffS = 120;

bool parseUInt(const QByteArray &token, qint64 *out)
{
    bool ok = false;
    const qint64 v = token.toLongLong(&ok);
    if (!ok || v < 0)
        return false;
    *out = v;
    return true;
}

// "key=value" -> value, for the fields after the timestamp of an act record.
bool field(const QList<QByteArray> &tokens, const char *key, qint64 *out)
{
    const QByteArray prefix = QByteArray(key) + '=';
    for (const QByteArray &t : tokens) {
        if (t.startsWith(prefix))
            return parseUInt(t.mid(prefix.size()), out);
    }
    return false;
}

QString metricForKind(const QString &kind)
{
    if (kind == QLatin1String("act"))
        return QStringLiteral("steps");
    if (kind == QLatin1String("hr"))
        return QStringLiteral("hr");
    return QStringLiteral("mcu_sleep");
}

} // namespace

namespace McuHistory {

Pull parsePull(const QByteArray &output, const QString &kind,
               qint64 fromSec, qint64 toSec)
{
    Pull pull;
    bool done = false;
    bool errored = false;
    const QByteArray kindUtf8 = kind.toUtf8();
    const QString metric = metricForKind(kind);

    for (const QByteArray &rawLine : output.split('\n')) {
        const QList<QByteArray> t = rawLine.trimmed().split(' ');
        if (t.size() < 2)
            continue;
        if (t[0] == "done") {
            done = done || t[1] == kindUtf8;
            continue;
        }
        if (t[0] == "error") {
            errored = true;
            continue;
        }
        if (t[0] != "rec" || t[1] != kindUtf8 || t.size() < 4)
            continue;

        qint64 ts = 0;
        if (!parseUInt(t[2], &ts) || ts < kMinEpoch) {
            ++pull.rejected;
            continue;
        }
        if (ts < fromSec || ts >= toSec) {
            ++pull.rejected;
            continue;
        }

        HealthStore::Sample s;
        s.ts = ts * 1000;
        s.sourceTs = ts * 1000;
        s.source = QString::fromLatin1(kSource);
        s.metric = metric;
        s.quality = 0;
        s.value = 0;

        if (kind == QLatin1String("act")) {
            qint64 steps = 0, cal = 0, dist = 0, sport = 0, exercise = 0;
            if (!field(t, "steps", &steps) || steps > 1000) {
                ++pull.rejected;
                continue;
            }
            if (steps == 0)
                continue;   // calories only: nothing to count
            field(t, "cal", &cal);
            field(t, "dist", &dist);
            field(t, "sport", &sport);
            field(t, "exercise", &exercise);
            s.value = static_cast<double>(steps);
            s.metadata[QStringLiteral("calories")] = static_cast<double>(cal);
            s.metadata[QStringLiteral("distance_m")] = static_cast<double>(dist);
            s.metadata[QStringLiteral("sport")] = static_cast<double>(sport);
            s.metadata[QStringLiteral("exercise")] = static_cast<double>(exercise);
        } else if (kind == QLatin1String("hr")) {
            qint64 bpm = 0, quality = 0;
            if (t.size() < 5 || !parseUInt(t[3], &bpm) ||
                !parseUInt(t[4], &quality)) {
                ++pull.rejected;
                continue;
            }
            if (bpm == 0)
                continue;   // the sensor had no reading for this slot
            s.value = static_cast<double>(bpm);
            s.quality = (bpm >= 30 && bpm <= 220) ? 0 : 2;
            s.metadata[QStringLiteral("mcu_quality")] = static_cast<double>(quality);
        } else {
            qint64 state = 0;
            if (!parseUInt(t[3], &state) || state > 255) {
                ++pull.rejected;
                continue;
            }
            s.value = static_cast<double>(state);
        }
        pull.samples.append(s);
        ++pull.records;
    }

    pull.complete = done && !errored;
    return pull;
}

} // namespace McuHistory

McuHistorySync::McuHistorySync(HealthStore *store, QObject *parent)
    : QObject(parent)
    , m_store(store)
    , m_program(qEnvironmentVariable("BOLIDE_MCU_LISTEN",
                                     QStringLiteral("/usr/bin/bolide-mcu-listen")))
{
    m_timeout.setSingleShot(true);
    m_retry.setSingleShot(true);
    m_process.setProcessChannelMode(QProcess::ForwardedErrorChannel);
    connect(&m_timeout, &QTimer::timeout, this, &McuHistorySync::onProcessTimeout);
    connect(&m_retry, &QTimer::timeout, this, &McuHistorySync::startProcess);
    connect(&m_process,
            QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
            this, &McuHistorySync::onProcessFinished);
    connect(&m_process, &QProcess::errorOccurred,
            this, &McuHistorySync::onProcessError);
}

QString McuHistorySync::watermarkCategory(const QString &kind)
{
    return QStringLiteral("mcu_") + kind;
}

McuHistorySync::~McuHistorySync()
{
    disconnect(&m_process, nullptr, this, nullptr);
    stopProcess();
}

void McuHistorySync::stopProcess()
{
    m_timeout.stop();
    m_retry.stop();
    m_running = false;
    m_jobs.clear();
    if (m_process.state() != QProcess::NotRunning) {
        m_process.kill();
        m_process.waitForFinished(2000);
    }
}

void McuHistorySync::abort()
{
    if (!m_running)
        return;
    qInfo() << "McuHistorySync: pull stopped, the MCU is wanted elsewhere";
    stopProcess();
    m_lastAttemptMs = 0;
    emit syncFinished(false);
}

bool McuHistorySync::skipPeriod(const QString &kind, qint64 toSec)
{
    const bool enabled = !m_kindFilter || m_kindFilter(kind);
    if (!enabled)
        m_offKinds.insert(kind);
    else if (!m_offKinds.remove(kind))
        return false;
    // Past the slack, so the next pull starts exactly where this one skipped.
    m_store->setSyncWatermark(watermarkCategory(kind),
                              (toSec + kSlackSeconds) * 1000);
    return true;
}

void McuHistorySync::applyKindFilter()
{
    const qint64 nowS = QDateTime::currentSecsSinceEpoch();
    if (!m_store || nowS < kMinEpoch)
        return;
    const bool wasOpen = m_store->isOpen();
    if (!wasOpen && !m_store->open())
        return;
    for (const QString &kind : {QStringLiteral("act"), QStringLiteral("hr"),
                                QStringLiteral("sleep")})
        skipPeriod(kind, nowS - nowS % 60);
    if (!wasOpen)
        m_store->close();
}

bool McuHistorySync::requestSync(const QString &reason)
{
    if (m_running || !m_enabled || !m_store || (m_gate && !m_gate()))
        return false;

    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    const qint64 interval =
        (m_lastFailed ? kFailureBackoffS : m_minIntervalS) * 1000LL;
    if (m_lastAttemptMs > 0 && nowMs - m_lastAttemptMs < interval)
        return false;

    const qint64 nowS = nowMs / 1000;
    if (nowS < kMinEpoch || !QFileInfo(m_program).isExecutable())
        return false;

    const bool wasOpen = m_store->isOpen();
    if (!wasOpen && !m_store->open())
        return false;

    // Complete minutes only: the MCU's current minute is still being written
    // and SensorFW keeps counting it.
    const qint64 toSec = nowS - nowS % 60;
    m_jobs.clear();
    for (const QString &kind : {QStringLiteral("act"), QStringLiteral("hr"),
                                QStringLiteral("sleep")}) {
        if (skipPeriod(kind, toSec))
            continue;
        const qint64 watermark =
            m_store->syncWatermark(watermarkCategory(kind)) / 1000;
        qint64 from = watermark > 0 ? watermark - kSlackSeconds
                                    : nowS - kRetentionSeconds;
        from = qMax(from, nowS - kRetentionSeconds);
        from -= from % 60;
        for (qint64 start = from; toSec - start >= 60; start += kChunkSeconds) {
            Job job;
            job.kind = kind;
            job.fromSec = start;
            job.toSec = qMin(start + kChunkSeconds, toSec);
            m_jobs.append(job);
        }
    }
    if (!wasOpen)
        m_store->close();
    if (m_jobs.isEmpty())
        return false;

    m_running = true;
    m_gotData = false;
    m_reason = reason;
    m_lastAttemptMs = nowMs;
    m_attempt = 0;
    qInfo() << "McuHistorySync: pull" << m_jobs.size() << "range(s), reason" << reason;
    startNextJob();
    return true;
}

void McuHistorySync::startNextJob()
{
    if (m_jobs.isEmpty()) {
        finish(true);
        return;
    }
    m_attempt = 0;
    startProcess();
}

void McuHistorySync::startProcess()
{
    if (m_gate && !m_gate()) {
        abort();
        return;
    }
    const Job &job = m_jobs.first();
    m_timeout.start(m_processTimeoutMs);
    m_process.start(m_program,
                    {QStringLiteral("hist"), job.kind,
                     QString::number(job.fromSec), QString::number(job.toSec),
                     QStringLiteral("-v")});
}

void McuHistorySync::onProcessTimeout()
{
    if (m_process.state() == QProcess::NotRunning)
        return;
    qWarning() << "McuHistorySync: bolide-mcu-listen timed out";
    // finished() delivers the retry decision.
    m_process.kill();
}

void McuHistorySync::onProcessError(QProcess::ProcessError error)
{
    if (error != QProcess::FailedToStart)
        return;
    m_timeout.stop();
    jobFailed(QStringLiteral("cannot start %1").arg(m_program), false);
}

void McuHistorySync::onProcessFinished(int exitCode, QProcess::ExitStatus status)
{
    m_timeout.stop();
    if (!m_running || m_jobs.isEmpty())
        return;

    const Job job = m_jobs.first();
    const McuHistory::Pull pull = McuHistory::parsePull(
        m_process.readAllStandardOutput(), job.kind, job.fromSec, job.toSec);
    if (status != QProcess::NormalExit || exitCode != 0 || !pull.complete) {
        // 5: another client owns the MCU listener slot; 8: the MCU did not
        // answer (it drops about one request in twenty).
        jobFailed(QStringLiteral("%1 %2 exit %3").arg(job.kind)
                      .arg(status == QProcess::NormalExit ? QStringLiteral("rc")
                                                          : QStringLiteral("crash"))
                      .arg(exitCode),
                  true);
        return;
    }

    const bool wasOpen = m_store->isOpen();
    if (!wasOpen && !m_store->open()) {
        jobFailed(QStringLiteral("health store unavailable"), false);
        return;
    }
    bool ok = true;
    if (!pull.samples.isEmpty()) {
        const HealthStore::McuRangeResult r = m_store->importMcuRange(
            job.kind, job.fromSec * 1000, job.toSec * 1000, pull.samples);
        ok = r.ok;
        if (ok) {
            qInfo() << "McuHistorySync:" << job.kind << "imported" << r.inserted
                    << "superseded" << r.superseded
                    << "gaps resolved" << r.gapsResolved;
            m_gotData = true;
            emit dataImported(metricForKind(job.kind));
        }
    }
    if (ok)
        ok = m_store->setSyncWatermark(watermarkCategory(job.kind),
                                       job.toSec * 1000);
    if (!wasOpen)
        m_store->close();
    if (!ok) {
        jobFailed(QStringLiteral("store write failed"), false);
        return;
    }

    m_jobs.removeFirst();
    startNextJob();
}

void McuHistorySync::jobFailed(const QString &why, bool retryable)
{
    qWarning() << "McuHistorySync:" << why << "attempt" << (m_attempt + 1);
    if (retryable && ++m_attempt < kMaxAttempts) {
        m_retry.start(m_retryDelayMs);
        return;
    }
    finish(false);
}

void McuHistorySync::finish(bool ok)
{
    m_timeout.stop();
    m_retry.stop();
    m_jobs.clear();
    m_running = false;
    m_lastFailed = !ok;
    if (ok)
        m_lastSuccessMs = QDateTime::currentMSecsSinceEpoch();
    emit syncFinished(ok);
}
