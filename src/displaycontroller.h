#ifndef DISPLAYCONTROLLER_H
#define DISPLAYCONTROLLER_H

#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QSet>
#include <QTimer>

#include <atomic>
#include <functional>

#include "profilemodel.h"

class BatteryMonitor;
class DisplayBackend;
class SubsystemController;

class DisplayController : public QObject
{
    Q_OBJECT

public:
    explicit DisplayController(
        DisplayBackend *backend, SubsystemController *subsystems,
        BatteryMonitor *battery = nullptr, QObject *parent = nullptr);

    void start();
    void refresh();

    quint64 applyProfilePolicy(
        const SystemConfig &config, const QString &profileId);
    quint64 setPolicy(const QJsonObject &policy);
    quint64 requestDisplayState(bool on);
    bool handlePhysicalButtonInput(
        qint64 physicalInputMonotonicNs,
        qint64 lifecycleRequestMonotonicNs = 0);
    // A button that opens something: lights a dark panel and keeps a lit one
    // lit. Returns whether the panel has to be lit.
    bool wakeForButton(
        qint64 physicalInputMonotonicNs,
        qint64 lifecycleRequestMonotonicNs = 0);
    void noteUserInteraction();
    // Pointer contact edges from the input thread. A stationary held finger
    // produces no events, so an active contact defers the inactivity blank.
    void noteTouchContact(bool down);
    void notePhysicalWakeInput(
        qint64 physicalInputMonotonicNs,
        qint64 lifecycleRequestMonotonicNs = 0);
    quint64 acquireInputLease(
        const QString &owner, const QString &purpose, int ttlMs);
    quint64 renewInputLease(
        const QString &owner, const QString &leaseId, int ttlMs);
    quint64 releaseInputLease(
        const QString &owner, const QString &leaseId);

    // False once the lease was released or its time ran out.
    bool holdsInputLease(const QString &leaseId) const;

    bool available() const;
    bool displayOn() const;
    QString displayState() const;
    QJsonObject state() const;
    QString stateJson() const;
    QJsonObject diagnostics() const;

    // The idle timeout before the panel blanks with no interaction leases
    // held, in milliseconds. Persisted so the choice survives a restart.
    // Defaults to the native 7 s timeout.
    static QList<int> inactivityTimeoutChoicesMs();
    void setInactivityTimeoutStatePath(const QString &path);
    int inactivityTimeoutMs() const { return m_inactivityTimeoutMs; }
    bool setInactivityTimeoutMs(int ms);

    // Gestures that light a dark panel on the native backend. They are the
    // user's own choice for every profile, kept in a file and off until asked
    // for. Each one costs idle power: a tap needs the touch controller to keep
    // scanning, a tilt the wrist sensor.
    enum class WakeGesture { Tap, Tilt };
    void setWakeGestureStatePath(const QString &path);
    // Safe to call from the input thread.
    bool wakeGestureEnabled(WakeGesture gesture) const;
    // Lights the panel for an enabled gesture. False when the gesture is off
    // or the panel is already lit, so it never turns anything off.
    bool handleWakeGesture(
        WakeGesture gesture, qint64 inputMonotonicNs,
        qint64 lifecycleRequestMonotonicNs = 0);

signals:
    void operationFinished(quint64 operationId,
                           const QJsonObject &result);
    void stateChanged(const QJsonObject &state);
    void displayStateChanged(const QString &state);
    void displayKnownChanged(bool known);
    void physicalButtonBlankedDisplay();
    void wakeGesturesChanged();
    // Emitted before the backend is asked to light the display.
    void displayOnRequested();

private slots:
    void onBackendAvailabilityChanged(bool available);
    void onBackendOperationFinished(
        quint64 requestId, bool success, const QVariant &value,
        const QString &error);
    void onBackendDisplayStateChanged(const QString &state);
    void onBackendConfigChanged(const QString &key, const QVariant &value);
    void onSubsystemStateChanged(
        const QString &subsystem, const QString &state,
        const QString &reason);
    void onSubsystemTransitionChanged(
        bool transitioning, const QString &reason);
    void onSubsystemRequirementsApplied(const QString &owner);
    void onOperationTimeout();
    void onOperationDeadline(quint64 operationId);
    void onLeaseExpiryTimer();
    void onRetryTimer();
    void onInitialQueryRetry();
    void onNativeInactivityTimeout();
    void onBlankWatchdog();

private:
    enum class OperationType {
        Policy,
        Display,
        AcquireLease,
        RenewLease,
        ReleaseLease,
        ExpireLease,
        Reconcile
    };

