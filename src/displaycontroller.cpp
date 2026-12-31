#include "displaycontroller.h"

#include "batterymonitor.h"
#include "displaybackend.h"
#include "monotonic.h"
#include "subsystemcontroller.h"
#include "touchquiesce.h"

#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSaveFile>
#include <QUuid>
#include <algorithm>
#include <climits>

namespace {

const auto kAod = QStringLiteral("aod");
const auto kTilt = QStringLiteral("tilt");
const auto kTap = QStringLiteral("tap");
const auto kBlank = QStringLiteral("blank");
const auto kTouchOwner = QStringLiteral("display-input");

constexpr int kMinLeaseTtlMs = 1000;
constexpr int kMaxLeaseTtlMs = 300000;
constexpr int kOperationTimeoutMs = 4000;
constexpr int kDisplayOperationTimeoutMs = 12000;
// The in-process touch quiesce lets the key blank the panel at once. Without
// it (IC asleep, node missing) the touch stop runs first, as it always did,
// and the blank waits this long for it, because the controller ignores the
// easy-wake write once it sleeps with the panel.
constexpr int kPhysicalOffGraceMs = 1200;
constexpr int kTouchJobWaitMs = 3000;
constexpr int kTouchLeaseTimeoutMs = 12000;
constexpr int kInternalOperationTimeoutMs = 120000;
// A blank that cannot finish in this time is retried by the blank watchdog.
constexpr int kInternalDisplayOperationTimeoutMs = 30000;
constexpr int kRecoveryDelayMs = 2000;
// Default screen-off timeout, and the choices offered for it. Keep in step
// with DisplayUi.timeoutChoicesMs in bolide-shell.
constexpr int kDefaultInactivityTimeoutMs = 7000;
const int kInactivityTimeoutChoicesMs[] = {
    5000, 7000, 15000, 30000, 60000, 120000, 300000};
constexpr int kNativeInactivityRetryMs = 1000;
// A finger resting on the panel (press-and-hold) keeps the display on, but
// never longer than this after the contact began, so a stuck or stray
// contact cannot hold the panel lit.
constexpr qint64 kHeldContactMaxMs = 20000;
// The inactivity timer is single-shot and a blank can fail after the arm flag
// is cleared. This watchdog runs only while the panel is on and guarantees a
// verified blank is eventually reached instead of leaving the panel lit.
constexpr int kBlankWatchdogBaseMs = 3000;
constexpr int kBlankWatchdogMaxMs = 30000;
constexpr int kBlankWatchdogBackendDownMs = 10000;
constexpr int kDisplayReadbackDelaysMs[] = {250, 500, 1000, 2000};

bool exactTouchActive(const SubsystemController::State &state)
{
    return state.value == QLatin1String("active") &&
        state.reason == QLatin1String("easy-wake-ready") &&
        state.hardwareValue == QLatin1String("active") &&
        state.hardwareReason == QLatin1String("easy-wake-enabled");
}

bool exactTouchInactive(const SubsystemController::State &state)
{
    return state.value == QLatin1String("inactive") &&
        state.reason ==
            QLatin1String("consumers-stopped-hardware-stopped") &&
        state.hardwareValue == QLatin1String("inactive") &&
        state.hardwareReason == QLatin1String("stopped");
}

} // namespace

DisplayController::DisplayController(
    DisplayBackend *backend, SubsystemController *subsystems,
    BatteryMonitor *battery, QObject *parent)
    : QObject(parent)
    , m_backend(backend)
    , m_subsystems(subsystems)
    , m_battery(battery)
    , m_policyAodKnown(false)
    , m_policyTiltKnown(false)
    , m_policyTapKnown(false)
    , m_policyBlankKnown(false)
    , m_appliedDisplayState(QStringLiteral("unknown"))
    , m_displayKnown(false)
    , m_backendAvailable(backend && backend->available())
    , m_started(false)
    , m_nativeInactivityArmed(false)
    , m_serviceGeneration(0)
    , m_snapshotGeneration(0)
    , m_initialQueriesPending(0)
    , m_initialQueryFailed(false)
    , m_refreshAttempts(0)
    , m_nextOperationId(0)
    , m_currentOperationId(0)
    , m_faultRetryable(false)
    , m_requestedPolicyKnown(false)
    , m_generation(0)
    , m_operationTimer(this)
    , m_leaseExpiryTimer(this)
    , m_retryTimer(this)
    , m_initialQueryRetryTimer(this)
    , m_nativeInactivityTimer(this)
    , m_blankWatchdogTimer(this)
    , m_blankOwed(false)
    , m_blankRetries(0)
    , m_blankReissues(0)
    , m_blankFailures(0)
    , m_recoveryQueued(false)
    , m_touchQuiesce([](QString *reason) {
          return TouchQuiesce::disableEasyWake(reason);
      })
    , m_inactivityTimeoutMs(kDefaultInactivityTimeoutMs)
{
    connect(&m_operationTimer, &QTimer::timeout,
            this, &DisplayController::onOperationTimeout);
    m_leaseExpiryTimer.setSingleShot(true);
    m_leaseExpiryTimer.setTimerType(Qt::CoarseTimer);
    connect(&m_leaseExpiryTimer, &QTimer::timeout,
            this, &DisplayController::onLeaseExpiryTimer);
    m_retryTimer.setSingleShot(true);
    m_retryTimer.setInterval(kRecoveryDelayMs);
    connect(&m_retryTimer, &QTimer::timeout,
            this, &DisplayController::onRetryTimer);
    m_initialQueryRetryTimer.setSingleShot(true);
    m_initialQueryRetryTimer.setInterval(1000);
    connect(&m_initialQueryRetryTimer, &QTimer::timeout,
            this, &DisplayController::onInitialQueryRetry);
    m_nativeInactivityTimer.setSingleShot(true);
    m_nativeInactivityTimer.setTimerType(Qt::CoarseTimer);
    connect(&m_nativeInactivityTimer, &QTimer::timeout,
            this, &DisplayController::onNativeInactivityTimeout);
    m_blankWatchdogTimer.setSingleShot(true);
    m_blankWatchdogTimer.setTimerType(Qt::CoarseTimer);
    connect(&m_blankWatchdogTimer, &QTimer::timeout,
            this, &DisplayController::onBlankWatchdog);

    if (m_backend) {
        connect(m_backend, &DisplayBackend::availabilityChanged,
                this, &DisplayController::onBackendAvailabilityChanged);
        connect(m_backend, &DisplayBackend::operationFinished,
                this, &DisplayController::onBackendOperationFinished);
        connect(m_backend, &DisplayBackend::displayStateChanged,
                this, &DisplayController::onBackendDisplayStateChanged);
        connect(m_backend, &DisplayBackend::configChanged,
                this, &DisplayController::onBackendConfigChanged);
    }
    if (supportsTouchControl()) {
        connect(
            m_subsystems, &SubsystemController::subsystemStateChanged,
            this, &DisplayController::onSubsystemStateChanged);
        connect(
            m_subsystems,
            &SubsystemController::transitionStateChanged,
            this, &DisplayController::onSubsystemTransitionChanged);
        connect(
            m_subsystems,
            &SubsystemController::requirementsApplied,
            this, &DisplayController::onSubsystemRequirementsApplied);
    }
    if (m_battery) {
        connect(
            m_battery, &BatteryMonitor::levelChanged,
            this, [this](int) { publishState(true); });
        connect(
            m_battery, &BatteryMonitor::chargingChanged,
            this, [this](bool) { publishState(true); });
        connect(
            m_battery, &BatteryMonitor::chargerConnectedChanged,
            this, [this](bool) { publishState(true); });
    }
}

void DisplayController::start()
{
    if (m_started)
        return;
    m_started = true;
    if (supportsTouchControl())
        m_subsystems->requestStateRefresh(QStringLiteral("touch"));
    if (m_backendAvailable)
        refreshInitialSnapshot();
    else if (!supportsInputPolicy())
        m_unknownReason = m_backend->unavailableReason();
    publishState(true);
}

void DisplayController::refresh()
{
    if (!m_backendAvailable) {
        markStateUnknown(m_backend ? m_backend->unavailableReason()
                                   : backendError(QStringLiteral("service-unavailable")));
        return;
    }
    refreshInitialSnapshot();
}

quint64 DisplayController::applyProfilePolicy(
    const SystemConfig &config, const QString &profileId)
{
    if (!supportsInputPolicy() && !m_blankOwed) {
        // powerd times the panel itself, also when it started with it lit.
        m_nativeInactivityArmed = true;
        scheduleNativeInactivity();
    }
    QJsonObject policy;
    policy[QStringLiteral("aod_enabled")] =
        config.always_on_display;
    policy[QStringLiteral("tilt_enabled")] =
        config.tilt_to_wake;
    if (profileId == QLatin1String("week")) {
        policy[QStringLiteral("tap_enabled")] = false;
        policy[QStringLiteral("blank_policy")] =
            QStringLiteral("profile");
    }
    PolicyPatch patch;
    QString error;
    if (!policyPatchValid(policy, &patch, &error) || !policySupported(patch)) {
        if (error.isEmpty())
            error = QStringLiteral("display-policy-unsupported");
        qWarning() << "DisplayController: invalid profile policy"
                   << error;
        return 0;
    }
    Operation profileOperation;
    profileOperation.type = OperationType::Policy;
    profileOperation.policy = patch;
    profileOperation.internal = true;
    const quint64 operation =
        enqueueOperation(profileOperation);
    // Stopping a workout or picking a profile must not turn off a screen
    // that is in use.
    if (supportsInputPolicy() && profileId == QLatin1String("week")) {
        for (const QString &id : m_leases.keys()) {
            Operation release;
            release.type = OperationType::ReleaseLease;
            release.owner = m_leases.value(id).owner;
            release.leaseId = id;
            release.internal = true;
            enqueueOperation(release);
        }
        Operation blank;
        blank.type = OperationType::Display;
        blank.displayOn = false;
        blank.internal = true;
        enqueueOperation(blank);
    }
    return operation;
}

quint64 DisplayController::setPolicy(const QJsonObject &policy)
{
    PolicyPatch patch;
    QString error;
    if (!policyPatchValid(policy, &patch, &error))
        return rejectOperation(
            OperationType::Policy, QString(), QString(),
            error, false);
    if (!policySupported(patch))
        return rejectOperation(
            OperationType::Policy, QString(), QString(),
            QStringLiteral("display-policy-unsupported"));
    Operation operation;
    operation.type = OperationType::Policy;
    operation.policy = patch;
    return enqueueOperation(operation);
}

quint64 DisplayController::requestDisplayState(bool on)
{
    if (on) {
        m_nativeInactivityArmed = true;
        setBlankOwed(false);
        if (!displayOn())
            m_nativeInactivityTimer.stop();
        scheduleNativeInactivity();
    } else {
        m_nativeInactivityArmed = false;
        m_nativeInactivityTimer.stop();
        m_touchContactDown = false;
        setBlankOwed(true);
    }
    Operation operation;
    operation.type = OperationType::Display;
    operation.displayOn = on;
    return enqueueOperation(operation);
}

