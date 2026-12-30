#ifndef GNSSRECEIVER_H
#define GNSSRECEIVER_H

#include <QByteArray>
#include <QElapsedTimer>
#include <QObject>
#include <QProcess>
#include <QString>
#include <QTimer>

class BandTimer;

// Runs bolide-gnss, the client of the GNSS HAL, while a position is wanted.
//
// Up to one second the receiver stays on. With a longer interval it is on only
// until it has a good fix, then off until the next one is due; a wake-up alarm
// brings the system back if it suspended in between. A place without a sky view
// makes the pauses longer, so the receiver does not search all day.
//
// The CPU stays out of suspend while the receiver runs: the wake lock is timed
// and renewed by the satellite reports, so a hung helper cannot hold it.
class GnssReceiver : public QObject
{
    Q_OBJECT

public:
    explicit GnssReceiver(QObject *parent = nullptr);
    ~GnssReceiver() override;

    // 0 turns the receiver off.
    void setInterval(int intervalMs);
    int interval() const { return m_intervalMs; }
    bool running() const { return m_process.state() != QProcess::NotRunning; }

    // Directory of the kernel wake_lock files; empty (the default) disables it.
    void setWakeLockDirectory(const QString &directory)
    {
        m_wakeLockDirectory = directory;
    }

signals:
    void fix(double latitude, double longitude, double altitude,
             double accuracy);
    void fault(const QString &reason);

private slots:
    void begin();
    void onOutput();
    void onFinished();
    void onSearchLimit();

private:
    friend class TestGnssReceiver;

    bool continuous() const { return m_intervalMs <= 1000; }
    void parseLine(const QByteArray &line);
    void requestStop();
    void restAfterSearch(bool found);
    void holdAwake();
    void allowSuspend();

    QString m_program;
    QString m_wakeLockDirectory;
    bool m_wakeLockHeld = false;
    int m_intervalMs = 0;
    bool m_stopping = false;
    bool m_hadFix = false;
    QByteArray m_satellites;
    QElapsedTimer m_searchClock;
    int m_restMs = 0;
    int m_retryMs = 0;
    QProcess m_process;
    QByteArray m_buffer;
    QTimer m_killTimer;
    QTimer m_retryTimer;
    QTimer m_searchTimer;
    QTimer m_settleTimer;
    BandTimer *m_wakeAlarm;

    int m_firstSearchLimitMs = 5 * 60 * 1000;
    int m_searchLimitMs = 60 * 1000;
    int m_settleMs = 8000;
    int m_firstRetryMs = 5000;
};

#endif // GNSSRECEIVER_H