    enum class BackendCallKind {
        InitialDisplay,
        InitialConfig,
        ConfigSet,
        ConfigReadback,
        DisplaySet,
        DisplayReadback,
        DisplayProbe
    };

    struct BackendCall {
        quint64 requestId = 0;
        BackendCallKind kind = BackendCallKind::InitialDisplay;
        quint64 serviceGeneration = 0;
        quint64 snapshotGeneration = 0;
        quint64 operationId = 0;
        QString key;
        QVariant expected;
        int readbackAttempt = 0;
    };

    struct Policy {
        bool aodEnabled = false;
        bool tiltEnabled = false;
        bool tapEnabled = false;
        QString blankPolicy = QStringLiteral("profile");
    };

    struct PolicyPatch {
        bool hasAod = false;
        bool aodEnabled = false;
        bool hasTilt = false;
        bool tiltEnabled = false;
        bool hasTap = false;
        bool tapEnabled = false;
        bool hasBlank = false;
        QString blankPolicy = QStringLiteral("profile");
    };

    struct Operation {
        quint64 id = 0;
        OperationType type = OperationType::Reconcile;
        PolicyPatch policy;
        bool displayOn = false;
        bool physicalOff = false;
        // Blank decided by the inactivity timer; touch input may cancel it
        // until the panel request is issued.
        bool inactivityBlank = false;
        QString owner;
        QString purpose;
        QString leaseId;
        int ttlMs = 0;
        bool internal = false;
        qint64 startedAtMs = 0;
        qint64 enqueuedAtMs = 0;
        QString pendingDisplayTarget;
        qint64 physicalInputMonotonicNs = 0;
        qint64 lifecycleRequestMonotonicNs = 0;
    };

    struct Lease {
        QString id;
        QString owner;
        QString purpose;
        int ttlMs = 0;
        qint64 expiresAtMs = 0;
        qint64 createdAtMs = 0;
    };

    struct TouchDiagnostics {
        QString state = QStringLiteral("unknown");
        QString reason = QStringLiteral("not-requested");
        QString hardwareState = QStringLiteral("unknown");
        QString hardwareReason = QStringLiteral("not-requested");
        QString sleepStatus = QStringLiteral("unknown");
        QString gesture = QStringLiteral("unknown");
        qint64 verifiedAtMs = 0;
    };

    quint64 enqueueOperation(
        const Operation &operation, bool startImmediately = false);
    static int operationTimeoutMs(const Operation &operation);
    quint64 rejectOperation(
        OperationType type, const QString &owner,
        const QString &purpose, const QString &error,
        bool retryable = false);
    QJsonObject resultBase(
        const QString &outcome, const QString &error = QString()) const;
    void beginNextOperation();
    void continueWork();
    void continueOperation(const Operation &operation);
    void completeCurrentOperation(
        const QJsonObject &extra = QJsonObject());
    void failCurrentOperation(
        const QString &error, bool retryable, bool rejected = false);
    void scheduleRecovery(const QString &reason);
    void reconcileBackground();
    void refreshInitialSnapshot();
    void issueInitialDisplayQuery();
    void issueInitialConfigQuery(const QString &key);
    void completeInitialQuery(const BackendCall &call);
    void finishConfigRead(
        const BackendCall &call, const QVariant &value);
    bool applyConfigValue(
        const QString &key, const QVariant &value,
        QString *error);
    bool applyDisplayState(const QString &state, QString *error);
    void issueConfigWrite(
        quint64 operationId, const QString &key,
        const QVariant &value);
    void issueConfigReadback(
        const BackendCall &setCall, const QVariant &value);
    void issueDisplayRequest(
        quint64 operationId, const QString &state);
    void issueDisplayReadback(quint64 operationId, const QString &target,
                              int attempt = 0);
    void scheduleDisplayReadback(const BackendCall &call);
    void issueDisplayProbe();
    bool backendCallInFlight() const;
    bool supportsInputPolicy() const;
    bool supportsDisplayLeases() const;
    bool supportsTouchControl() const;
    bool policySupported(const PolicyPatch &patch) const;
    QString backendError(const QString &suffix) const;
    void invalidateDisplayObservation();
    bool snapshotReady() const;
    bool policyPatchValid(const QJsonObject &policy,
                          PolicyPatch *patch, QString *error) const;
    void applyRequestedPatch(const PolicyPatch &patch);
    bool policySatisfied(const Operation &operation) const;
    bool desiredStateApplied() const;
    QString effectiveBlankPolicy(const Operation &operation) const;
    bool touchRequired(const Operation &operation) const;
    bool touchStateApplied(bool active) const;
    bool ensureTouchState(bool active, const Operation &operation);
    bool ensureDisplayState(bool on, const Operation &operation);
    QString targetDisplayState(bool on) const;
    bool displayStateMatches(bool on) const;
    bool displayTargetMatches(const QString &target) const;
    bool currentTouchFaultRetryable(QString *reason) const;
    void updateTouchDiagnostics();
    QString leaseId() const;
    bool validTtl(int ttlMs) const;
    bool anyLeaseExcept(const QString &leaseId) const;
    void insertLease(
        const QString &id, const QString &owner,
        const QString &purpose, int ttlMs);
    bool removeLease(const QString &id);
    void refreshLeaseExpiryTimer();
    void queueExpiredLeases();
    QJsonArray leaseDiagnostics() const;
    QJsonObject policyDiagnostics(
        const Policy &policy) const;
    QJsonObject touchDiagnosticsJson() const;
    QString status() const;
    void publishState(bool force = false);
    void scheduleNativeInactivity();
    bool cancelPendingInactivityBlank();
    void setBlankOwed(bool owed);
    void timePanelAfterLease();
    void armBlankWatchdog(int delayMs = 0);
    void markStateUnknown(const QString &reason);
    void markStateFault(const QString &reason, bool retryable);
    void clearFaultIfApplied();
    void loadInactivityTimeout();
    bool ownsWakeGestures() const;
    void loadWakeGestures();
    bool saveWakeGestures(bool tap, bool tilt);
    quint64 setWakeGestures(const PolicyPatch &patch);