bool DisplayController::handlePhysicalButtonInput(
    qint64 physicalInputMonotonicNs,
    qint64 lifecycleRequestMonotonicNs)
{
    if (displayOn()) {
        if (m_currentOperationId != 0 &&
            !backendCallInFlight()) {
            const auto current =
                m_operations.constFind(m_currentOperationId);
            if (current != m_operations.constEnd() &&
                current->type == OperationType::Display &&
                current->displayOn) {
                m_operationTimer.stop();
                m_operations.remove(m_currentOperationId);
                m_currentOperationId = 0;
            }
        }
        m_nativeInactivityArmed = false;
        m_nativeInactivityTimer.stop();
        m_touchContactDown = false;
        setBlankOwed(true);
        m_lastPhysicalOffUnixMs = QDateTime::currentMSecsSinceEpoch();
        Operation operation;
        operation.type = OperationType::Display;
        operation.displayOn = false;
        operation.physicalOff = true;
        operation.internal = true;
        const quint64 operationId =
            enqueueOperation(operation, true);
        QTimer::singleShot(
            kPhysicalOffGraceMs, this,
            [this, operationId]() {
                auto it = m_operations.find(operationId);
                if (it == m_operations.end())
                    return;
                it->physicalGraceExpired = true;
                continueWork();
            });
        emit physicalButtonBlankedDisplay();
        return false;
    }
    notePhysicalWakeInput(
        physicalInputMonotonicNs, lifecycleRequestMonotonicNs);
    return true;
}

void DisplayController::noteUserInteraction()
{
    cancelPendingInactivityBlank();
    if (supportsInputPolicy() || !m_nativeInactivityArmed ||
        !m_backendAvailable || !m_displayKnown || !displayOn() ||
        !m_leases.isEmpty())
        return;
    m_nativeInactivityTimer.start(m_inactivityTimeoutMs);
}

bool DisplayController::cancelPendingInactivityBlank()
{
    if (supportsInputPolicy() || !supportsDisplayLeases() ||
        !m_backendAvailable || !m_displayKnown || !displayOn() ||
        m_nativeInactivityArmed || !m_blankOwed || !m_leases.isEmpty())
        return false;
    quint64 blankId = 0;
    for (const Operation &operation : m_operations) {
        if (operation.inactivityBlank) {
            blankId = operation.id;
            break;
        }
    }
    if (blankId == 0)
        return false;
    // Once easy-wake is cleared or the panel request is out, the blank can no
    // longer be taken back.
    if (m_operations.value(blankId).touchQuiesced)
        return false;
    for (const BackendCall &call : m_backendCalls) {
        if (call.operationId == blankId &&
            call.kind == BackendCallKind::DisplaySet)
            return false;
    }
    if (m_currentOperationId == blankId) {
        m_operationTimer.stop();
        m_currentOperationId = 0;
    }
    m_operations.remove(blankId);
    m_operationQueue.removeAll(blankId);
    for (auto it = m_backendCalls.begin(); it != m_backendCalls.end();) {
        if (it->operationId == blankId)
            it = m_backendCalls.erase(it);
        else
            ++it;
    }
    ++m_blankCancels;
    m_nativeInactivityArmed = true;
    setBlankOwed(false);
    if (supportsTouchControl() && !touchStateApplied(true)) {
        // The blank had already asked for touch to stop: bring it back.
        Operation restore;
        restore.type = OperationType::Display;
        restore.displayOn = true;
        restore.internal = true;
        enqueueOperation(restore);
    } else {
        QTimer::singleShot(
            0, this, &DisplayController::beginNextOperation);
    }
    publishState(true);
    return true;
}

void DisplayController::noteTouchContact(bool down)
{
    if (down && !m_touchContactDown)
        m_touchContactSinceNs = monotonicNanoseconds();
    m_touchContactDown = down;
    noteUserInteraction();
}

void DisplayController::notePhysicalWakeInput(
    qint64 physicalInputMonotonicNs,
    qint64 lifecycleRequestMonotonicNs)
{
    if (!m_backend || supportsInputPolicy() || physicalInputMonotonicNs <= 0)
        return;
    m_nativeInactivityArmed = true;
    setBlankOwed(false);
    Operation operation;
    operation.type = OperationType::Display;
    operation.displayOn = true;
    operation.physicalInputMonotonicNs = physicalInputMonotonicNs;
    operation.lifecycleRequestMonotonicNs =
        lifecycleRequestMonotonicNs > 0
            ? lifecycleRequestMonotonicNs : monotonicNanoseconds();
    enqueueOperation(operation, true);
    m_nativeInactivityTimer.stop();
    scheduleNativeInactivity();
}

quint64 DisplayController::acquireInputLease(
    const QString &owner, const QString &purpose, int ttlMs)
{
    const QString normalizedOwner = owner.trimmed();
    const QString normalizedPurpose = purpose.trimmed();
    if (!supportsDisplayLeases())
        return rejectOperation(
            OperationType::AcquireLease, owner, purpose,
            QStringLiteral("display-input-lease-unsupported"));
    if (normalizedOwner.isEmpty())
        return rejectOperation(
            OperationType::AcquireLease, owner, purpose,
            QStringLiteral("display lease owner is required"));
    if (normalizedPurpose.isEmpty() || normalizedPurpose.size() > 128)
        return rejectOperation(
            OperationType::AcquireLease, owner, purpose,
            QStringLiteral("display lease purpose is invalid"));
    if (!validTtl(ttlMs))
        return rejectOperation(
            OperationType::AcquireLease, owner, purpose,
            QStringLiteral("display lease ttl is outside 1000..300000"));

    Operation operation;
    operation.type = OperationType::AcquireLease;
    operation.owner = normalizedOwner;
    operation.purpose = normalizedPurpose;
    operation.ttlMs = ttlMs;
    return enqueueOperation(operation);
}

quint64 DisplayController::renewInputLease(
    const QString &owner, const QString &leaseId, int ttlMs)
{
    if (!validTtl(ttlMs))
        return rejectOperation(
            OperationType::RenewLease, owner, leaseId,
            QStringLiteral("display lease ttl is outside 1000..300000"));
    Operation operation;
    operation.type = OperationType::RenewLease;
    operation.owner = owner.trimmed();
    operation.leaseId = leaseId.trimmed();
    operation.ttlMs = ttlMs;
    return enqueueOperation(operation);
}

quint64 DisplayController::releaseInputLease(
    const QString &owner, const QString &leaseId)
{
    Operation operation;
    operation.type = OperationType::ReleaseLease;
    operation.owner = owner.trimmed();
    operation.leaseId = leaseId.trimmed();
    return enqueueOperation(operation);
}

bool DisplayController::available() const
{
    return m_backendAvailable;
}

bool DisplayController::displayOn() const
{
    return m_displayKnown &&
        m_appliedDisplayState != QLatin1String("off");
}

QString DisplayController::displayState() const
{
    return m_appliedDisplayState;
}

QJsonObject DisplayController::state() const
{
    QJsonObject display;
    display[QStringLiteral("state")] = m_appliedDisplayState;
    display[QStringLiteral("on")] = displayOn();
    display[QStringLiteral("raw_state")] = m_rawDisplayState;
    display[QStringLiteral("known")] = m_displayKnown;
    display[QStringLiteral("serialization_state")] =
        m_currentOperationId == 0
            ? QStringLiteral("idle")
            : QStringLiteral("transitioning");

    QJsonObject battery;
    const int level = m_battery ? m_battery->level() : -1;
    const bool charging = m_battery && m_battery->charging();
    const bool chargerConnected =
        m_battery && m_battery->chargerConnected();
    battery[QStringLiteral("level")] = level;
    battery[QStringLiteral("charging")] = charging;
    battery[QStringLiteral("charger_connected")] = chargerConnected;

    QJsonObject result;
    result[QStringLiteral("generation")] =
        static_cast<double>(m_generation);
    result[QStringLiteral("state_status")] = status();
    result[QStringLiteral("display")] = display;
    result[QStringLiteral("battery")] = battery;
    result[QStringLiteral("policy")] = QJsonObject{
        {QStringLiteral("requested"),
         policyDiagnostics(m_requestedPolicy)},
        {QStringLiteral("applied"),
         policyDiagnostics(m_appliedPolicy)}};
    result[QStringLiteral("touch_diagnostics")] =
        touchDiagnosticsJson();
    result[QStringLiteral("leases")] = leaseDiagnostics();
    result[QStringLiteral("lease_count")] = m_leases.size();
    result[QStringLiteral("interactive_display_demand")] =
        !m_leases.isEmpty() || std::any_of(
            m_operations.cbegin(), m_operations.cend(),
            [](const Operation &operation) {
                return !operation.internal &&
                    (operation.type == OperationType::AcquireLease ||
                     (operation.type == OperationType::Display && operation.displayOn));
            });
    // False when always-on, tilt and tap wake can't be configured.
    result[QStringLiteral("input_policy_supported")] = supportsInputPolicy();
    result[QStringLiteral("fault")] =
        m_fault.isEmpty() ? m_unknownReason : m_fault;
    result[QStringLiteral("fault_retryable")] = m_faultRetryable;
    result[QStringLiteral("last_physical_off_unix_ms")] =
        static_cast<double>(m_lastPhysicalOffUnixMs);
    result[QStringLiteral("display_state")] =
        m_appliedDisplayState;
    result[QStringLiteral("display_on")] = displayOn();
    result[QStringLiteral("raw_display_state")] = m_rawDisplayState;
    result[QStringLiteral("aod_enabled")] =
        m_appliedPolicy.aodEnabled;
    result[QStringLiteral("tilt_enabled")] =
        m_appliedPolicy.tiltEnabled;
    result[QStringLiteral("tap_enabled")] =
        m_appliedPolicy.tapEnabled;
    result[QStringLiteral("blank_policy")] =
        m_appliedPolicy.blankPolicy;
    result[QStringLiteral("inactivity_timeout_ms")] = m_inactivityTimeoutMs;
    result[QStringLiteral("battery_level")] = level;
    result[QStringLiteral("charging")] = charging;
    result[QStringLiteral("charger_connected")] = chargerConnected;
    return result;
}

QString DisplayController::stateJson() const
{
    return QString::fromUtf8(
        QJsonDocument(state()).toJson(QJsonDocument::Compact));
}

