#ifndef USERLIFECYCLECONTROLLER_H
#define USERLIFECYCLECONTROLLER_H

#include <QObject>
#include <QFileSystemWatcher>
#include <QJsonObject>
#include <QMap>
#include <QString>
#include <QTimer>
#include <QDBusServiceWatcher>
#include <QSet>

#include <atomic>

class UserLifecycleController : public QObject
{
    Q_OBJECT

public:
    explicit UserLifecycleController(
        const QString &stateDir =
            QStringLiteral("/run/bolide/user-lifecycle"),
        QObject *parent = nullptr);

    void start();
    void setActiveProfile(const QString &profileId);
    void setDisplayInputDemand(bool active);
    void setDemand(const QString &kind, bool active,
                   int ttlSeconds = 0);
    void setAlarmPresent(bool present);
    void notePhysicalWakeInput() noexcept;
    void handleSystemWake(bool displayHandled = false);
    bool reassertDisplayOffForWeekStop() const;
    QJsonObject diagnostics() const;
    void evaluateNow();
    // True while a lease other than the user-alarm one is held: powerd's own
    // demands and the lease files other owners write. The alarm kind is left
    // out because the bedtime Power Saver plans around the next alarm time
    // instead of refusing to run while an alarm exists. An unreadable lease
    // counts as held. `ignored` drops powerd's own demands of those kinds.
    bool nonAlarmLeaseActive(const QStringList &ignored = QStringList()) const;

signals:
    void policyStateChanged();
    // A demand turned on or off, including a timed demand running out, or
    // another process wrote or removed a lease file.
    void demandsChanged();

public slots:
    void setDisplayState(const QString &state);

private slots:
    void onStateDirectoryChanged(const QString &path);
    void evaluatePolicy();
    void renewLeases();
    void onTimedAlarmPresentChanged(bool present);
    void onTimedServiceRegistered(const QString &service);
    void onTimedServiceUnregistered(const QString &service);

private:
    bool writeAtomic(const QString &path, const QString &contents) const;
    bool writeLease(const QString &kind, bool active);
    bool writeLeaseFiles();
    void updateLeaseRenewal();
    bool requestWeekIdle();
    bool requestCompat();
    bool leasesClear(QString *vetoReason) const;
    bool validLeaseFile(const QString &path, QString *vetoReason) const;
    bool internalWeekIdleSafe() const;
    QString statusValue(const QString &name) const;
    QMap<QString, QString> parseLines(const QString &path) const;
    void queryTimedAlarmState(bool force = false);
    void queryMceDisplayState();
    void handleMceDisplayResult(
        const QString &displayState, bool completed,
        bool ownerUnavailable, const QString &errorName);
    void finishStartupReconstruction(
        const QString &displayState, bool completed);
    bool ensureStateWatchers();
    void schedulePolicyRetry(int delayMs);
    void observeLastRequestResult();
    bool expectedTimedStopAfterWeek() const;
    bool preStopTimedLossMarkerValid() const;
    bool expectedPreStopTimedLoss() const;
    void reconcileUnavailableTimedAlarm();
    bool readStopLock(
        QString *generation, QString *phase, bool *malformed) const;
    bool validGeneration(const QString &generation) const;
    bool validCommittedGeneration(const QString &generation) const;
    bool validAlarmGeneration(const QString &generation) const;
    bool timedLossMarkerValid(
        const QString &applied, QString *generation,
        QString *phase, QString *alarmGeneration) const;
    bool expectedTimedLossValid(
        QString *generation,
        QString *alarmGeneration = nullptr) const;
    void reconcileStopLock();
    bool writeStopCancel(const QString &generation, const QString &reason);
    bool readAlarmGeneration(
        const QString &path, QString *generation) const;
    bool loadDurableAlarmGeneration(QString *generation) const;
    bool restoreRunAlarmGeneration(const QString &generation);
    bool ensureAlarmGeneration();

    QString m_stateDir;
    QString m_leaseDir;
    QString m_requestPath;
    QString m_varDir;
    QString m_stopLockPath;
    QString m_stopCancelPath;
    QString m_timedExpectedPath;
    QString m_stopInProgressPath;
    QString m_runAlarmGenerationPath;
    QString m_durableAlarmGenerationPath;
    QString m_activeProfileId;
    QString m_lastRequestOperation;
    qint64 m_lastRequestMs;
    qint64 m_lastWeekEvaluationMs;
    bool m_displayKnown;
    bool m_displayOn;
    bool m_displayInputDemand = false;
    bool m_alarmKnown;
    bool m_alarmPresent;
    bool m_timedServiceAvailable;
    bool m_timedQueryPending;
    bool m_alarmStatePreservedForWeek;
    std::atomic<bool> m_systemWakePending;
    bool m_nativeWakeDisplayHandled;
    bool m_leaseStorageReady;
    bool m_started;
    qint64 m_alarmLastVerifiedMs;
    qint64 m_timedQueryLastAttemptMs;
    int m_preservedTimedStops;
    QString m_stopLockGeneration;
    QString m_stopLockPhase;
    QString m_lastCancelGeneration;
    qint64 m_lastCancelMs;
    QString m_stopDecision;
    QString m_alarmGeneration;
    bool m_committedWeekReconstruction;
    bool m_startupReconstructionPending;
    int m_mceQueryAttempts;
    int m_mceRetryCount;
    QString m_mceDecision;
    QMap<QString, bool> m_demands;
    QMap<QString, qint64> m_demandExpiryMs;
    QFileSystemWatcher m_stateWatcher;
    QTimer m_policyRetryTimer;
    QTimer m_leaseTimer;
    QTimer m_mceRetryTimer;
    QDBusServiceWatcher m_timedWatcher;

    static constexpr int REQUEST_TTL_SECONDS = 60;
    static constexpr int LEASE_TTL_SECONDS = 90;
    static constexpr int WEEK_RETRY_DELAY_MS = 30000;
    static constexpr int MCE_RETRY_DELAY_MS = 1000;
    static constexpr int MCE_MAX_QUERY_ATTEMPTS = 5;
    friend class TestUserLifecycle;
};

#endif // USERLIFECYCLECONTROLLER_H
