#ifndef SUBSYSTEMCONTROLLER_H
#define SUBSYSTEMCONTROLLER_H

#include <QObject>
#include <QMap>
#include <QSet>
#include <QStringList>
#include <QTimer>
#include <QJsonObject>
#include <thread>
#include <atomic>

class SubsystemCommandRunner
{
public:
    struct Result {
        bool success = false;
        int exitCode = -1;
        QString output;
        QString error;
    };

    virtual ~SubsystemCommandRunner() = default;
    virtual Result run(const QString &program, const QStringList &arguments,
                       int timeoutMs) = 0;
    virtual int jobPollIntervalMs() const { return 0; }
    virtual int jobDeadlineMs() const { return 1000; }
};

class ProcessSubsystemCommandRunner : public SubsystemCommandRunner
{
public:
    Result run(const QString &program, const QStringList &arguments,
               int timeoutMs) override;
    int jobPollIntervalMs() const override { return 250; }
    int jobDeadlineMs() const override { return 120000; }
};

class SubsystemController : public QObject
{
    Q_OBJECT

public:
    struct State {
        QString value = QStringLiteral("unknown");
        QString reason = QStringLiteral("not-requested");
        QString hardwareValue = QStringLiteral("unknown");
        QString hardwareReason = QStringLiteral("not-requested");
        QString touchSleepStatus = QStringLiteral("unknown");
        QString touchGesture = QStringLiteral("unknown");
        qint64 verifiedAtMs = 0;
    };

    explicit SubsystemController(QObject *parent = nullptr);
    explicit SubsystemController(SubsystemCommandRunner *runner,
                                 QObject *parent = nullptr);
    SubsystemController(
        SubsystemCommandRunner *runner, bool asyncTransactions,
        QObject *parent = nullptr);
    ~SubsystemController() override;

    bool setRequirements(const QString &owner,
                         const QSet<QString> &subsystems,
                         const QString &reason);
    bool requestRequirements(const QString &owner,
                             const QSet<QString> &subsystems,
                             const QString &reason);
    bool clearRequirements(const QString &owner, const QString &reason);
    // Drops every owner's demand for `subsystems`, except the exempt owner's
    // (airplane mode: policy cannot hold a radio on, the user still can).
    // Dropped demand is remembered and restored when the denial is lifted.
    void setDeniedSubsystems(const QSet<QString> &subsystems,
                             const QString &exemptOwner);
    // Restore the last committed owner set after a caller rejects preflight.
    void cancelPendingRequirements(const QString &owner,
                                   const QString &reason);
    bool retryPending();
    void requestStateRefresh(const QString &subsystem);
    void requestShutdown();
    // The native display controller sets the touch controller's sleep mode
    // itself and nobody asks for the touch subsystem. Its helper can only
    // work with the panel lit and would take a controller left listening for
    // a tap for a fault, so transactions then skip it.
    void setTouchOwnedByDisplay(bool owned) { m_touchOwnedByDisplay = owned; }

    bool isApplied(const QString &owner, const QString &subsystem) const;
    bool isRequirementsApplied(
        const QString &owner, const QSet<QString> &subsystems) const;
    bool hasPendingRequirements(const QString &owner) const;
    // True while an owner other than `exceptOwners` wants `subsystem`.
    bool isRequiredByOther(const QString &subsystem,
                           const QStringList &exceptOwners) const;
    bool isActive(const QString &subsystem) const;
    bool isTransitioning() const
    {
        return m_transitioning || m_asyncKickTimer.isActive();
    }
    bool isInitialized() const { return m_initialized; }
    bool usesAsyncTransactions() const {
        return m_asyncTransactions;
    }
    State state(const QString &subsystem) const;
    QJsonObject diagnostics() const;

    static const QStringList &knownSubsystems();
    static bool validSubsystem(const QString &subsystem);
    static bool isPermanentStartFailure(const QString &reason);

signals:
    void subsystemStateChanged(const QString &subsystem,
                               const QString &state,
                               const QString &reason);
    void transitionFailed(const QString &subsystem,
                          const QString &reason);
    void transitionStateChanged(bool transitioning, const QString &reason);
    void initializationComplete(bool success);
    void requirementsApplied(const QString &owner);

private slots:
    void retryPendingTransactions();
    void beginAsyncRequirements();

private:
    bool applyRequirements(const QString &owner,
                           const QSet<QString> &subsystems,
                           const QString &reason);
    bool startSubsystem(const QString &subsystem);
    bool stopSubsystem(const QString &subsystem);
    State readState(const QString &subsystem);
    void pruneSettledOwners();
    QSet<QString> appliedUnion() const;
    QSet<QString> desiredUnion() const;
    QSet<QString> withoutDenied(const QString &owner,
                                const QSet<QString> &subsystems) const;
    void refreshState(const QString &subsystem);
    bool rollbackStart(const QStringList &started, const QStringList &stopped);
    void recordFailure(const QString &owner,
                       const QString &subsystem,
                       const QString &reason);

    SubsystemCommandRunner *m_runner;
    bool m_ownsRunner;
    bool m_asyncTransactions;
    std::atomic<bool> m_shutdownRequested;
    QMap<QString, QSet<QString>> m_intendedRequirements;
    QMap<QString, QSet<QString>> m_appliedRequirements;
    // What each owner asked for before the denied-subsystem filter.
    QMap<QString, QSet<QString>> m_requestedRequirements;
    QSet<QString> m_deniedSubsystems;
    QString m_deniedExemptOwner;
    QMap<QString, State> m_states;
    QMap<QString, QString> m_ownerReasons;
    QString m_lastError;
    QTimer m_retryTimer;
    QTimer m_asyncKickTimer;
    std::thread *m_asyncThread;
    std::thread *m_stateRefreshThread;
    QString m_stateRefreshSubsystem;
    bool m_transitioning;
    bool m_initialized;
    bool m_initializationRequested;
    bool m_sensorStartupResetPending;
    bool m_touchOwnedByDisplay = false;
    int m_asyncAttemptCount;
    QMap<QString, QSet<QString>> m_asyncSnapshot;

    struct AsyncResult;
    void handleAsyncResult(const AsyncResult &result);
    void handleStateRefreshResult(
        const QString &subsystem, const State &state);
    void queueAsyncRequirements();
    static constexpr int MAX_ASYNC_REQUIREMENTS_ATTEMPTS = 5;
    QMap<QString, State> trustedObservations(
        const QMap<QString, QSet<QString>> &requirements) const;
    // Subsystems present in `trusted` reuse that observation, no probe.
    static AsyncResult executeAsyncRequirements(
        const QMap<QString, QSet<QString>> &requirements,
        SubsystemCommandRunner &runner,
        bool resetSensors, bool touchOnly,
        const std::atomic<bool> *shutdownRequested = nullptr,
        const QMap<QString, State> &trusted =
            QMap<QString, State>());
    friend class TestDisplayController;
    friend class TestSubsystems;
};

#endif // SUBSYSTEMCONTROLLER_H