QJsonObject DisplayController::diagnostics() const
{
    QJsonObject result = state();
    result[QStringLiteral("mce_available")] = supportsInputPolicy() && m_backendAvailable;
    if (m_backend && !supportsInputPolicy()) {
        result[QStringLiteral("renderer_handoff_available")] = m_backendAvailable;
        if (!m_backendAvailable)
            result[QStringLiteral("renderer_handoff_fault")] = m_backend->unavailableReason();
        const auto wakeTiming = m_backend->wakeTiming();
        if (!wakeTiming.isEmpty())
            result[QStringLiteral("native_wake_timing")] = wakeTiming;
    }
    result[QStringLiteral("service_generation")] =
        static_cast<double>(m_serviceGeneration);
    DisplayBackend::LowPowerDisplayCapabilities displayCapabilities;
    if (m_backend) {
        displayCapabilities =
            m_backend->lowPowerDisplayCapabilities();
    } else {
        displayCapabilities.fault =
            QStringLiteral("display_backend_unavailable");
    }
    result[QStringLiteral("low_power_display_capabilities")] =
        displayCapabilities.toJson();
    result[QStringLiteral("snapshot_generation")] =
        static_cast<double>(m_snapshotGeneration);
    result[QStringLiteral("initial_queries_pending")] =
        m_initialQueriesPending;
    result[QStringLiteral("queued_operations")] =
        m_operationQueue.size();
    result[QStringLiteral("operation_pending")] =
        m_currentOperationId != 0;
    result[QStringLiteral("native_inactivity_armed")] = m_nativeInactivityArmed;
    result[QStringLiteral("native_inactivity_timer_active")] =
        m_nativeInactivityTimer.isActive();
    result[QStringLiteral("native_inactivity_remaining_ms")] =
        m_nativeInactivityTimer.remainingTime();
    result[QStringLiteral("touch_contact_down")] = m_touchContactDown;
    result[QStringLiteral("blank_owed")] = m_blankOwed;
    result[QStringLiteral("blank_watchdog_active")] =
        m_blankWatchdogTimer.isActive();
    result[QStringLiteral("blank_reissues")] = m_blankReissues;
    result[QStringLiteral("blank_failures")] = m_blankFailures;
    result[QStringLiteral("blank_cancels")] = m_blankCancels;
    result[QStringLiteral("last_blank_failure")] = m_lastBlankFailure;
    result[QStringLiteral("refresh_attempts")] = m_refreshAttempts;
    return result;
}

quint64 DisplayController::enqueueOperation(
    const Operation &source, bool startImmediately)
{
    Operation operation = source;
    operation.id = ++m_nextOperationId;
    operation.startedAtMs = QDateTime::currentMSecsSinceEpoch();
    operation.enqueuedAtMs = operation.startedAtMs;
    m_operations.insert(operation.id, operation);
    m_operationQueue.append(operation.id);
    if (!operation.internal) {
        QTimer::singleShot(
            operationTimeoutMs(operation), this,
            [this, operation]() {
                onOperationDeadline(operation.id);
            });
    }
    if (startImmediately && m_currentOperationId == 0) {
        beginNextOperation();
    } else {
        QTimer::singleShot(
            0, this, &DisplayController::beginNextOperation);
        publishState();
        // A wake must not sit behind a blank that only waits for touch.
        if (wakeWaitingBehindDarkFirstOff())
            continueWork();
    }
    return operation.id;
}

int DisplayController::operationTimeoutMs(const Operation &operation)
{
    if (operation.internal) {
        return operation.type == OperationType::Display
            ? kInternalDisplayOperationTimeoutMs
            : kInternalOperationTimeoutMs;
    }
    // These operations include the panel wake and the ordered touch job.
    if (operation.type == OperationType::AcquireLease ||
        operation.type == OperationType::ReleaseLease)
        return kTouchLeaseTimeoutMs;
    if (operation.type == OperationType::Display)
        return kDisplayOperationTimeoutMs;
    return kOperationTimeoutMs;
}

quint64 DisplayController::rejectOperation(
    OperationType type, const QString &owner,
    const QString &purpose, const QString &error,
    bool retryable)
{
    Q_UNUSED(type);
    Q_UNUSED(owner);
    Q_UNUSED(purpose);
    const quint64 operationId = ++m_nextOperationId;
    QTimer::singleShot(0, this, [this, operationId, error, retryable]() {
        QJsonObject result = resultBase(
            QStringLiteral("rejected"), error);
        result[QStringLiteral("retryable")] = retryable;
        result[QStringLiteral("state")] = state();
        emit operationFinished(operationId, result);
    });
    return operationId;
}

QJsonObject DisplayController::resultBase(
    const QString &outcome, const QString &error) const
{
    QJsonObject result;
    result[QStringLiteral("outcome")] = outcome;
    result[QStringLiteral("state")] = state();
    if (!error.isEmpty())
        result[QStringLiteral("error")] = error;
    return result;
}

void DisplayController::beginNextOperation()
{
    if (m_currentOperationId != 0)
        return;
    while (!m_operationQueue.isEmpty() && m_currentOperationId == 0) {
        const quint64 operationId = m_operationQueue.takeFirst();
        if (!m_operations.contains(operationId))
            continue;
        m_currentOperationId = operationId;
        Operation &operation = m_operations[operationId];
        operation.startedAtMs = QDateTime::currentMSecsSinceEpoch();
        if (operation.type == OperationType::Policy)
            applyRequestedPatch(operation.policy);
        m_operationTimer.start(operationTimeoutMs(operation));
        continueWork();
        publishState();
        return;
    }
    reconcileBackground();
}

void DisplayController::continueWork()
{
    if (!m_started || backendCallInFlight())
        return;
    if (m_currentOperationId != 0) {
        auto operation = m_operations.find(m_currentOperationId);
        if (operation == m_operations.end()) {
            m_currentOperationId = 0;
            beginNextOperation();
            return;
        }
        if (!operation->pendingDisplayTarget.isEmpty() &&
            displayTargetMatches(operation->pendingDisplayTarget)) {
            operation->pendingDisplayTarget.clear();
        }
        continueOperation(operation.value());
        return;
    }
    reconcileBackground();
}

bool DisplayController::darkFirstOffCurrent() const
{
    const auto current = m_operations.constFind(m_currentOperationId);
    return current != m_operations.constEnd() &&
        (current->physicalOff || current->touchQuiesced);
}

bool DisplayController::wakeWaitingBehindDarkFirstOff() const
{
    if (!darkFirstOffCurrent())
        return false;
    for (const quint64 id : m_operationQueue) {
        const auto queued = m_operations.constFind(id);
        if (queued == m_operations.constEnd())
            continue;
        if (queued->type == OperationType::AcquireLease ||
            (queued->type == OperationType::Display &&
             queued->displayOn && !queued->physicalOff))
            return true;
    }
    return false;
}

// An off soon after a wake finds the touch start job still running. Asking for
// the stop then would keep the panel lit for both jobs; once the start is done
// easy-wake can be cleared at once. The end of the job continues the operation.
bool DisplayController::waitForTouchJob(Operation *op)
{
    if (op->touchQuiesceTried || !m_touchQuiesce || !displayOn() ||
        !m_subsystems->isTransitioning() ||
        QDateTime::currentMSecsSinceEpoch() - op->startedAtMs >=
            kTouchJobWaitMs)
        return false;
    if (!op->touchJobWaited) {
        op->touchJobWaited = true;
        emit displayOffWaiting();
        QTimer::singleShot(
            kTouchJobWaitMs, this, &DisplayController::continueWork);
    }
    return true;
}

// A running touch job may still write easy-wake after this, so the quick path
// is only for a settled touch subsystem.
bool DisplayController::tryTouchQuiesce(Operation *op)
{
    if (op->touchQuiesceTried)
        return op->touchQuiesced;
    op->touchQuiesceTried = true;
    QString reason;
    op->touchQuiesced =
        displayOn() && !m_subsystems->isTransitioning() &&
        m_touchQuiesce && m_touchQuiesce(&reason);
    if (!op->touchQuiesced && !reason.isEmpty()) {
        qInfo().noquote()
            << "DisplayController: touch quiesce skipped:" << reason;
    }
    return op->touchQuiesced;
}

// The touch controller ignores an easy-wake write once it sleeps with the
// panel, and the Reconcile path turns the panel back on while touch is not in
// its target state. So the blank may come early only after easy-wake is
// cleared in-process, and the operation ends only once the touch stop job is
// verified.
void DisplayController::continueDarkFirstOff(const Operation &operation)
{
    auto found = m_operations.find(operation.id);
    if (found == m_operations.end())
        return;
    Operation &op = found.value();

    if (displayStateMatches(false)) {
        if (!op.blankIssued) {
            // The panel went dark without this operation; nothing to order.
            completeCurrentOperation();
            return;
        }
        if (!op.panelDarkLogged) {
            op.panelDarkLogged = true;
            qInfo().noquote()
                << "DisplayController: display off"
                << (op.physicalOff ? "physical" : "requested")
                << "panel dark in"
                << QDateTime::currentMSecsSinceEpoch() - op.enqueuedAtMs
                << "ms (touch quiesce"
                << (op.touchQuiesced ? "yes)" : "no)");
        }
        if (touchStateApplied(false)) {
            completeCurrentOperation();
            return;
        }
        // A wake may take over only while the stop job is running: its new
        // touch requirement is re-applied after that job. Before the job
        // starts the requirement would match the stale "active" state and
        // leave touch with easy-wake cleared.
        if (op.touchStopRequested && wakeWaitingBehindDarkFirstOff() &&
            m_subsystems->isStopping(QStringLiteral("touch"))) {
            op.preemptedByWake = true;
            completeCurrentOperation();
            beginNextOperation();
            return;
        }
        // Wait for the stop job's events rather than starting more status
        // reads, which compete with it on the one-core Week profile.
        if (!op.touchStopRequested || !m_subsystems->isTransitioning()) {
            op.touchStopRequested = true;
            ensureTouchState(false, op);
        }
        return;
    }

    if (touchStateApplied(false)) {
        op.blankIssued = true;
        ensureDisplayState(false, op);
        return;
    }

    const qint64 elapsed =
        QDateTime::currentMSecsSinceEpoch() - op.startedAtMs;
    if (!op.physicalGraceExpired && elapsed < kPhysicalOffGraceMs &&
        waitForTouchJob(&op))
        return;

    if (tryTouchQuiesce(&op)) {
        op.blankIssued = true;
        ensureDisplayState(false, op);
        return;
    }

    if (!op.physicalGraceExpired && elapsed < kPhysicalOffGraceMs) {
        if (displayOn()) {
            op.touchStopRequested = true;
            ensureTouchState(false, op);
        }
        return;
    }
    op.blankIssued = true;
    ensureDisplayState(false, op);
}

