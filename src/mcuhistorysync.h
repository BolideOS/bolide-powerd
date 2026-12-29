#ifndef MCUHISTORYSYNC_H
#define MCUHISTORYSYNC_H

#include <functional>

#include <QObject>
#include <QProcess>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QVector>

#include "healthstore.h"

// The sensor-hub MCU keeps the day's activity, heart-rate and sleep history
// (about three days) and keeps recording while the AP is suspended or powered
// off in BAND. This pulls that history into the health store.
//
// The pull is done by bolide-mcu-listen, a binder client of deamonserver that
// owns the single MCU listener slot (domain 100); only one run may exist at a
// time. The history is requested range by range and is read-only: nothing is
// consumed from the MCU.
namespace McuHistory {

struct Pull {
    bool complete = false;  // the "done" line arrived and no line reported an error
    int records = 0;        // records accepted into samples
    int rejected = 0;       // records dropped: outside the range or implausible
    QVector<HealthStore::Sample> samples;
};

// Parses the "rec ..." and "done ..." lines of `bolide-mcu-listen hist KIND`.
// Only records of complete minutes inside [fromSec, toSec) are kept.
//   act   -> "steps" samples (minutes with steps), calories/distance in metadata
//   hr    -> "hr" samples (bpm 30..220 is quality 0, the MCU quality is kept)
//   sleep -> "mcu_sleep" samples, the raw per-minute state (its meaning is
//            not decoded, so nothing reads it yet)
Pull parsePull(const QByteArray &output, const QString &kind,
               qint64 fromSec, qint64 toSec);

} // namespace McuHistory

class McuHistorySync : public QObject
{
    Q_OBJECT

public:
    explicit McuHistorySync(HealthStore *store, QObject *parent = nullptr);
    ~McuHistorySync() override;

    void setProgram(const QString &path) { m_program = path; }
    void setMinIntervalSeconds(int seconds) { m_minIntervalS = seconds; }
    void setRetryDelayMs(int ms) { m_retryDelayMs = ms; }
    void setProcessTimeoutMs(int ms) { m_processTimeoutMs = ms; }
    void setEnabled(bool on) { m_enabled = on; }
    // A pull only starts while this returns true (BAND entry owns the MCU).
    void setGate(std::function<bool()> gate) { m_gate = std::move(gate); }
    // Whether the user records this kind. What was recorded while it was off
    // is never imported: the watermark moves past it.
    void setKindFilter(std::function<bool(const QString &kind)> filter)
    {
        m_kindFilter = std::move(filter);
    }
    // Moves the watermarks of switched-off kinds now, so that switching one off
    // and on again between two pulls still skips that period.
    void applyKindFilter();
    // Stops a running pull without counting it as a failure.
    void abort();

    bool running() const { return m_running; }
    qint64 lastSuccessMs() const { return m_lastSuccessMs; }

    // Starts a pull unless one runs or the last attempt is too recent. Cheap to
    // call from any trigger; returns whether a pull started.
    bool requestSync(const QString &reason);

signals:
    // Emitted once per metric ("steps", "hr", "mcu_sleep") that gained rows.
    void dataImported(const QString &metric);
    void syncFinished(bool ok);

private slots:
    void onProcessFinished(int exitCode, QProcess::ExitStatus status);
    void onProcessError(QProcess::ProcessError error);
    void onProcessTimeout();

private:
    struct Job {
        QString kind;
        qint64 fromSec = 0;
        qint64 toSec = 0;
    };

    void startNextJob();
    void startProcess();
    void jobFailed(const QString &why, bool retryable);
    void finish(bool ok);
    void stopProcess();
    // True when this kind's history up to toSec must not be imported.
    bool skipPeriod(const QString &kind, qint64 toSec);
    static QString watermarkCategory(const QString &kind);

    HealthStore *m_store;
    QString m_program;
    QProcess m_process;
    QTimer m_timeout;
    QTimer m_retry;
    QVector<Job> m_jobs;
    int m_attempt = 0;
    bool m_running = false;
    bool m_gotData = false;
    QString m_reason;
    qint64 m_lastAttemptMs = 0;
    qint64 m_lastSuccessMs = 0;
    int m_minIntervalS = 300;
    int m_retryDelayMs = 20000;
    int m_processTimeoutMs = 90000;
    bool m_lastFailed = false;
    bool m_enabled = true;
    std::function<bool()> m_gate;
    std::function<bool(const QString &kind)> m_kindFilter;
    QSet<QString> m_offKinds;
};

#endif // MCUHISTORYSYNC_H