    DisplayBackend *m_backend;
    SubsystemController *m_subsystems;
    BatteryMonitor *m_battery;
    Policy m_appliedPolicy;
    Policy m_requestedPolicy;
    bool m_policyAodKnown;
    bool m_policyTiltKnown;
    bool m_policyTapKnown;
    bool m_policyBlankKnown;
    QString m_rawDisplayState;
    QString m_appliedDisplayState;
    bool m_displayKnown;
    bool m_backendAvailable;
    bool m_started;
    bool m_nativeInactivityArmed;
    quint64 m_serviceGeneration;
    quint64 m_snapshotGeneration;
    int m_initialQueriesPending;
    bool m_initialQueryFailed;
    int m_refreshAttempts;
    quint64 m_nextOperationId;
    quint64 m_currentOperationId;
    QHash<quint64, BackendCall> m_backendCalls;
    QHash<quint64, Operation> m_operations;
    QList<quint64> m_operationQueue;
    QHash<QString, Lease> m_leases;
    TouchDiagnostics m_touchDiagnostics;
    QString m_fault;
    QString m_unknownReason;
    bool m_faultRetryable;
    bool m_requestedPolicyKnown;
    QString m_lastPublishedJson;
    qint64 m_generation;
    QTimer m_operationTimer;
    QTimer m_leaseExpiryTimer;
    QTimer m_retryTimer;
    QTimer m_initialQueryRetryTimer;
    QTimer m_nativeInactivityTimer;
    QTimer m_blankWatchdogTimer;
    bool m_blankOwed;
    int m_blankRetries;
    int m_blankReissues;
    int m_blankFailures;
    int m_blankCancels = 0;
    // Wall-clock time a physical key-off last started; lets lifecycle
    // transactions issued before it drop their stale display-on restore.
    qint64 m_lastPhysicalOffUnixMs = 0;
    QString m_lastBlankFailure;
    bool m_recoveryQueued;
    bool m_touchContactDown = false;
    qint64 m_touchContactSinceNs = 0;
    // Sets easy-wake in-process before a panel blank. Replaced by tests.
    std::function<bool(bool easyWake, QString *reason)> m_touchQuiesce;
    // Persisted inactivity timeout; defaults to the native 7 s timeout until
    // loaded from (or changed and saved to) m_inactivityTimeoutStatePath.
    int m_inactivityTimeoutMs;
    QString m_inactivityTimeoutStatePath;
    std::atomic<bool> m_tapToWake{false};
    std::atomic<bool> m_tiltToWake{false};
    QString m_wakeGestureStatePath;
    friend class TestDisplayController;
};

#endif // DISPLAYCONTROLLER_H