void DisplayController::continueOperation(const Operation &operation)
{
    if (operation.type == OperationType::RenewLease) {
        auto lease = m_leases.find(operation.leaseId);
        if (lease == m_leases.end() ||
            lease->owner != operation.owner) {
            failCurrentOperation(
                QStringLiteral("display lease not found"), false, true);
            return;
        }
        if (lease->expiresAtMs <=
            QDateTime::currentMSecsSinceEpoch()) {
            m_leases.erase(lease);
            refreshLeaseExpiryTimer();
            failCurrentOperation(
                QStringLiteral("display lease expired"),
                false, true);
            scheduleRecovery(
                QStringLiteral("expired display lease"));
            return;
        }
        lease->ttlMs = operation.ttlMs;
        lease->expiresAtMs =
            QDateTime::currentMSecsSinceEpoch() + operation.ttlMs;
        refreshLeaseExpiryTimer();
        completeCurrentOperation(QJsonObject{
            {QStringLiteral("lease_id"), operation.leaseId},
            {QStringLiteral("expires_at_ms"),
             static_cast<double>(lease->expiresAtMs)}});
        return;
    }

    if (!m_backendAvailable || !snapshotReady()) {
        if (!supportsInputPolicy() && m_initialQueriesPending == 0) {
            if (m_backendAvailable)
                refreshInitialSnapshot();
            else
                failCurrentOperation(m_backend->unavailableReason(), true);
        }
        return;
    }

    if (operation.type == OperationType::ReleaseLease ||
        operation.type == OperationType::ExpireLease) {
        auto lease = m_leases.constFind(operation.leaseId);
        if (lease == m_leases.constEnd()) {
            if (operation.type == OperationType::ExpireLease) {
                completeCurrentOperation();
                return;
            }
            failCurrentOperation(
                QStringLiteral("display lease not found"), false, true);
            return;
        }
        if (operation.type != OperationType::ExpireLease &&
            lease->owner != operation.owner) {
            failCurrentOperation(
                QStringLiteral("display lease owner mismatch"),
                false, true);
            return;
        }
        const bool targetTouch = touchRequired(operation);
        if (touchStateApplied(targetTouch)) {
            if (!effectiveBlankPolicy(operation)
                    .compare(QStringLiteral("profile")) &&
                m_appliedPolicy.blankPolicy !=
                    QLatin1String("profile")) {
                issueConfigWrite(
                    operation.id, kBlank,
                    QVariant::fromValue(0));
                return;
            }
            removeLease(operation.leaseId);
            completeCurrentOperation();
            return;
        }
        if (!displayOn() && !ensureDisplayState(true, operation))
            return;
        if (displayOn() && ensureTouchState(targetTouch, operation))
            return;
        return;
    }

    if (operation.type == OperationType::AcquireLease) {
        if (!displayStateMatches(true)) {
            if (!ensureDisplayState(true, operation))
                return;
        }
        if (supportsInputPolicy() &&
            effectiveBlankPolicy(operation) !=
            m_appliedPolicy.blankPolicy) {
            issueConfigWrite(
                operation.id, kBlank,
                QVariant::fromValue(
                    effectiveBlankPolicy(operation) ==
                        QLatin1String("inhibit") ? 3 : 0));
            return;
        }
        const bool touchPending =
            supportsTouchControl() && !touchStateApplied(true);
        if (touchPending) {
            ensureTouchState(true, operation);
            if (supportsInputPolicy())
                return;
        }
        const QString id = leaseId();
        insertLease(
            id, operation.owner, operation.purpose, operation.ttlMs);
        completeCurrentOperation(QJsonObject{
            {QStringLiteral("lease_id"), id},
            {QStringLiteral("expires_at_ms"),
             static_cast<double>(
                 m_leases.value(id).expiresAtMs)},
            {QStringLiteral("touch_pending"), touchPending}});
        return;
    }

    if (operation.type == OperationType::Display) {
        if (operation.displayOn &&
            supportsTouchControl() &&
            !touchStateApplied(true)) {
            ensureTouchState(true, operation);
        }
        if (operation.displayOn &&
            displayStateMatches(true) &&
            supportsTouchControl()) {
            const bool touchPending =
                !touchStateApplied(true);
            if (touchPending)
                ensureTouchState(true, operation);
            completeCurrentOperation(QJsonObject{
                {QStringLiteral("touch_pending"), touchPending}
            });
            return;
        }
        if (operation.physicalOff || operation.touchQuiesced) {
            continueDarkFirstOff(operation);
            return;
        }
        if (displayStateMatches(operation.displayOn)) {
            if (touchStateApplied(touchRequired(operation))) {
                completeCurrentOperation();
                return;
            }
        }
        if (!operation.displayOn &&
            !m_leases.isEmpty()) {
            timePanelAfterLease();
            failCurrentOperation(
                QStringLiteral("display-input-lease-active"),
                false, true);
            return;
        }
        if (!operation.displayOn) {
            const bool targetTouch = touchRequired(operation);
            if (!targetTouch &&
                !touchStateApplied(false)) {
                if (!displayOn()) {
                    failCurrentOperation(
                        QStringLiteral(
                            "touch-stop-requires-verified-display-on"),
                        true);
                    return;
                }
                // The touch stop job takes seconds; go dark first when
                // easy-wake can be cleared without it.
                auto current = m_operations.find(operation.id);
                if (!supportsInputPolicy() &&
                    current != m_operations.end()) {
                    if (waitForTouchJob(&current.value()))
                        return;
                    if (tryTouchQuiesce(&current.value())) {
                        continueDarkFirstOff(current.value());
                        return;
                    }
                }
                ensureTouchState(false, operation);
                return;
            }
            if (effectiveBlankPolicy(operation) ==
                    QLatin1String("profile") &&
                m_appliedPolicy.blankPolicy !=
                    QLatin1String("profile")) {
                issueConfigWrite(
                    operation.id, kBlank,
                    QVariant::fromValue(0));
                return;
            }
        }
        if (!touchStateApplied(touchRequired(operation)) &&
            displayOn()) {
            ensureTouchState(touchRequired(operation), operation);
            return;
        }
        if (!ensureDisplayState(operation.displayOn, operation))
            return;
        return;
    }

    if (operation.type == OperationType::Policy ||
        operation.type == OperationType::Reconcile) {
        if (!m_leases.isEmpty() &&
            !ensureDisplayState(true, operation)) {
            return;
        }
        const bool targetTouch = touchRequired(operation);
        const bool backgroundNativeTouch =
            !supportsInputPolicy();
        if (!touchStateApplied(targetTouch)) {
            if (!displayOn() &&
                !ensureDisplayState(true, operation)) {
                return;
            }
            if (displayOn() &&
                !ensureTouchState(targetTouch, operation) &&
                !backgroundNativeTouch) {
                return;
            }
        }

        if (!policySatisfied(operation)) {
            if (operation.policy.hasAod &&
                m_appliedPolicy.aodEnabled !=
                    operation.policy.aodEnabled) {
                issueConfigWrite(
                    operation.id, kAod,
                    operation.policy.aodEnabled);
                return;
            }
            if (operation.policy.hasTilt &&
                m_appliedPolicy.tiltEnabled !=
                    operation.policy.tiltEnabled) {
                issueConfigWrite(
                    operation.id, kTilt,
                    operation.policy.tiltEnabled);
                return;
            }
            if (operation.policy.hasTap &&
                m_appliedPolicy.tapEnabled !=
                    operation.policy.tapEnabled) {
                issueConfigWrite(
                    operation.id, kTap,
                    operation.policy.tapEnabled
                        ? QStringLiteral("unblank")
                        : QString());
                return;
            }
            const QString blank =
                effectiveBlankPolicy(operation);
            if (m_appliedPolicy.blankPolicy != blank) {
                issueConfigWrite(
                    operation.id, kBlank,
                    blank == QLatin1String("inhibit") ? 3 : 0);
                return;
            }
        }
        if (policySatisfied(operation)) {
            const bool touchPending =
                !touchStateApplied(targetTouch);
            if (!touchPending || backgroundNativeTouch) {
                completeCurrentOperation(QJsonObject{
                    {QStringLiteral("touch_pending"), touchPending}
                });
            }
        }
    }
}

void DisplayController::completeCurrentOperation(
    const QJsonObject &extra)
{
    if (m_currentOperationId == 0)
        return;
    const quint64 operationId = m_currentOperationId;
    const Operation operation = m_operations.value(operationId);
    m_operationTimer.stop();
    m_currentOperationId = 0;
    m_operations.remove(operationId);
    for (auto it = m_backendCalls.begin(); it != m_backendCalls.end();) {
        if (it->operationId == operationId)
            it = m_backendCalls.erase(it);
        else
            ++it;
    }
    m_fault.clear();
    m_unknownReason.clear();
    m_faultRetryable = false;
    if (operation.type == OperationType::Display && !operation.displayOn) {
        qInfo().noquote()
            << "DisplayController: display off"
            << (operation.physicalOff ? "physical" : "requested")
            << (operation.preemptedByWake ? "preempted by wake after"
                                          : "applied in")
            << QDateTime::currentMSecsSinceEpoch() - operation.enqueuedAtMs
            << "ms";
    }
    if (!operation.internal) {
        QJsonObject result =
            resultBase(QStringLiteral("applied"));
        result[QStringLiteral("retryable")] = false;
        for (auto it = extra.constBegin(); it != extra.constEnd(); ++it)
            result[it.key()] = it.value();
        result[QStringLiteral("state")] = state();
        emit operationFinished(operationId, result);
    }
    refreshLeaseExpiryTimer();
    scheduleNativeInactivity();
    publishState(true);
    QTimer::singleShot(
        0, this, &DisplayController::beginNextOperation);
}

void DisplayController::failCurrentOperation(
    const QString &error, bool retryable, bool rejected)
{
    if (m_currentOperationId == 0)
        return;
    const quint64 operationId = m_currentOperationId;
    const Operation operation = m_operations.value(operationId);
    m_operationTimer.stop();
    m_currentOperationId = 0;
    m_operations.remove(operationId);
    for (auto it = m_backendCalls.begin(); it != m_backendCalls.end();) {
        if (it->operationId == operationId)
            it = m_backendCalls.erase(it);
        else
            ++it;
    }
    markStateFault(error, retryable);
    if (operation.type == OperationType::Display && !operation.displayOn) {
        ++m_blankFailures;
        m_lastBlankFailure = error;
    }
    if (!operation.internal) {
        QJsonObject result = resultBase(
            rejected ? QStringLiteral("rejected")
                     : QStringLiteral("unknown"),
            error);
        result[QStringLiteral("retryable")] = retryable;
        emit operationFinished(operationId, result);
    }
    if (retryable && (supportsInputPolicy() || supportsTouchControl()))
        scheduleRecovery(error);
    QTimer::singleShot(
        0, this, &DisplayController::beginNextOperation);
}

void DisplayController::scheduleRecovery(const QString &reason)
{
    Q_UNUSED(reason);
    if (m_recoveryQueued)
        return;
    m_recoveryQueued = true;
    m_retryTimer.start();
}

bool DisplayController::supportsInputPolicy() const
{
    return !m_backend || m_backend->supportsInputPolicy();
}

bool DisplayController::supportsDisplayLeases() const
{
    return m_backend && m_backend->supportsDisplayLeases();
}

bool DisplayController::supportsTouchControl() const
{
    return m_backend && m_subsystems &&
        m_backend->supportsTouchControl();
}

bool DisplayController::policySupported(const PolicyPatch &patch) const
{
    return supportsInputPolicy() ||
        (!patch.aodEnabled && !patch.tiltEnabled && !patch.tapEnabled &&
         patch.blankPolicy == QLatin1String("profile"));
}

QString DisplayController::backendError(const QString &suffix) const
{
    return (m_backend ? m_backend->errorPrefix() : QStringLiteral("mce-")) + suffix;
}

void DisplayController::invalidateDisplayObservation()
{
    m_displayKnown = false;
    m_appliedDisplayState = QStringLiteral("unknown");
    m_rawDisplayState.clear();
    emit displayKnownChanged(false);
}

void DisplayController::reconcileBackground()
{
    if (!m_started || !m_backendAvailable || !snapshotReady() ||
        m_currentOperationId != 0 || backendCallInFlight() || !supportsInputPolicy())
        return;
    if (!desiredStateApplied()) {
        Operation reconcile;
        reconcile.type = OperationType::Reconcile;
        reconcile.internal = true;
        reconcile.policy.hasAod = true;
        reconcile.policy.aodEnabled = m_requestedPolicy.aodEnabled;
        reconcile.policy.hasTilt = true;
        reconcile.policy.tiltEnabled =
            m_requestedPolicy.tiltEnabled;
        reconcile.policy.hasTap = true;
        reconcile.policy.tapEnabled =
            m_requestedPolicy.tapEnabled;
        reconcile.policy.hasBlank = true;
        reconcile.policy.blankPolicy =
            m_requestedPolicy.blankPolicy;
        enqueueOperation(reconcile);
        return;
    }
    clearFaultIfApplied();
    publishState();
}

void DisplayController::refreshInitialSnapshot()
{
    if (!m_backendAvailable || !m_backend)
        return;
    ++m_snapshotGeneration;
    ++m_refreshAttempts;
    m_initialQueriesPending = 0;
    m_initialQueryFailed = false;
    m_displayKnown = false;
    m_policyAodKnown = false;
    m_policyTiltKnown = false;
    m_policyTapKnown = false;
    m_policyBlankKnown = false;
    m_backendCalls.clear();
    auto operation = m_operations.find(m_currentOperationId);
    if (operation != m_operations.end())
        operation->pendingDisplayTarget.clear();
    issueInitialDisplayQuery();
    if (supportsInputPolicy()) {
        issueInitialConfigQuery(kAod);
        issueInitialConfigQuery(kTilt);
        issueInitialConfigQuery(kTap);
        issueInitialConfigQuery(kBlank);
    }
    if (m_initialQueriesPending == 0 && m_initialQueryFailed) {
        markStateUnknown(backendError(QStringLiteral("initial-queries-not-started")));
        if (supportsInputPolicy())
            m_initialQueryRetryTimer.start();
    }
    publishState(true);
}

void DisplayController::issueInitialDisplayQuery()
{
    const quint64 requestId = m_backend->queryDisplayState();
    if (requestId == 0) {
        m_initialQueryFailed = true;
        return;
    }
    BackendCall call;
    call.requestId = requestId;
    call.kind = BackendCallKind::InitialDisplay;
    call.serviceGeneration = m_serviceGeneration;
    call.snapshotGeneration = m_snapshotGeneration;
    m_backendCalls.insert(requestId, call);
    ++m_initialQueriesPending;
}

void DisplayController::issueInitialConfigQuery(const QString &key)
{
    const quint64 requestId = m_backend->getConfig(key);
    if (requestId == 0) {
        m_initialQueryFailed = true;
        return;
    }
    BackendCall call;
    call.requestId = requestId;
    call.kind = BackendCallKind::InitialConfig;
    call.serviceGeneration = m_serviceGeneration;
    call.snapshotGeneration = m_snapshotGeneration;
    call.key = key;
    m_backendCalls.insert(requestId, call);
    ++m_initialQueriesPending;
}

void DisplayController::completeInitialQuery(const BackendCall &call)
{
    Q_UNUSED(call);
    if (m_initialQueriesPending > 0)
        --m_initialQueriesPending;
    if (m_initialQueriesPending == 0) {
        if (!m_initialQueryFailed && snapshotReady()) {
            m_initialQueryRetryTimer.stop();
            if (!m_requestedPolicyKnown) {
                m_requestedPolicy = m_appliedPolicy;
                m_requestedPolicyKnown = true;
            }
            m_fault.clear();
            m_unknownReason.clear();
            m_faultRetryable = false;
            m_refreshAttempts = 0;
            publishState(true);
            continueWork();
        } else if (supportsInputPolicy()) {
            if (!m_initialQueryRetryTimer.isActive()) {
                markStateUnknown(backendError(QStringLiteral("initial-read-incomplete")));
                m_initialQueryRetryTimer.start();
            }
        } else if (m_currentOperationId != 0) {
            failCurrentOperation(backendError(QStringLiteral("initial-read-incomplete")), true);
        }
    }
}

void DisplayController::onBackendAvailabilityChanged(bool available)
{
    m_backendAvailable = available;
    ++m_serviceGeneration;
    m_backendCalls.clear();
    m_initialQueriesPending = 0;
    if (available) {
        m_initialQueryRetryTimer.stop();
        refreshInitialSnapshot();
    } else {
        m_nativeInactivityTimer.stop();
        m_displayKnown = false;
        m_policyAodKnown = false;
        m_policyTiltKnown = false;
        m_policyTapKnown = false;
        m_policyBlankKnown = false;
        const QString reason = m_backend->unavailableReason();
        if (!supportsInputPolicy()) {
            m_appliedDisplayState = QStringLiteral("unknown");
            m_rawDisplayState.clear();
            if (m_currentOperationId != 0)
                failCurrentOperation(reason, true);
            else
                markStateUnknown(reason);
        } else {
            markStateUnknown(reason);
        }
    }
    emit displayKnownChanged(available && m_displayKnown);
}

void DisplayController::onBackendOperationFinished(
    quint64 requestId, bool success, const QVariant &value,
    const QString &error)
{
    auto it = m_backendCalls.find(requestId);
    if (it == m_backendCalls.end())
        return;
    const BackendCall call = it.value();
    m_backendCalls.erase(it);
    if (call.serviceGeneration != m_serviceGeneration ||
        (call.snapshotGeneration != 0 &&
         call.snapshotGeneration != m_snapshotGeneration)) {
        return;
    }
    if (call.kind == BackendCallKind::DisplayProbe) {
        QString parseError;
        if (!success ||
            !applyDisplayState(
                value.toString(), &parseError)) {
            markStateFault(
                success
                    ? parseError
                    : backendError(QStringLiteral("display-probe-failed:")) + error,
                true);
            QTimer::singleShot(
                1000, this,
                &DisplayController::issueDisplayProbe);
            return;
        }
        publishState(true);
        continueWork();
        return;
    }
    if (!success) {
        if (call.operationId == 0) {
            m_initialQueryFailed = true;
            markStateFault(
                backendError(QStringLiteral("query-failed:")) + error, true);
            completeInitialQuery(call);
            return;
        }
        if (!supportsInputPolicy())
            invalidateDisplayObservation();
        failCurrentOperation(backendError(QStringLiteral("operation-failed:")) + error, true);
        return;
    }

    if (call.kind == BackendCallKind::InitialDisplay ||
        call.kind == BackendCallKind::InitialConfig) {
        QString parseError;
        if (call.kind == BackendCallKind::InitialDisplay) {
            if (!applyDisplayState(
                    value.toString(), &parseError)) {
                m_initialQueryFailed = true;
                markStateFault(parseError, true);
            } else if (!supportsInputPolicy()) {
                emit displayStateChanged(displayState());
            }
        } else if (!applyConfigValue(
                       call.key, value, &parseError)) {
            m_initialQueryFailed = true;
            markStateFault(parseError, true);
        }
        completeInitialQuery(call);
        return;
    }

    if (call.operationId != m_currentOperationId)
        return;
    if (call.kind == BackendCallKind::ConfigSet) {
        if (!value.toBool()) {
            failCurrentOperation(
                backendError(QStringLiteral("config-rejected:")) + call.key,
                true);
            return;
        }
        issueConfigReadback(call, call.expected);
        return;
    }
    if (call.kind == BackendCallKind::ConfigReadback) {
        finishConfigRead(call, value);
        return;
    }
    if (call.kind == BackendCallKind::DisplaySet) {
        issueDisplayReadback(call.operationId, call.key);
        return;
    }
    if (call.kind == BackendCallKind::DisplayReadback) {
        QString parseError;
        const QString previous = displayState();
        if (!applyDisplayState(value.toString(), &parseError)) {
            if (!supportsInputPolicy())
                invalidateDisplayObservation();
            failCurrentOperation(parseError, true);
            return;
        }
        if (!supportsInputPolicy()) {
            if (previous != displayState())
                emit displayStateChanged(displayState());
            if (displayState() != call.key) {
                failCurrentOperation(backendError(QStringLiteral("display-readback-mismatch")), true);
                return;
            }
        } else if (!displayTargetMatches(call.key)) {
            scheduleDisplayReadback(call);
            return;
        }
        continueWork();
    }
}

void DisplayController::onBackendDisplayStateChanged(const QString &state)
{
    QString error;
    const bool wasOn = displayOn();
    if (!applyDisplayState(state, &error)) {
        markStateFault(error, true);
        if (supportsInputPolicy()) {
            QTimer::singleShot(
                1000, this,
                &DisplayController::issueDisplayProbe);
        }
        return;
    }
    if (!m_leases.isEmpty() && !displayOn()) {
        markStateFault(
            QStringLiteral(
                "display-input-lease-lost-display-on"),
            true);
    }
    if (!displayOn() &&
        !touchRequired(Operation()) &&
        !touchStateApplied(false) &&
        !darkFirstOffCurrent()) {
        markStateFault(
            QStringLiteral(
                "display-blanked-before-touch-stop-verified"),
            true);
    }
    if (wasOn != displayOn())
        emit displayStateChanged(displayState());
    if (!displayOn() && m_subsystems && supportsInputPolicy() &&
        m_leases.isEmpty()) {
        m_subsystems->requestStateRefresh(
            QStringLiteral("touch"));
    }
    publishState(true);
    continueWork();
}

void DisplayController::onBackendConfigChanged(
    const QString &key, const QVariant &value)
{
    QString error;
    if (!applyConfigValue(key, value, &error)) {
        markStateFault(error, true);
        return;
    }
    publishState(true);
    continueWork();
}

void DisplayController::onSubsystemStateChanged(
    const QString &subsystem, const QString &state,
    const QString &reason)
{
    if (subsystem != QLatin1String("touch"))
        return;
    updateTouchDiagnostics();
    if (state == QLatin1String("faulted")) {
        QString retryReason;
        const bool retryable =
            currentTouchFaultRetryable(&retryReason);
        markStateFault(
            QStringLiteral("touch-transition-fault:") +
                (retryReason.isEmpty()
                     ? reason : retryReason),
            retryable);
    }
    scheduleNativeInactivity();
    publishState(true);
    continueWork();
}

void DisplayController::onSubsystemTransitionChanged(
    bool, const QString &)
{
    updateTouchDiagnostics();
    scheduleNativeInactivity();
    publishState(true);
    QTimer::singleShot(
        0, this, &DisplayController::continueWork);
}

void DisplayController::onSubsystemRequirementsApplied(
    const QString &owner)
{
    if (owner != kTouchOwner)
        return;
    updateTouchDiagnostics();
    publishState(true);
    scheduleNativeInactivity();
    continueWork();
}

void DisplayController::onOperationTimeout()
{
    if (m_currentOperationId == 0)
        return;
    if (!supportsInputPolicy())
        invalidateDisplayObservation();
    failCurrentOperation(
        QStringLiteral("display-operation-timeout"), true);
}

void DisplayController::onOperationDeadline(quint64 operationId)
{
    auto operation = m_operations.constFind(operationId);
    if (operation == m_operations.constEnd())
        return;
    if (operationId == m_currentOperationId) {
        onOperationTimeout();
        return;
    }
    const Operation canceled = operation.value();
    m_operationQueue.removeAll(operationId);
    m_operations.remove(operationId);
    markStateFault(
        QStringLiteral("display-operation-timeout"), true);
    if (!canceled.internal) {
        QJsonObject result = resultBase(
            QStringLiteral("unknown"),
            QStringLiteral("display-operation-timeout"));
        result[QStringLiteral("retryable")] = true;
        emit operationFinished(operationId, result);
    }
    QTimer::singleShot(
        0, this, &DisplayController::beginNextOperation);
}

void DisplayController::onLeaseExpiryTimer()
{
    queueExpiredLeases();
}

void DisplayController::onRetryTimer()
{
    m_recoveryQueued = false;
    if (m_backendAvailable && !snapshotReady()) {
        refreshInitialSnapshot();
        return;
    }
    Operation operation;
    operation.type = OperationType::Reconcile;
    operation.internal = true;
    operation.policy.hasAod = true;
    operation.policy.aodEnabled = m_requestedPolicy.aodEnabled;
    operation.policy.hasTilt = true;
    operation.policy.tiltEnabled = m_requestedPolicy.tiltEnabled;
    operation.policy.hasTap = true;
    operation.policy.tapEnabled = m_requestedPolicy.tapEnabled;
    operation.policy.hasBlank = true;
    operation.policy.blankPolicy =
        m_requestedPolicy.blankPolicy;
    enqueueOperation(operation);
}

void DisplayController::onInitialQueryRetry()
{
    if (m_backendAvailable)
        refreshInitialSnapshot();
}

void DisplayController::onNativeInactivityTimeout()
{
    if (!supportsDisplayLeases() || supportsInputPolicy() ||
        !m_backendAvailable || !m_displayKnown || !displayOn() ||
        !m_leases.isEmpty() || !m_nativeInactivityArmed) {
        return;
    }
    if (m_touchContactDown) {
        const qint64 heldMs =
            (monotonicNanoseconds() - m_touchContactSinceNs) / 1000000;
        if (heldMs >= 0 && heldMs < kHeldContactMaxMs) {
            m_nativeInactivityTimer.start(static_cast<int>(
                std::min<qint64>(m_inactivityTimeoutMs,
                                 kHeldContactMaxMs - heldMs)));
            return;
        }
    }
    for (const Operation &operation : m_operations) {
        if (operation.type == OperationType::Display &&
            !operation.displayOn) {
            return;
        }
        if (operation.type != OperationType::Display) {
            // The timer is single-shot: dropping it here would leave the
            // panel armed but never blanked.
            m_nativeInactivityTimer.start(kNativeInactivityRetryMs);
            return;
        }
    }
    m_nativeInactivityArmed = false;
    m_touchContactDown = false;
    setBlankOwed(true);
    Operation blank;
    blank.type = OperationType::Display;
    blank.displayOn = false;
    blank.internal = true;
    blank.inactivityBlank = true;
    enqueueOperation(blank);
}

void DisplayController::finishConfigRead(
    const BackendCall &call, const QVariant &value)
{
    QString error;
    if (!applyConfigValue(call.key, value, &error)) {
        failCurrentOperation(error, true);
        return;
    }
    bool match = false;
    if (call.key == QLatin1String("tap")) {
        match = value.toString() ==
            call.expected.toString();
    } else if (call.key == QLatin1String("blank")) {
        match = value.toInt() == call.expected.toInt();
    } else {
        match = value.toBool() == call.expected.toBool();
    }
    if (!match) {
        failCurrentOperation(
            backendError(QStringLiteral("readback-mismatch:")) + call.key,
            true);
        return;
    }
    publishState(true);
    continueWork();
}

bool DisplayController::applyConfigValue(
    const QString &key, const QVariant &value, QString *error)
{
    auto setError = [error](const QString &message) {
        if (error)
            *error = message;
        return false;
    };
    if (key == QLatin1String("aod")) {
        if (!value.isValid() || value.userType() != QMetaType::Bool)
            return setError(QStringLiteral(
                "mce-config-type-mismatch:aod"));
        m_appliedPolicy.aodEnabled = value.toBool();
        m_policyAodKnown = true;
    } else if (key == QLatin1String("tilt")) {
        if (!value.isValid() || value.userType() != QMetaType::Bool)
            return setError(QStringLiteral(
                "mce-config-type-mismatch:tilt"));
        m_appliedPolicy.tiltEnabled = value.toBool();
        m_policyTiltKnown = true;
    } else if (key == QLatin1String("tap")) {
        if (!value.isValid() ||
            value.userType() != QMetaType::QString)
            return setError(QStringLiteral(
                "mce-config-type-mismatch:tap"));
        if (value.toString() != QLatin1String("unblank") &&
            !value.toString().isEmpty())
            return setError(QStringLiteral(
                "mce-config-invalid:tap"));
        m_appliedPolicy.tapEnabled =
            value.toString() == QLatin1String("unblank");
        m_policyTapKnown = true;
    } else if (key == QLatin1String("blank")) {
        bool ok = false;
        const int blank = value.toInt(&ok);
        if (!ok || (blank != 0 && blank != 3))
            return setError(QStringLiteral(
                "mce-config-invalid:blank"));
        m_appliedPolicy.blankPolicy =
            blank == 3 ? QStringLiteral("inhibit")
                       : QStringLiteral("profile");
        m_policyBlankKnown = true;
    } else {
        return setError(QStringLiteral("mce-config-unknown"));
    }
    return true;
}

bool DisplayController::applyDisplayState(
    const QString &state, QString *error)
{
    const QString normalized = state.trimmed().toLower();
    if (normalized == QLatin1String("on") ||
        normalized == QLatin1String("dim")) {
        m_appliedDisplayState = QStringLiteral("on");
    } else if (normalized == QLatin1String("off")) {
        m_appliedDisplayState = QStringLiteral("off");
    } else if (normalized == QLatin1String("lpm") ||
               normalized == QLatin1String("ambient")) {
        m_appliedDisplayState = QStringLiteral("lpm");
    } else {
        if (error)
            *error = backendError(QStringLiteral("display-state-invalid"));
        return false;
    }
    m_rawDisplayState = normalized;
    m_displayKnown = true;
    emit displayKnownChanged(true);
    if (m_appliedDisplayState == QLatin1String("off")) {
        m_blankWatchdogTimer.stop();
        setBlankOwed(false);
    } else {
        armBlankWatchdog();
    }
    scheduleNativeInactivity();
    return true;
}

void DisplayController::issueConfigWrite(
    quint64 operationId, const QString &key,
    const QVariant &value)
{
    const quint64 requestId = m_backend->setConfig(key, value);
    if (requestId == 0) {
        failCurrentOperation(
            backendError(QStringLiteral("config-request-not-started")),
            true);
        return;
    }
    BackendCall call;
    call.requestId = requestId;
    call.kind = BackendCallKind::ConfigSet;
    call.serviceGeneration = m_serviceGeneration;
    call.operationId = operationId;
    call.key = key;
    call.expected = value;
    m_backendCalls.insert(requestId, call);
}

void DisplayController::issueConfigReadback(
    const BackendCall &setCall, const QVariant &value)
{
    const quint64 requestId = m_backend->getConfig(setCall.key);
    if (requestId == 0) {
        failCurrentOperation(
            backendError(QStringLiteral("config-readback-not-started")),
            true);
        return;
    }
    BackendCall call = setCall;
    call.requestId = requestId;
    call.kind = BackendCallKind::ConfigReadback;
    call.expected = value;
    m_backendCalls.insert(requestId, call);
}

void DisplayController::issueDisplayRequest(
    quint64 operationId, const QString &state)
{
    auto operation = m_operations.find(operationId);
    if (operation == m_operations.end())
        return;
    if (supportsInputPolicy()) {
        if (operation->pendingDisplayTarget == state)
            return;
        operation->pendingDisplayTarget = state;
    }
    if (state == QLatin1String("on"))
        emit displayOnRequested();
    const quint64 requestId = m_backend->requestDisplayState(
        state, operation->physicalInputMonotonicNs,
        operation->lifecycleRequestMonotonicNs);
    if (requestId == 0) {
        failCurrentOperation(
            backendError(QStringLiteral("display-request-not-started")),
            true);
        return;
    }
    BackendCall call;
    call.requestId = requestId;
    call.kind = BackendCallKind::DisplaySet;
    call.serviceGeneration = m_serviceGeneration;
    call.operationId = operationId;
    call.key = state;
    call.expected = state;
    m_backendCalls.insert(requestId, call);
}

void DisplayController::issueDisplayReadback(
    quint64 operationId, const QString &target, int attempt)
{
    const quint64 requestId = m_backend->queryDisplayState();
    if (requestId == 0) {
        failCurrentOperation(
            backendError(QStringLiteral("display-readback-not-started")),
            true);
        return;
    }
    BackendCall call;
    call.requestId = requestId;
    call.kind = BackendCallKind::DisplayReadback;
    call.serviceGeneration = m_serviceGeneration;
    call.operationId = operationId;
    call.key = target;
    call.readbackAttempt = attempt;
    m_backendCalls.insert(requestId, call);
}

void DisplayController::scheduleDisplayReadback(const BackendCall &call)
{
    const int attempt = call.readbackAttempt;
    if (attempt >= static_cast<int>(sizeof(kDisplayReadbackDelaysMs) /
                                   sizeof(kDisplayReadbackDelaysMs[0])))
        return;
    // An MCE acknowledgement dispatches the request; it does not mean the panel
    // has changed. Wait for its signal, with a bounded read-only fallback.
    const auto generation = m_snapshotGeneration;
    QTimer::singleShot(kDisplayReadbackDelaysMs[attempt], this,
                       [this, call, generation, attempt]() {
        if (!m_backendAvailable || call.serviceGeneration != m_serviceGeneration ||
            generation != m_snapshotGeneration || call.operationId != m_currentOperationId ||
            backendCallInFlight())
            return;
        const auto operation = m_operations.constFind(call.operationId);
        if (operation == m_operations.constEnd() || operation->pendingDisplayTarget != call.key)
            return;
        issueDisplayReadback(call.operationId, call.key, attempt + 1);
    });
}

void DisplayController::issueDisplayProbe()
{
    if (!m_backendAvailable || !m_backend)
        return;
    for (const BackendCall &call : m_backendCalls) {
        if (call.kind == BackendCallKind::DisplayProbe)
            return;
    }
    const quint64 requestId = m_backend->queryDisplayState();
    if (requestId == 0)
        return;
    BackendCall call;
    call.requestId = requestId;
    call.kind = BackendCallKind::DisplayProbe;
    call.serviceGeneration = m_serviceGeneration;
    m_backendCalls.insert(requestId, call);
}

bool DisplayController::backendCallInFlight() const
{
    for (const BackendCall &call : m_backendCalls) {
        if (call.operationId != 0)
            return true;
    }
    return false;
}

bool DisplayController::snapshotReady() const
{
    return m_backendAvailable && m_displayKnown &&
        (!supportsInputPolicy() ||
         (m_policyAodKnown && m_policyTiltKnown &&
          m_policyTapKnown && m_policyBlankKnown)) &&
        m_initialQueriesPending == 0;
}

bool DisplayController::policyPatchValid(
    const QJsonObject &policy, PolicyPatch *patch,
    QString *error) const
{
    const QSet<QString> known = {
        QStringLiteral("aod_enabled"),
        QStringLiteral("tilt_enabled"),
        QStringLiteral("tap_enabled"),
        QStringLiteral("blank_policy")};
    for (auto it = policy.constBegin(); it != policy.constEnd(); ++it) {
        if (!known.contains(it.key())) {
            if (error)
                *error =
                    QStringLiteral("unknown display policy key");
            return false;
        }
    }
    if (policy.isEmpty()) {
        if (error)
            *error = QStringLiteral("display policy is empty");
        return false;
    }
    const auto boolField = [&policy](const QString &key, bool *present,
                                    bool *value) {
        if (!policy.contains(key)) {
            *present = false;
            return true;
        }
        const QJsonValue jsonValue = policy.value(key);
        if (!jsonValue.isBool())
            return false;
        *present = true;
        *value = jsonValue.toBool();
        return true;
    };
    if (!boolField(QStringLiteral("aod_enabled"), &patch->hasAod,
                   &patch->aodEnabled) ||
        !boolField(QStringLiteral("tilt_enabled"), &patch->hasTilt,
                   &patch->tiltEnabled) ||
        !boolField(QStringLiteral("tap_enabled"), &patch->hasTap,
                   &patch->tapEnabled)) {
        if (error)
            *error =
                QStringLiteral("display policy boolean is invalid");
        return false;
    }
    if (policy.contains(QStringLiteral("blank_policy"))) {
        const QJsonValue value =
            policy.value(QStringLiteral("blank_policy"));
        if (!value.isString()) {
            if (error)
                *error =
                    QStringLiteral(
                        "display blank policy is invalid");
            return false;
        }
        const QString blank = value.toString().trimmed().toLower();
        if (blank != QLatin1String("profile") &&
            blank != QLatin1String("inhibit")) {
            if (error)
                *error =
                    QStringLiteral(
                        "display blank policy is invalid");
            return false;
        }
        patch->hasBlank = true;
        patch->blankPolicy = blank;
    }
    return true;
}

void DisplayController::applyRequestedPatch(const PolicyPatch &patch)
{
    m_requestedPolicyKnown = true;
    if (patch.hasAod)
        m_requestedPolicy.aodEnabled = patch.aodEnabled;
    if (patch.hasTilt)
        m_requestedPolicy.tiltEnabled = patch.tiltEnabled;
    if (patch.hasTap)
        m_requestedPolicy.tapEnabled = patch.tapEnabled;
    if (patch.hasBlank)
        m_requestedPolicy.blankPolicy = patch.blankPolicy;
}

bool DisplayController::policySatisfied(
    const Operation &operation) const
{
    if (operation.policy.hasAod &&
        m_appliedPolicy.aodEnabled != operation.policy.aodEnabled)
        return false;
    if (operation.policy.hasTilt &&
        m_appliedPolicy.tiltEnabled != operation.policy.tiltEnabled)
        return false;
    if (operation.policy.hasTap &&
        m_appliedPolicy.tapEnabled != operation.policy.tapEnabled)
        return false;
    return m_appliedPolicy.blankPolicy ==
        effectiveBlankPolicy(operation);
}

bool DisplayController::desiredStateApplied() const
{
    const Operation operation;
    if (!m_requestedPolicyKnown ||
        m_appliedPolicy.aodEnabled !=
            m_requestedPolicy.aodEnabled ||
        m_appliedPolicy.tiltEnabled !=
            m_requestedPolicy.tiltEnabled ||
        m_appliedPolicy.tapEnabled !=
            m_requestedPolicy.tapEnabled ||
        m_appliedPolicy.blankPolicy !=
            effectiveBlankPolicy(operation) ||
        !touchStateApplied(touchRequired(operation))) {
        return false;
    }
    return m_leases.isEmpty() || displayOn();
}

QString DisplayController::effectiveBlankPolicy(
    const Operation &operation) const
{
    const bool acquiring =
        operation.type == OperationType::AcquireLease;
    // Without input policy (native renderer) leases only hold off the
    // inactivity timer; there is no blank config to write.
    if (supportsInputPolicy() &&
        (anyLeaseExcept(operation.type ==
                 OperationType::ReleaseLease ||
             operation.type == OperationType::ExpireLease
                 ? operation.leaseId : QString()) ||
         acquiring))
        return QStringLiteral("inhibit");
    if (operation.type == OperationType::Policy &&
        operation.policy.hasBlank)
        return operation.policy.blankPolicy;
    return m_requestedPolicy.blankPolicy;
}

bool DisplayController::touchRequired(
    const Operation &operation) const
{
    if (!supportsTouchControl())
        return false;
    if (!supportsInputPolicy()) {
        if (operation.type == OperationType::Display)
            return operation.displayOn;
        // Releasing a lease never needs touch on a dark panel; asking for it
        // would wake the display with the inactivity blank disarmed.
        if (operation.type == OperationType::ReleaseLease ||
            operation.type == OperationType::ExpireLease)
            return displayOn();
        return displayOn() ||
            operation.type == OperationType::AcquireLease ||
            !m_leases.isEmpty();
    }
    if (m_requestedPolicy.tapEnabled)
        return true;
    if (operation.type == OperationType::Policy &&
        operation.policy.hasTap &&
        operation.policy.tapEnabled)
        return true;
    if (operation.type == OperationType::AcquireLease)
        return true;
    const QString excluded =
        operation.type == OperationType::ReleaseLease ||
        operation.type == OperationType::ExpireLease
            ? operation.leaseId : QString();
    return anyLeaseExcept(excluded);
}

bool DisplayController::touchStateApplied(bool active) const
{
    if (!supportsTouchControl())
        return !active;
    if (m_subsystems->hasPendingRequirements(kTouchOwner))
        return false;
    const SubsystemController::State state =
        m_subsystems->state(QStringLiteral("touch"));
    const QSet<QString> target =
        active ? QSet<QString>{QStringLiteral("touch")}
               : QSet<QString>();
    return m_subsystems->isRequirementsApplied(kTouchOwner, target) &&
        (active ? exactTouchActive(state)
                : exactTouchInactive(state));
}

bool DisplayController::ensureTouchState(
    bool active, const Operation &operation)
{
    Q_UNUSED(operation);
    if (!supportsTouchControl())
        return !active;
    if (touchStateApplied(active))
        return true;
    m_subsystems->requestStateRefresh(QStringLiteral("touch"));
    QTimer::singleShot(
        1000, this, &DisplayController::continueWork);
    const QSet<QString> target =
        active ? QSet<QString>{QStringLiteral("touch")}
               : QSet<QString>();
    const bool accepted = m_subsystems->requestRequirements(
        kTouchOwner, target,
        active ? QStringLiteral("display input lease active")
               : QStringLiteral("display input lease inactive"));
    if (m_subsystems->isTransitioning() || !displayOn())
        return false;
    Q_UNUSED(accepted);
    return false;
}

bool DisplayController::ensureDisplayState(
    bool on, const Operation &operation)
{
    if (displayStateMatches(on))
        return true;
    issueDisplayRequest(operation.id, targetDisplayState(on));
    return false;
}

QString DisplayController::targetDisplayState(bool on) const
{
    if (on)
        return QStringLiteral("on");
    return m_requestedPolicy.aodEnabled
        ? QStringLiteral("lpm") : QStringLiteral("off");
}

bool DisplayController::displayStateMatches(bool on) const
{
    return displayTargetMatches(targetDisplayState(on));
}

bool DisplayController::displayTargetMatches(const QString &target) const
{
    if (!m_displayKnown)
        return false;
    if (target == QLatin1String("on"))
        return displayOn();
    return m_appliedDisplayState == QLatin1String("off") ||
        (target == QLatin1String("lpm") &&
         m_appliedDisplayState == QLatin1String("lpm"));
}

bool DisplayController::currentTouchFaultRetryable(
    QString *reason) const
{
    if (m_subsystems) {
        const auto state =
            m_subsystems->state(QStringLiteral("touch"));
        if (reason)
            *reason = state.hardwareReason;
        return state.hardwareReason ==
                QLatin1String("touch-write-retryable-fault") ||
            state.hardwareReason ==
                QLatin1String("touch-readback-mismatch") ||
            state.hardwareReason ==
                QLatin1String("touch-display-must-be-on") ||
            state.hardwareReason ==
                QLatin1String("touch-device-still-asleep-after-display-on") ||
            state.hardwareReason ==
                QLatin1String("touch-read-failed") ||
            state.hardwareReason ==
                QLatin1String("touch-sleep-status-read-failed");
    }
    return false;
}

void DisplayController::updateTouchDiagnostics()
{
    if (!m_subsystems)
        return;
    const auto state =
        m_subsystems->state(QStringLiteral("touch"));
    m_touchDiagnostics.state = state.value;
    m_touchDiagnostics.reason = state.reason;
    m_touchDiagnostics.hardwareState = state.hardwareValue;
    m_touchDiagnostics.hardwareReason = state.hardwareReason;
    m_touchDiagnostics.sleepStatus = state.touchSleepStatus;
    m_touchDiagnostics.gesture = state.touchGesture;
    m_touchDiagnostics.verifiedAtMs = state.verifiedAtMs;
}

QString DisplayController::leaseId() const
{
    return QStringLiteral("display-lease-") +
        QUuid::createUuid().toString(QUuid::WithoutBraces);
}

bool DisplayController::validTtl(int ttlMs) const
{
    return ttlMs >= kMinLeaseTtlMs && ttlMs <= kMaxLeaseTtlMs;
}

bool DisplayController::anyLeaseExcept(const QString &leaseId) const
{
    for (const Lease &lease : m_leases) {
        if (lease.id != leaseId)
            return true;
    }
    return false;
}

void DisplayController::insertLease(
    const QString &id, const QString &owner,
    const QString &purpose, int ttlMs)
{
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    Lease lease;
    lease.id = id;
    lease.owner = owner;
    lease.purpose = purpose;
    lease.ttlMs = ttlMs;
    lease.createdAtMs = now;
    lease.expiresAtMs = now + ttlMs;
    m_leases.insert(id, lease);
    m_nativeInactivityArmed = true;
    setBlankOwed(false);
    refreshLeaseExpiryTimer();
    m_nativeInactivityTimer.stop();
}

bool DisplayController::removeLease(const QString &id)
{
    const bool removed = m_leases.remove(id) != 0;
    refreshLeaseExpiryTimer();
    if (removed)
        scheduleNativeInactivity();
    return removed;
}

void DisplayController::refreshLeaseExpiryTimer()
{
    m_leaseExpiryTimer.stop();
    if (m_leases.isEmpty())
        return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    qint64 next = LLONG_MAX;
    for (const Lease &lease : m_leases)
        next = qMin(next, lease.expiresAtMs);
    m_leaseExpiryTimer.start(qMax<qint64>(
        1, qMin<qint64>(next - now, INT_MAX)));
}

void DisplayController::queueExpiredLeases()
{
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    QStringList expired;
    for (const Lease &lease : m_leases) {
        if (lease.expiresAtMs <= now)
            expired.append(lease.id);
    }
    for (const QString &id : expired)
        m_leases.remove(id);
    refreshLeaseExpiryTimer();
    if (expired.isEmpty())
        return;
    scheduleNativeInactivity();
    publishState(true);
    Operation reconcile;
    reconcile.type = OperationType::Reconcile;
    reconcile.internal = true;
    reconcile.policy.hasAod = true;
    reconcile.policy.aodEnabled =
        m_requestedPolicy.aodEnabled;
    reconcile.policy.hasTilt = true;
    reconcile.policy.tiltEnabled =
        m_requestedPolicy.tiltEnabled;
    reconcile.policy.hasTap = true;
    reconcile.policy.tapEnabled =
        m_requestedPolicy.tapEnabled;
    reconcile.policy.hasBlank = true;
    reconcile.policy.blankPolicy =
        m_requestedPolicy.blankPolicy;
    enqueueOperation(reconcile);
}

QJsonArray DisplayController::leaseDiagnostics() const
{
    QJsonArray leases;
    for (const Lease &lease : m_leases) {
        QJsonObject item;
        item[QStringLiteral("lease_id")] = lease.id;
        item[QStringLiteral("owner")] = lease.owner;
        item[QStringLiteral("purpose")] = lease.purpose;
        item[QStringLiteral("ttl_ms")] = lease.ttlMs;
        item[QStringLiteral("expires_at_ms")] = lease.expiresAtMs;
        item[QStringLiteral("created_at_ms")] = lease.createdAtMs;
        leases.append(item);
    }
    return leases;
}

QJsonObject DisplayController::policyDiagnostics(
    const Policy &policy) const
{
    QJsonObject result;
    result[QStringLiteral("aod_enabled")] = policy.aodEnabled;
    result[QStringLiteral("tilt_enabled")] = policy.tiltEnabled;
    result[QStringLiteral("tap_enabled")] = policy.tapEnabled;
    result[QStringLiteral("blank_policy")] = policy.blankPolicy;
    return result;
}

QJsonObject DisplayController::touchDiagnosticsJson() const
{
    QJsonObject touch;
    touch[QStringLiteral("state")] = m_touchDiagnostics.state;
    touch[QStringLiteral("reason")] = m_touchDiagnostics.reason;
    touch[QStringLiteral("hardware_state")] =
        m_touchDiagnostics.hardwareState;
    touch[QStringLiteral("hardware_reason")] =
        m_touchDiagnostics.hardwareReason;
    touch[QStringLiteral("verified_at_ms")] =
        m_touchDiagnostics.verifiedAtMs;
    touch[QStringLiteral("owner")] = kTouchOwner;
    touch[QStringLiteral("policy_requested")] =
        m_requestedPolicy.tapEnabled
            ? QStringLiteral("enabled") : QStringLiteral("disabled");
    touch[QStringLiteral("policy_applied")] =
        m_appliedPolicy.tapEnabled
            ? QStringLiteral("enabled") : QStringLiteral("disabled");
    touch[QStringLiteral("easy_wake_gesture")] =
        m_touchDiagnostics.gesture;
    touch[QStringLiteral("sleep_status")] =
        m_touchDiagnostics.sleepStatus;
    touch[QStringLiteral("transition_fault")] = m_fault;
    touch[QStringLiteral("display_serialization")] =
        m_displayKnown && displayOn()
            ? QStringLiteral("display-on-verified")
            : QStringLiteral("display-on-required");
    touch[QStringLiteral("lease_ids")] = [this]() {
        QJsonArray ids;
        for (const Lease &lease : m_leases)
            ids.append(lease.id);
        return ids;
    }();
    return touch;
}

QString DisplayController::status() const
{
    if (!m_fault.isEmpty())
        return QStringLiteral("fault");
    if (!m_backendAvailable || !snapshotReady())
        return QStringLiteral("unknown");
    if (m_currentOperationId != 0 ||
        !m_operationQueue.isEmpty() ||
        m_initialQueriesPending != 0 ||
        !desiredStateApplied())
        return QStringLiteral("transitioning");
    return QStringLiteral("applied");
}

void DisplayController::publishState(bool force)
{
    const QJsonObject current = state();
    const QString serialized = QString::fromUtf8(
        QJsonDocument(current).toJson(QJsonDocument::Compact));
    if (!force && serialized == m_lastPublishedJson)
        return;
    ++m_generation;
    const QJsonObject next = state();
    m_lastPublishedJson = QString::fromUtf8(
        QJsonDocument(next).toJson(QJsonDocument::Compact));
    emit stateChanged(next);
}

void DisplayController::scheduleNativeInactivity()
{
    if (supportsInputPolicy() || !supportsDisplayLeases() ||
        !m_backendAvailable || !m_displayKnown || !displayOn() ||
        !m_leases.isEmpty() || !m_nativeInactivityArmed) {
        m_nativeInactivityTimer.stop();
        return;
    }
    if (!m_nativeInactivityTimer.isActive())
        m_nativeInactivityTimer.start(m_inactivityTimeoutMs);
}

void DisplayController::setBlankOwed(bool owed)
{
    if (supportsInputPolicy() || !supportsDisplayLeases()) {
        m_blankOwed = false;
        return;
    }
    m_blankOwed = owed;
    if (!owed) {
        m_blankRetries = 0;
        return;
    }
    armBlankWatchdog();
}

// A blank refused for a lease has already disarmed the inactivity timer. Arm
// it again, or nothing turns the panel off once the lease is gone.
void DisplayController::timePanelAfterLease()
{
    if (supportsInputPolicy() || !supportsDisplayLeases())
        return;
    m_nativeInactivityArmed = true;
    setBlankOwed(false);
}

void DisplayController::armBlankWatchdog(int delayMs)
{
    if (supportsInputPolicy() || !supportsDisplayLeases())
        return;
    if (delayMs <= 0 && m_blankWatchdogTimer.isActive())
        return;
    m_blankWatchdogTimer.start(
        delayMs > 0 ? delayMs : kBlankWatchdogBaseMs);
}

void DisplayController::onBlankWatchdog()
{
    if (supportsInputPolicy() || !supportsDisplayLeases())
        return;
    if (!m_backendAvailable) {
        armBlankWatchdog(kBlankWatchdogBackendDownMs);
        return;
    }
    if (m_displayKnown && !displayOn()) {
        setBlankOwed(false);
        return;
    }
    if (!m_leases.isEmpty()) {
        timePanelAfterLease();
        armBlankWatchdog(kBlankWatchdogBackendDownMs);
        return;
    }
    if (m_currentOperationId != 0 || !m_operationQueue.isEmpty() ||
        backendCallInFlight()) {
        armBlankWatchdog(kBlankWatchdogBaseMs);
        return;
    }
    if (!m_blankOwed) {
        if (m_nativeInactivityArmed && !m_nativeInactivityTimer.isActive()) {
            scheduleNativeInactivity();
            armBlankWatchdog(kBlankWatchdogBaseMs);
        } else {
            armBlankWatchdog(kBlankWatchdogBackendDownMs);
        }
        return;
    }
    // A blank was decided but the panel is still lit and nothing is working
    // on it: the earlier attempt failed or was dropped. Retry with backoff.
    ++m_blankReissues;
    qWarning() << "DisplayController: re-issuing blank, attempt"
               << m_blankReissues << "last failure" << m_lastBlankFailure;
    Operation blank;
    blank.type = OperationType::Display;
    blank.displayOn = false;
    blank.internal = true;
    const int delay = std::min(
        kBlankWatchdogBaseMs << std::min(m_blankRetries, 4),
        kBlankWatchdogMaxMs);
    m_blankRetries = std::min(m_blankRetries + 1, 4);
    armBlankWatchdog(delay);
    enqueueOperation(blank);
}

void DisplayController::markStateUnknown(const QString &reason)
{
    m_fault.clear();
    m_unknownReason = reason;
    m_faultRetryable = true;
    publishState(true);
}

void DisplayController::markStateFault(
    const QString &reason, bool retryable)
{
    m_fault = reason;
    m_unknownReason.clear();
    m_faultRetryable = retryable;
    publishState(true);
}

void DisplayController::clearFaultIfApplied()
{
    if (!m_backendAvailable || !snapshotReady())
        return;
    if ((m_fault.isEmpty() && m_unknownReason.isEmpty()) ||
        !desiredStateApplied())
        return;
    m_fault.clear();
    m_unknownReason.clear();
    m_faultRetryable = false;
}

QList<int> DisplayController::inactivityTimeoutChoicesMs()
{
    QList<int> choices;
    for (int ms : kInactivityTimeoutChoicesMs)
        choices.append(ms);
    return choices;
}

void DisplayController::setInactivityTimeoutStatePath(const QString &path)
{
    m_inactivityTimeoutStatePath = path;
    loadInactivityTimeout();
}

void DisplayController::loadInactivityTimeout()
{
    m_inactivityTimeoutMs = kDefaultInactivityTimeoutMs;
    if (m_inactivityTimeoutStatePath.isEmpty())
        return;
    QFile file(m_inactivityTimeoutStatePath);
    if (!file.open(QIODevice::ReadOnly))
        return;
    bool ok = false;
    const int ms = file.readAll().trimmed().toInt(&ok);
    if (ok && inactivityTimeoutChoicesMs().contains(ms))
        m_inactivityTimeoutMs = ms;
}

bool DisplayController::setInactivityTimeoutMs(int ms)
{
    if (!inactivityTimeoutChoicesMs().contains(ms))
        return false;
    if (ms == m_inactivityTimeoutMs)
        return true;
    if (!m_inactivityTimeoutStatePath.isEmpty()) {
        QDir().mkpath(QFileInfo(m_inactivityTimeoutStatePath).absolutePath());
        QSaveFile file(m_inactivityTimeoutStatePath);
        if (!file.open(QIODevice::WriteOnly)) {
            qWarning() << "Display: cannot save inactivity timeout,"
                       << file.errorString();
            return false;
        }
        file.write(QByteArray::number(ms));
        if (!file.commit()) {
            qWarning() << "Display: cannot save inactivity timeout,"
                       << file.errorString();
            return false;
        }
    }
    m_inactivityTimeoutMs = ms;
    // A shorter timeout than the one a pending blank was armed with should
    // take effect at once rather than waiting for the next interaction.
    if (m_nativeInactivityArmed && m_nativeInactivityTimer.isActive())
        m_nativeInactivityTimer.start(m_inactivityTimeoutMs);
    return true;
}


