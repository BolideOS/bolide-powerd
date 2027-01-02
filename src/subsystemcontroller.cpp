#include "subsystemcontroller.h"

#include <QDateTime>
#include <QDebug>
#include <QJsonArray>
#include <QProcess>
#include <chrono>
#include <thread>
#include <utility>
#include <atomic>

namespace {

constexpr int kStatusTimeoutMs = 5000;
constexpr int kAsyncRetryDelayMs = 5000;
constexpr int kTouchAsyncRetryDelayMs = 250;
// Each status probe forks a shell that forks more. A transaction therefore
// reuses a recent verified observation instead of re-probing every subsystem:
// stopped subsystems nobody asks for stay trusted for 30 minutes, and
// subsystems that stay required are trusted for 2 minutes (enough to cover
// the acquire and release transactions of one sensor lease burst).
constexpr qint64 kStoppedObservationTrustMs = 30LL * 60 * 1000;
constexpr qint64 kActiveObservationTrustMs = 2LL * 60 * 1000;

const QStringList kSubsystems = {
    QStringLiteral("wifi"),
    QStringLiteral("bluetooth"),
    QStringLiteral("audio"),
    QStringLiteral("modem"),
    QStringLiteral("gnss"),
    QStringLiteral("sensors"),
    QStringLiteral("touch")
};

QString subsystemUnit(const QString &subsystem)
{
    return QStringLiteral("bolide-subsystem@%1.service").arg(subsystem);
}

QMap<QString, QSet<QString>> withoutTouch(QMap<QString, QSet<QString>> requirements)
{
    for (auto it = requirements.begin(); it != requirements.end();) {
        it.value().remove(QStringLiteral("touch"));
        if (it.value().isEmpty())
            it = requirements.erase(it);
        else
            ++it;
    }
    return requirements;
}

bool terminalDegradedStop(const QString &subsystem,
                          const SubsystemController::State &state)
{
    QString allowedPrefix;
    if (subsystem == QLatin1String("wifi")) {
        allowedPrefix = QStringLiteral("wifi-collapse-");
    } else if (subsystem == QLatin1String("audio")) {
        allowedPrefix = QStringLiteral("audio-collapse-");
    } else if (subsystem == QLatin1String("modem")) {
        allowedPrefix = QStringLiteral("modem-collapse-");
    } else if (subsystem == QLatin1String("bluetooth")) {
        allowedPrefix = QStringLiteral("bluetooth-collapse-");
    } else {
        return false;
    }
    return state.value == QLatin1String("degraded") &&
        state.hardwareValue == QLatin1String("degraded") &&
        !state.hardwareReason.isEmpty() &&
        state.hardwareReason.startsWith(allowedPrefix) &&
        state.reason ==
            QStringLiteral("consumers-stopped;hardware-degraded:") +
                state.hardwareReason;
}

bool verifiedStop(const QString &subsystem,
                  const SubsystemController::State &state)
{
    if (subsystem == QLatin1String("touch")) {
        return state.value == QLatin1String("inactive") &&
            state.reason ==
                QLatin1String("consumers-stopped-hardware-stopped") &&
            state.hardwareValue == QLatin1String("inactive") &&
            state.hardwareReason == QLatin1String("stopped");
    }
    return (state.value == QLatin1String("inactive") &&
            state.hardwareValue == QLatin1String("inactive")) ||
        terminalDegradedStop(subsystem, state);
}

bool terminalUnownedHardwareFault(const QString &subsystem,
                                 const SubsystemController::State &state)
{
    if (subsystem == QLatin1String("touch"))
        return false;
    if (state.hardwareValue != QLatin1String("faulted"))
        return false;
    if (state.value == QLatin1String("active") ||
        state.value == QLatin1String("starting")) {
        return false;
    }
    if (subsystem == QLatin1String("wifi")) {
        return state.hardwareReason ==
            QLatin1String("wcnss-state-not-offline:OFFLINING");
    } else if (subsystem == QLatin1String("audio")) {
        return state.hardwareReason ==
            QLatin1String("adsp-state-not-offline:OFFLINING") ||
            state.hardwareReason ==
                QLatin1String("audio-modem-state-not-offline:OFFLINING");
    } else if (subsystem == QLatin1String("modem")) {
        return state.hardwareReason ==
            QLatin1String("modem-state-not-offline:OFFLINING");
    }
    return false;
}

bool verifiedStart(const QString &subsystem,
                   const SubsystemController::State &state)
{
    if (subsystem == QLatin1String("touch")) {
        return state.value == QLatin1String("active") &&
            state.reason == QLatin1String("easy-wake-ready") &&
            state.hardwareValue == QLatin1String("active") &&
            state.hardwareReason == QLatin1String("easy-wake-enabled");
    }
    return state.value == QLatin1String("active") &&
        state.hardwareValue == QLatin1String("active");
}

// A degraded state whose cause cannot clear by waiting or retrying.
bool permanentStartDegradation(const SubsystemController::State &state)
{
    return state.value == QLatin1String("degraded") &&
        SubsystemController::isPermanentStartFailure(state.reason);
}

SubsystemController::State readStateWithRunner(
    SubsystemCommandRunner &runner, const QString &subsystem);

SubsystemController::State waitForSubsystemState(
    SubsystemCommandRunner &runner, const QString &subsystem,
    bool start, bool *timedOut, bool *cancelled = nullptr,
    const std::atomic<bool> *shutdownRequested = nullptr)
{
    if (timedOut)
        *timedOut = false;
    if (cancelled)
        *cancelled = false;
    const qint64 deadline =
        QDateTime::currentMSecsSinceEpoch() + runner.jobDeadlineMs();
    for (;;) {
        if (shutdownRequested && shutdownRequested->load()) {
            if (cancelled)
                *cancelled = true;
            return readStateWithRunner(runner, subsystem);
        }
        const SubsystemController::State state =
            readStateWithRunner(runner, subsystem);
        if (start ? verifiedStart(subsystem, state)
                  : (verifiedStop(subsystem, state) ||
                     terminalUnownedHardwareFault(subsystem, state))) {
            return state;
        }
        if (start && permanentStartDegradation(state))
            return state;
        if (QDateTime::currentMSecsSinceEpoch() >= deadline) {
            if (timedOut)
                *timedOut = true;
            return state;
        }
        const int pollMs = runner.jobPollIntervalMs();
        if (pollMs > 0)
            std::this_thread::sleep_for(
                std::chrono::milliseconds(pollMs));
    }
}

SubsystemController::State readStateWithRunner(
    SubsystemCommandRunner &runner, const QString &subsystem)
{
    const SubsystemCommandRunner::Result result = runner.run(
        QStringLiteral("/usr/libexec/bolide-subsystemctl"),
        {QStringLiteral("status"), subsystem}, kStatusTimeoutMs);
    SubsystemController::State state;
    state.verifiedAtMs = QDateTime::currentMSecsSinceEpoch();
    if (!result.success) {
        state.value = QStringLiteral("unknown");
        state.reason = result.error.isEmpty()
            ? QStringLiteral("status-command-failed") : result.error;
        return state;
    }
    for (const QString &line :
         result.output.split(QLatin1Char('\n'), QString::SkipEmptyParts)) {
        const QStringList parts =
            line.split(QLatin1Char(' '), QString::SkipEmptyParts);
        if (parts.size() < 2)
            continue;
        if (parts.first() == subsystem) {
            state.value = parts.at(1);
            state.reason = parts.mid(2).join(QLatin1Char(' '));
        } else if (parts.first() ==
                   QStringLiteral("hardware-") + subsystem) {
            state.hardwareValue = parts.at(1);
            state.hardwareReason =
                parts.mid(2).join(QLatin1Char(' '));
        } else if (parts.first() ==
                   QLatin1String("touch-diagnostics")) {
            for (const QString &field : parts.mid(1)) {
                const int equal = field.indexOf(QLatin1Char('='));
                if (equal <= 0)
                    continue;
                const QString key = field.left(equal);
                const QString value = field.mid(equal + 1);
                if (key == QLatin1String("sleep_status"))
                    state.touchSleepStatus = value;
                else if (key == QLatin1String("gesture"))
                    state.touchGesture = value;
            }
        }
    }
    return state;
}

} // namespace

struct SubsystemController::AsyncResult {
    bool success = true;
    bool rollbackBlocked = false;
    QString subsystem;
    QString reason;
    QMap<QString, State> states;
    QMap<QString, QSet<QString>> applied;
    // Subsystems that stayed permanently degraded (reason cannot clear).
    QMap<QString, QString> unavailable;
};

SubsystemCommandRunner::Result ProcessSubsystemCommandRunner::run(
    const QString &program, const QStringList &arguments, int timeoutMs)
{
    Result result;
    if (program == QLatin1String("/bin/systemctl") &&
        (arguments.contains(QStringLiteral("start")) ||
         arguments.contains(QStringLiteral("stop")) ||
         arguments.contains(QStringLiteral("restart")))) {
        qint64 pid = 0;
        if (!QProcess::startDetached(
                program, arguments, QString(), &pid)) {
            result.error = QStringLiteral("systemctl submission failed");
            return result;
        }
        result.success = true;
        result.exitCode = 0;
        return result;
    }
    QProcess process;
    process.setProgram(program);
    process.setArguments(arguments);
    process.start();
    if (!process.waitForStarted(qMin(5000, timeoutMs))) {
        result.error = process.errorString();
        return result;
    }
    if (!process.waitForFinished(timeoutMs)) {
        result.error = QStringLiteral("command timed out");
        return result;
    }
    result.exitCode = process.exitCode();
    result.output = QString::fromLocal8Bit(process.readAllStandardOutput()).trimmed();
    result.error = QString::fromLocal8Bit(process.readAllStandardError()).trimmed();
    result.success = result.exitCode == 0;
    return result;
}

SubsystemController::SubsystemController(QObject *parent)
    : SubsystemController(
          new ProcessSubsystemCommandRunner(), true, parent)
{
    m_ownsRunner = true;
}

SubsystemController::SubsystemController(SubsystemCommandRunner *runner,
                                         QObject *parent)
    : SubsystemController(runner, false, parent)
{
}

SubsystemController::SubsystemController(
    SubsystemCommandRunner *runner, bool asyncTransactions,
    QObject *parent)
    : QObject(parent)
    , m_runner(runner)
    , m_ownsRunner(false)
    , m_asyncTransactions(asyncTransactions)
    , m_shutdownRequested(false)
    , m_asyncThread(nullptr)
    , m_stateRefreshThread(nullptr)
    , m_transitioning(false)
    , m_initialized(false)
    , m_initializationRequested(false)
    , m_sensorStartupResetPending(true)
    , m_asyncAttemptCount(0)
{
    m_retryTimer.setTimerType(Qt::CoarseTimer);
    connect(&m_retryTimer, &QTimer::timeout,
            this, &SubsystemController::retryPendingTransactions);
    m_asyncKickTimer.setSingleShot(true);
    m_asyncKickTimer.setTimerType(Qt::CoarseTimer);
    connect(&m_asyncKickTimer, &QTimer::timeout,
            this, &SubsystemController::beginAsyncRequirements);
}

SubsystemController::~SubsystemController()
{
    m_shutdownRequested.store(true);
    if (m_asyncThread) {
        if (m_asyncThread->joinable())
            m_asyncThread->join();
        delete m_asyncThread;
    }
    if (m_stateRefreshThread) {
        if (m_stateRefreshThread->joinable())
            m_stateRefreshThread->join();
        delete m_stateRefreshThread;
    }
    if (m_ownsRunner)
        delete m_runner;
}

const QStringList &SubsystemController::knownSubsystems()
{
    return kSubsystems;
}

bool SubsystemController::validSubsystem(const QString &subsystem)
{
    return kSubsystems.contains(subsystem);
}

bool SubsystemController::isPermanentStartFailure(const QString &reason)
{
    return reason == QLatin1String("gnss-provider-not-installed");
}

bool SubsystemController::setRequirements(
    const QString &owner, const QSet<QString> &subsystems,
    const QString &reason)
{
    if (owner.trimmed().isEmpty())
        return false;
    if (m_ownsRunner)
        return requestRequirements(owner, subsystems, reason);
    if (isTransitioning()) {
        recordFailure(
            owner, QStringLiteral("transition"),
            QStringLiteral("transition_pending"));
        return false;
    }

    QSet<QString> normalized;
    for (const QString &subsystem : subsystems) {
        const QString value = subsystem.trimmed().toLower();
        if (!validSubsystem(value)) {
            recordFailure(owner, value, QStringLiteral("unsupported subsystem"));
            return false;
        }
        normalized.insert(value);
    }

    if (normalized.isEmpty())
        m_requestedRequirements.remove(owner);
    else
        m_requestedRequirements[owner] = normalized;
    normalized = withoutDenied(owner, normalized);
    m_intendedRequirements[owner] = normalized;
    m_ownerReasons[owner] = reason;
    return applyRequirements(owner, normalized, reason);
}

bool SubsystemController::requestRequirements(
    const QString &owner, const QSet<QString> &subsystems,
    const QString &reason)
{
    if (owner.trimmed().isEmpty())
        return false;
    QSet<QString> normalized;
    for (const QString &subsystem : subsystems) {
        const QString value = subsystem.trimmed().toLower();
        if (!validSubsystem(value)) {
            recordFailure(owner, value, QStringLiteral("unsupported subsystem"));
            return false;
        }
        normalized.insert(value);
    }
    if (normalized.isEmpty())
        m_requestedRequirements.remove(owner);
    else
        m_requestedRequirements[owner] = normalized;
    normalized = withoutDenied(owner, normalized);
    m_initializationRequested = true;
    if (normalized.isEmpty() &&
        m_appliedRequirements.value(owner).isEmpty()) {
        m_intendedRequirements.remove(owner);
        m_ownerReasons.remove(owner);
        m_appliedRequirements.remove(owner);
        queueAsyncRequirements();
        return true;
    }
    if (m_intendedRequirements.value(owner) != normalized)
        m_asyncAttemptCount = 0;
    m_intendedRequirements[owner] = normalized;
    m_ownerReasons[owner] = reason;
    queueAsyncRequirements();
    return true;
}

void SubsystemController::queueAsyncRequirements()
{
    if (m_transitioning) {
        m_lastError = QStringLiteral("transitioning");
        return;
    }
    if (!m_asyncKickTimer.isActive())
        m_asyncKickTimer.start(0);
}

void SubsystemController::requestShutdown()
{
    m_shutdownRequested.store(true);
    m_retryTimer.stop();
    m_asyncKickTimer.stop();
}

void SubsystemController::beginAsyncRequirements()
{
    const bool requirementsApplied =
        m_intendedRequirements == m_appliedRequirements;
    if (m_transitioning ||
        (requirementsApplied && !m_sensorStartupResetPending &&
         m_lastError.isEmpty())) {
        if (!m_initialized && m_initializationRequested &&
            requirementsApplied && !m_sensorStartupResetPending) {
            m_initialized = true;
            emit initializationComplete(true);
        }
        return;
    }
    const bool settled = m_initialized && !m_sensorStartupResetPending &&
        m_lastError.isEmpty();
    m_transitioning = true;
    ++m_asyncAttemptCount;
    m_lastError = QStringLiteral("transitioning");
    emit transitionStateChanged(true, m_lastError);
    m_asyncSnapshot = m_intendedRequirements;
    const bool resetSensors = m_sensorStartupResetPending;
    // A settled touch-only change must not wait on unrelated vendor services.
    const auto touch = QStringLiteral("touch");
    const bool touchOnly = settled &&
        appliedUnion().contains(touch) != desiredUnion().contains(touch) &&
        withoutTouch(m_appliedRequirements) == withoutTouch(m_asyncSnapshot);

    QMap<QString, State> trusted =
        settled && !resetSensors && !touchOnly
            ? trustedObservations(m_asyncSnapshot) : QMap<QString, State>();
    if (m_touchOwnedByDisplay && !desiredUnion().contains(touch)) {
        State &state = trusted[touch];
        state = State();
        state.value = QStringLiteral("inactive");
        state.reason = QStringLiteral("consumers-stopped-hardware-stopped");
        state.hardwareValue = QStringLiteral("inactive");
        state.hardwareReason = QStringLiteral("stopped");
        state.verifiedAtMs = QDateTime::currentMSecsSinceEpoch();
    }

    if (!m_asyncTransactions) {
        const AsyncResult result =
            executeAsyncRequirements(
                m_asyncSnapshot, *m_runner,
                resetSensors, touchOnly, nullptr, trusted);
        handleAsyncResult(result);
        return;
    }

    const auto snapshot = m_asyncSnapshot;
    m_asyncThread = new std::thread(
        [this, snapshot, resetSensors, touchOnly, trusted]() {
        ProcessSubsystemCommandRunner processRunner;
        SubsystemCommandRunner &runner =
            m_ownsRunner ? processRunner : *m_runner;
        const AsyncResult result =
            executeAsyncRequirements(
                snapshot, runner, resetSensors, touchOnly,
                &m_shutdownRequested, trusted);
        QMetaObject::invokeMethod(
            this, [this, result]() { handleAsyncResult(result); },
            Qt::QueuedConnection);
    });
}

bool SubsystemController::clearRequirements(
    const QString &owner, const QString &reason)
{
    if (m_ownsRunner || isTransitioning())
        return requestRequirements(
            owner, QSet<QString>(), reason);
    return setRequirements(owner, QSet<QString>(), reason);
}

QSet<QString> SubsystemController::withoutDenied(
    const QString &owner, const QSet<QString> &subsystems) const
{
    if (m_deniedSubsystems.isEmpty() || owner == m_deniedExemptOwner)
        return subsystems;
    QSet<QString> result = subsystems;
    result.subtract(m_deniedSubsystems);
    return result;
}

void SubsystemController::setDeniedSubsystems(
    const QSet<QString> &subsystems, const QString &exemptOwner)
{
    if (m_deniedSubsystems == subsystems &&
        m_deniedExemptOwner == exemptOwner)
        return;
    m_deniedSubsystems = subsystems;
    m_deniedExemptOwner = exemptOwner;
    const QMap<QString, QSet<QString>> requested = m_requestedRequirements;
    for (auto it = requested.constBegin(); it != requested.constEnd(); ++it) {
        requestRequirements(
            it.key(), it.value(),
            m_ownerReasons.value(it.key(),
                                 QStringLiteral("denied subsystems changed")));
    }
}

void SubsystemController::cancelPendingRequirements(
    const QString &owner, const QString &reason)
{
    auto applied = m_appliedRequirements.constFind(owner);
    if (applied == m_appliedRequirements.constEnd()) {
        m_intendedRequirements.remove(owner);
        m_requestedRequirements.remove(owner);
        m_ownerReasons.remove(owner);
    } else {
        m_intendedRequirements[owner] = applied.value();
        m_requestedRequirements[owner] = applied.value();
        m_ownerReasons[owner] = reason;
    }

    bool pending = false;
    for (auto it = m_intendedRequirements.constBegin();
         it != m_intendedRequirements.constEnd(); ++it) {
        if (m_appliedRequirements.value(it.key()) != it.value()) {
            pending = true;
            break;
        }
    }
    if (!pending)
        m_retryTimer.stop();
}

SubsystemController::AsyncResult
SubsystemController::executeAsyncRequirements(
    const QMap<QString, QSet<QString>> &requirements,
    SubsystemCommandRunner &runner,
    bool resetSensors, bool touchOnly,
    const std::atomic<bool> *shutdownRequested,
    const QMap<QString, State> &trusted)
{
    AsyncResult result;
    QSet<QString> desired;
    for (auto it = requirements.constBegin();
         it != requirements.constEnd(); ++it)
        desired.unite(it.value());

    const QStringList startOrder = touchOnly ? QStringList{QStringLiteral("touch")} : QStringList{
        QStringLiteral("sensors"),
        QStringLiteral("wifi"),
        QStringLiteral("bluetooth"),
        QStringLiteral("gnss"),
        QStringLiteral("modem"),
        QStringLiteral("audio"),
        QStringLiteral("touch")
    };
    QSet<QString> activeUnits;
    const auto &observedSubsystems = touchOnly ? startOrder : knownSubsystems();
    for (const QString &subsystem : observedSubsystems) {
        if (shutdownRequested && shutdownRequested->load()) {
            result.success = false;
            result.rollbackBlocked = true;
            result.subsystem = QStringLiteral("shutdown");
            result.reason = QStringLiteral("shutdown-requested");
            return result;
        }
        if (!touchOnly && trusted.contains(subsystem)) {
            result.states[subsystem] = trusted.value(subsystem);
            continue;
        }
        State state = readStateWithRunner(runner, subsystem);
        if (!touchOnly) {
            const auto unit = runner.run(
                QStringLiteral("/bin/systemctl"),
                {QStringLiteral("is-active"), subsystemUnit(subsystem)}, 750);
            if (unit.success)
                activeUnits.insert(subsystem);
        }
        result.states[subsystem] = state;
    }

    // Starting an already-active sensor service does not prove that sessions
    // from a previous powerd process were released. Recycle the bundle once.
    if (resetSensors) {
        const QString subsystem = QStringLiteral("sensors");
        State &state = result.states[subsystem];
        SubsystemCommandRunner::Result submitted;
        if (activeUnits.contains(subsystem)) {
            submitted = runner.run(
                QStringLiteral("/bin/systemctl"),
                {QStringLiteral("--no-block"), QStringLiteral("stop"),
                 subsystemUnit(subsystem)}, 5000);
        } else {
            submitted = runner.run(
                QStringLiteral("/usr/libexec/bolide-subsystemctl"),
                {QStringLiteral("stop"), subsystem},
                runner.jobDeadlineMs());
        }
        if (!submitted.success) {
            state = readStateWithRunner(runner, subsystem);
            result.success = false;
            result.subsystem = subsystem;
            result.reason = submitted.error.isEmpty()
                ? QStringLiteral("startup-sensor-reset-failed")
                : submitted.error;
            return result;
        }

        bool timedOut = false;
        bool cancelled = false;
        state = waitForSubsystemState(
            runner, subsystem, false, &timedOut, &cancelled,
            shutdownRequested);
        if (cancelled) {
            result.success = false;
            result.rollbackBlocked = true;
            result.subsystem = subsystem;
            result.reason = QStringLiteral("shutdown-requested");
            return result;
        }
        if (!verifiedStop(subsystem, state)) {
            result.success = false;
            result.subsystem = subsystem;
            result.reason = timedOut
                ? QStringLiteral("startup-sensor-reset-timeout:") +
                    state.reason
                : QStringLiteral("startup-sensor-reset-unverified:") +
                    state.reason;
            result.rollbackBlocked = timedOut;
            return result;
        }
        activeUnits.remove(subsystem);
    }

    QStringList started;
    QStringList stopped;
    for (const QString &subsystem : startOrder) {
        State &state = result.states[subsystem];
        if (!desired.contains(subsystem) ||
            verifiedStart(subsystem, state)) {
            continue;
        }
        // A provider that is not installed cannot be started by retrying.
        // Leave it degraded so the rest of the profile still applies and the
        // transaction settles instead of failing every few seconds.
        if (permanentStartDegradation(state)) {
            result.unavailable.insert(subsystem, state.reason);
            continue;
        }
        const bool restart =
            activeUnits.contains(subsystem);
        SubsystemCommandRunner::Result submitted;
        submitted = runner.run(
            QStringLiteral("/bin/systemctl"),
            {QStringLiteral("--no-block"),
             restart ? QStringLiteral("restart")
                     : QStringLiteral("start"),
             subsystemUnit(subsystem)}, 5000);
        if (!submitted.success) {
            state = readStateWithRunner(runner, subsystem);
            result.states[subsystem] = state;
            if (verifiedStart(subsystem, state)) {
                started.append(subsystem);
                continue;
            }
            result.success = false;
            result.subsystem = subsystem;
            result.reason = submitted.error.isEmpty()
                ? (restart
                       ? QStringLiteral("restart-submission-failed")
                       : QStringLiteral("start-submission-failed"))
                : submitted.error;
            break;
        }
        bool timedOut = false;
        bool cancelled = false;
        state = waitForSubsystemState(
            runner, subsystem, true, &timedOut, &cancelled,
            shutdownRequested);
        if (cancelled) {
            result.success = false;
            result.rollbackBlocked = true;
            result.subsystem = subsystem;
            result.reason = QStringLiteral("shutdown-requested");
            break;
        }
        if (!verifiedStart(subsystem, state)) {
            if (permanentStartDegradation(state)) {
                result.unavailable.insert(subsystem, state.reason);
                continue;
            }
            result.success = false;
            result.subsystem = subsystem;
            result.reason = timedOut
                ? QStringLiteral("start-verification-timeout:") +
                    state.reason
                : state.reason;
            result.rollbackBlocked =
                state.value == QLatin1String("starting") ||
                state.value == QLatin1String("transitioning") ||
                state.hardwareValue ==
                    QLatin1String("transitioning") ||
                timedOut;
            break;
        }
        started.append(subsystem);
    }

    if (result.success) {
        for (auto it = startOrder.crbegin();
             it != startOrder.crend(); ++it) {
            const QString &subsystem = *it;
            State &state = result.states[subsystem];
            const bool live =
                activeUnits.contains(subsystem) ||
                state.value == QLatin1String("active") ||
                state.value == QLatin1String("degraded") ||
                state.value == QLatin1String("faulted") ||
                state.value == QLatin1String("starting") ||
                state.value == QLatin1String("stopping") ||
                state.hardwareValue == QLatin1String("active") ||
                state.hardwareValue == QLatin1String("degraded") ||
                state.hardwareValue == QLatin1String("faulted");
            // The ADSP shares the modem Q6 and rmt_storage, so a live modem
            // is owned by the audio stack while audio is required. Stopping
            // it then always fails and would wedge the transaction.
            const bool heldByAudio =
                subsystem == QLatin1String("modem") &&
                desired.contains(QStringLiteral("audio"));
            const bool needsStop = !desired.contains(subsystem) &&
                !heldByAudio &&
                !verifiedStop(subsystem, state) &&
                !(!activeUnits.contains(subsystem) &&
                  terminalUnownedHardwareFault(subsystem, state)) &&
                (subsystem == QLatin1String("touch") || live);
            if (!needsStop)
                continue;
            SubsystemCommandRunner::Result submitted;
            if (touchOnly && subsystem == QLatin1String("touch")) {
                submitted = runner.run(
                    QStringLiteral("/usr/libexec/bolide-subsystemctl"),
                    {QStringLiteral("hardware-stop"), subsystem},
                    runner.jobDeadlineMs());
                if (submitted.success) {
                    const auto subsystemStop = runner.run(
                        QStringLiteral("/bin/systemctl"),
                        {QStringLiteral("--no-block"),
                         QStringLiteral("stop"),
                         subsystemUnit(subsystem)}, 5000);
                    if (!subsystemStop.success) {
                        submitted = subsystemStop;
                    } else {
                        submitted = runner.run(
                            QStringLiteral("/bin/systemctl"),
                            {QStringLiteral("--no-block"),
                             QStringLiteral("stop"),
                             QStringLiteral(
                                 "bolide-hardware@%1.service")
                                 .arg(subsystem)}, 5000);
                    }
                }
            } else if (activeUnits.contains(subsystem)) {
                submitted = runner.run(
                    QStringLiteral("/bin/systemctl"),
                    {QStringLiteral("--no-block"), QStringLiteral("stop"),
                     subsystemUnit(subsystem)}, 5000);
            } else {
                submitted = runner.run(
                    QStringLiteral("/usr/libexec/bolide-subsystemctl"),
                    {QStringLiteral("stop"), subsystem},
                    runner.jobDeadlineMs());
            }
            if (!submitted.success) {
                state = readStateWithRunner(runner, subsystem);
                result.states[subsystem] = state;
                if (verifiedStop(subsystem, state)) {
                    stopped.append(subsystem);
                    continue;
                }
                if (!activeUnits.contains(subsystem) &&
                    terminalUnownedHardwareFault(subsystem, state)) {
                    stopped.append(subsystem);
                    continue;
                }
                result.success = false;
                result.subsystem = subsystem;
                result.reason = submitted.error.isEmpty()
                    ? QStringLiteral("stop-submission-failed")
                    : submitted.error;
                break;
            }
            bool timedOut = false;
            bool cancelled = false;
            state = waitForSubsystemState(
                runner, subsystem, false, &timedOut, &cancelled,
                shutdownRequested);
            if (cancelled) {
                result.success = false;
                result.rollbackBlocked = true;
                result.subsystem = subsystem;
                result.reason =
                    QStringLiteral("shutdown-requested");
                break;
            }
            if (!verifiedStop(subsystem, state)) {
                if (!activeUnits.contains(subsystem) &&
                    terminalUnownedHardwareFault(subsystem, state)) {
                    stopped.append(subsystem);
                    continue;
                }
                result.success = false;
                result.subsystem = subsystem;
                result.reason = timedOut
                    ? QStringLiteral("stop-verification-timeout:") +
                        state.reason
                    : state.reason;
                result.rollbackBlocked =
                    state.value == QLatin1String("stopping") ||
                    state.value == QLatin1String("transitioning") ||
                    state.hardwareValue ==
                        QLatin1String("transitioning") ||
                    timedOut;
                break;
            }
            stopped.append(subsystem);
        }
    }

    if (!result.success && !result.rollbackBlocked) {
        for (auto it = started.crbegin(); it != started.crend(); ++it) {
            if (touchOnly && *it == QLatin1String("touch")) {
                runner.run(
                    QStringLiteral("/usr/libexec/bolide-subsystemctl"),
                    {QStringLiteral("hardware-stop"), *it},
                    runner.jobDeadlineMs());
                runner.run(
                    QStringLiteral("/bin/systemctl"),
                    {QStringLiteral("--no-block"),
                     QStringLiteral("stop"),
                     subsystemUnit(*it)}, 5000);
                runner.run(
                    QStringLiteral("/bin/systemctl"),
                    {QStringLiteral("--no-block"),
                     QStringLiteral("stop"),
                     QStringLiteral("bolide-hardware@touch.service")},
                    5000);
            } else {
                runner.run(
                    QStringLiteral("/bin/systemctl"),
                    {QStringLiteral("--no-block"), QStringLiteral("stop"),
                     subsystemUnit(*it)}, 5000);
            }
            bool timedOut = false;
            bool cancelled = false;
            result.states[*it] = waitForSubsystemState(
                runner, *it, false, &timedOut, &cancelled,
                shutdownRequested);
            if (cancelled)
                break;
            if (timedOut)
                break;
        }
        for (auto it = stopped.crbegin(); it != stopped.crend(); ++it) {
            runner.run(
                QStringLiteral("/bin/systemctl"),
                {QStringLiteral("--no-block"), QStringLiteral("start"),
                 subsystemUnit(*it)}, 5000);
            bool timedOut = false;
            bool cancelled = false;
            result.states[*it] = waitForSubsystemState(
                runner, *it, true, &timedOut, &cancelled,
                shutdownRequested);
            if (cancelled)
                break;
            if (timedOut)
                break;
        }
    } else {
        result.applied = requirements;
    }
    return result;
}

QMap<QString, SubsystemController::State>
SubsystemController::trustedObservations(
    const QMap<QString, QSet<QString>> &requirements) const
{
    QSet<QString> desired;
    for (auto it = requirements.constBegin();
         it != requirements.constEnd(); ++it)
        desired.unite(it.value());
    const QSet<QString> applied = appliedUnion();
    const qint64 now = QDateTime::currentMSecsSinceEpoch();

    QMap<QString, State> trusted;
    for (const QString &subsystem : knownSubsystems()) {
        const auto cached = m_states.constFind(subsystem);
        if (cached == m_states.constEnd())
            continue;
        const qint64 age = now - cached->verifiedAtMs;
        if (cached->verifiedAtMs <= 0 || age < 0)
            continue;
        const bool wanted = desired.contains(subsystem);
        const bool running = applied.contains(subsystem);
        if (!wanted && !running) {
            if (age <= kStoppedObservationTrustMs &&
                verifiedStop(subsystem, *cached)) {
                trusted.insert(subsystem, *cached);
            }
        } else if (wanted && running) {
            if (age <= kActiveObservationTrustMs &&
                verifiedStart(subsystem, *cached)) {
                trusted.insert(subsystem, *cached);
            }
        }
    }
    return trusted;
}

void SubsystemController::pruneSettledOwners()
{
    // Drop owners whose intended and applied demand are both empty. An owner
    // with newer non-empty intent, or still-applied demand, is kept.
    for (auto it = m_appliedRequirements.begin();
         it != m_appliedRequirements.end();) {
        const QString owner = it.key();
        if (it.value().isEmpty() &&
            m_intendedRequirements.value(owner).isEmpty()) {
            it = m_appliedRequirements.erase(it);
            m_intendedRequirements.remove(owner);
            m_ownerReasons.remove(owner);
        } else {
            ++it;
        }
    }
    for (auto it = m_intendedRequirements.begin();
         it != m_intendedRequirements.end();) {
        if (it.value().isEmpty() &&
            !m_appliedRequirements.contains(it.key())) {
            m_ownerReasons.remove(it.key());
            it = m_intendedRequirements.erase(it);
        } else {
            ++it;
        }
    }
}

void SubsystemController::handleAsyncResult(const AsyncResult &result)
{
    if (m_asyncThread) {
        if (m_asyncThread->joinable())
            m_asyncThread->join();
        delete m_asyncThread;
        m_asyncThread = nullptr;
    }
    for (auto it = result.states.constBegin();
         it != result.states.constEnd(); ++it) {
        const State previous = m_states.value(it.key());
        m_states[it.key()] = it.value();
        if (previous.value != it->value ||
            previous.reason != it->reason) {
            emit subsystemStateChanged(
                it.key(), it->value, it->reason);
        }
    }
    m_transitioning = false;
    if (result.success) {
        m_asyncAttemptCount = 0;
        m_sensorStartupResetPending = false;
        m_appliedRequirements = result.applied;
        m_lastError.clear();
        for (auto it = result.unavailable.constBegin();
             it != result.unavailable.constEnd(); ++it) {
            emit transitionFailed(it.key(), it.value());
        }
        for (auto it = result.applied.constBegin();
             it != result.applied.constEnd(); ++it)
            emit requirementsApplied(it.key());
        pruneSettledOwners();
    } else {
        m_lastError = result.reason.isEmpty()
            ? QStringLiteral("transition_failed") : result.reason;
        recordFailure(QStringLiteral("startup"), result.subsystem, m_lastError);
    }
    emit transitionStateChanged(false, m_lastError);
    if (m_initializationRequested) {
        if (result.success &&
            m_intendedRequirements == m_appliedRequirements &&
            !m_initialized) {
            m_initialized = true;
            emit initializationComplete(true);
        } else if (!result.success && !m_initialized) {
            emit initializationComplete(false);
        }
    }
    if (m_intendedRequirements != m_appliedRequirements || !result.success) {
        const auto touch = QStringLiteral("touch");
        const bool touchOnlyRetry =
            withoutTouch(m_intendedRequirements) ==
                withoutTouch(m_appliedRequirements) &&
            desiredUnion().contains(touch) !=
                appliedUnion().contains(touch);
        if (result.success ||
            m_asyncAttemptCount < MAX_ASYNC_REQUIREMENTS_ATTEMPTS) {
            m_asyncKickTimer.start(
                result.success
                    ? 0
                    : touchOnlyRetry
                        ? kTouchAsyncRetryDelayMs
                        : kAsyncRetryDelayMs);
        } else {
            m_lastError += QStringLiteral(":retry-budget-exhausted");
        }
    } else {
        m_retryTimer.stop();
    }
}

bool SubsystemController::applyRequirements(
    const QString &owner, const QSet<QString> &subsystems,
    const QString &reason)
{
    const QSet<QString> currentApplied = appliedUnion();
    QSet<QString> target;
    for (auto it = m_appliedRequirements.constBegin();
         it != m_appliedRequirements.constEnd(); ++it) {
        if (it.key() != owner)
            target.unite(it.value());
    }
    target.unite(subsystems);

    const QStringList startOrder = {
        QStringLiteral("sensors"),
        QStringLiteral("wifi"),
        QStringLiteral("bluetooth"),
        QStringLiteral("gnss"),
        QStringLiteral("modem"),
        QStringLiteral("audio"),
        QStringLiteral("touch")
    };
    QStringList started;
    QStringList stopped;

    for (const QString &subsystem : startOrder) {
        if (!target.contains(subsystem) || currentApplied.contains(subsystem))
            continue;
        if (!startSubsystem(subsystem)) {
            const QString failure = state(subsystem).reason;
            rollbackStart(started, stopped);
            recordFailure(owner, subsystem, failure);
            if (!m_retryTimer.isActive())
                m_retryTimer.start(5000);
            return false;
        }
        started.append(subsystem);
    }

    for (const QString &subsystem : startOrder) {
        if (!currentApplied.contains(subsystem) || target.contains(subsystem))
            continue;
        if (!stopSubsystem(subsystem)) {
            const QString failure = state(subsystem).reason;
            rollbackStart(started, stopped);
            recordFailure(owner, subsystem, failure);
            if (!m_retryTimer.isActive())
                m_retryTimer.start(5000);
            return false;
        }
        stopped.append(subsystem);
    }

    m_appliedRequirements[owner] = subsystems;
    m_lastError.clear();
    m_ownerReasons[owner] = reason;
    pruneSettledOwners();
    bool pending = false;
    for (auto it = m_intendedRequirements.constBegin();
         it != m_intendedRequirements.constEnd(); ++it) {
        if (m_appliedRequirements.value(it.key()) != it.value()) {
            pending = true;
            break;
        }
    }
    if (!pending)
        m_retryTimer.stop();
    qInfo() << "SubsystemController: applied owner" << owner
            << "requirements" << subsystems.toList();
    return true;
}

bool SubsystemController::rollbackStart(const QStringList &started,
                                        const QStringList &stopped)
{
    bool ok = true;
    for (auto it = started.crbegin(); it != started.crend(); ++it)
        ok &= stopSubsystem(*it);
    for (auto it = stopped.crbegin(); it != stopped.crend(); ++it)
        ok &= startSubsystem(*it);
    return ok;
}

bool SubsystemController::startSubsystem(const QString &subsystem)
{
    if (!validSubsystem(subsystem))
        return false;
    const SubsystemCommandRunner::Result result = m_runner->run(
        QStringLiteral("/bin/systemctl"),
        {QStringLiteral("start"), subsystemUnit(subsystem)},
        2500);
    const State applied = readState(subsystem);
    if (!result.success &&
        !verifiedStart(subsystem, applied)) {
        State failed = state(subsystem);
        failed.value = QStringLiteral("faulted");
        failed.reason = result.error.isEmpty()
            ? QStringLiteral("systemctl-start-failed") : result.error;
        failed.verifiedAtMs = QDateTime::currentMSecsSinceEpoch();
        m_states[subsystem] = failed;
        emit subsystemStateChanged(subsystem, failed.value, failed.reason);
        return false;
    }

    if (!verifiedStart(subsystem, applied)) {
        State failed = applied;
        failed.value = failed.value == QLatin1String("degraded")
            ? QStringLiteral("degraded") : QStringLiteral("faulted");
        failed.reason = failed.reason.isEmpty()
            ? QStringLiteral("active-state-not-confirmed") : failed.reason;
        m_states[subsystem] = failed;
        emit transitionFailed(subsystem, failed.reason);
        emit subsystemStateChanged(subsystem, failed.value, failed.reason);
        return false;
    }
    m_states[subsystem] = applied;
    emit subsystemStateChanged(subsystem, applied.value, applied.reason);
    return true;
}

bool SubsystemController::stopSubsystem(const QString &subsystem)
{
    if (!validSubsystem(subsystem))
        return false;
    const SubsystemCommandRunner::Result result = m_runner->run(
        QStringLiteral("/bin/systemctl"),
        {QStringLiteral("stop"), subsystemUnit(subsystem)},
        2500);
    const State stopped = readState(subsystem);
    if (!result.success && !verifiedStop(subsystem, stopped)) {
        State failed = state(subsystem);
        failed.value = QStringLiteral("faulted");
        failed.reason = result.error.isEmpty()
            ? QStringLiteral("systemctl-stop-failed") : result.error;
        failed.verifiedAtMs = QDateTime::currentMSecsSinceEpoch();
        m_states[subsystem] = failed;
        emit transitionFailed(subsystem, failed.reason);
        emit subsystemStateChanged(subsystem, failed.value, failed.reason);
        return false;
    }

    if (!verifiedStop(subsystem, stopped)) {
        m_states[subsystem] = stopped;
        emit transitionFailed(subsystem, stopped.reason);
        emit subsystemStateChanged(
            subsystem, stopped.value, stopped.reason);
        return false;
    }
    m_states[subsystem] = stopped;
    emit subsystemStateChanged(subsystem, stopped.value, stopped.reason);
    return true;
}

SubsystemController::State SubsystemController::readState(
    const QString &subsystem)
{
    const SubsystemCommandRunner::Result result = m_runner->run(
        QStringLiteral("/usr/libexec/bolide-subsystemctl"),
        {QStringLiteral("status"), subsystem},
        kStatusTimeoutMs);
    State parsed;
    parsed.verifiedAtMs = QDateTime::currentMSecsSinceEpoch();
    if (!result.success) {
        parsed.value = QStringLiteral("unknown");
        parsed.reason = result.error.isEmpty()
            ? QStringLiteral("status-command-failed") : result.error;
        return parsed;
    }

    for (const QString &line : result.output.split(QLatin1Char('\n'),
                                                    QString::SkipEmptyParts)) {
        const QStringList parts = line.split(QLatin1Char(' '),
                                              QString::SkipEmptyParts);
        if (parts.size() < 2)
            continue;
        if (parts.first() == subsystem) {
            parsed.value = parts.at(1);
            parsed.reason = parts.mid(2).join(QLatin1Char(' '));
            if (parsed.reason.isEmpty())
                parsed.reason = QStringLiteral("unspecified");
        } else if (parts.first() ==
                   QStringLiteral("hardware-") + subsystem) {
            parsed.hardwareValue = parts.at(1);
            parsed.hardwareReason = parts.mid(2).join(QLatin1Char(' '));
        } else if (parts.first() ==
                   QLatin1String("touch-diagnostics")) {
            for (const QString &field : parts.mid(1)) {
                const int equal = field.indexOf(QLatin1Char('='));
                if (equal <= 0)
                    continue;
                const QString key = field.left(equal);
                const QString value = field.mid(equal + 1);
                if (key == QLatin1String("sleep_status"))
                    parsed.touchSleepStatus = value;
                else if (key == QLatin1String("gesture"))
                    parsed.touchGesture = value;
            }
        }
    }
    return parsed;
}

void SubsystemController::refreshState(const QString &subsystem)
{
    State current = readState(subsystem);
    const State previous = m_states.value(subsystem);
    m_states[subsystem] = current;
    if (previous.value != current.value ||
        previous.reason != current.reason ||
        previous.hardwareValue != current.hardwareValue ||
        previous.hardwareReason != current.hardwareReason ||
        previous.touchSleepStatus != current.touchSleepStatus ||
        previous.touchGesture != current.touchGesture) {
        emit subsystemStateChanged(subsystem, current.value, current.reason);
    }
}

SubsystemController::State SubsystemController::state(
    const QString &subsystem) const
{
    return m_states.value(subsystem, State());
}

bool SubsystemController::isActive(const QString &subsystem) const
{
    return verifiedStart(subsystem, state(subsystem));
}

bool SubsystemController::isApplied(const QString &owner,
                                    const QString &subsystem) const
{
    return m_appliedRequirements.value(owner).contains(subsystem);
}

bool SubsystemController::isRequirementsApplied(
    const QString &owner, const QSet<QString> &subsystems) const
{
    return m_appliedRequirements.value(owner) == subsystems;
}

bool SubsystemController::isRequiredByOther(
    const QString &subsystem, const QStringList &exceptOwners) const
{
    for (auto it = m_intendedRequirements.constBegin();
         it != m_intendedRequirements.constEnd(); ++it) {
        if (!exceptOwners.contains(it.key()) && it.value().contains(subsystem))
            return true;
    }
    return false;
}

bool SubsystemController::hasPendingRequirements(
    const QString &owner) const
{
    return m_intendedRequirements.value(owner) !=
        m_appliedRequirements.value(owner) ||
        (m_transitioning &&
         m_asyncSnapshot.value(owner) != m_appliedRequirements.value(owner));
}

QSet<QString> SubsystemController::appliedUnion() const
{
    QSet<QString> result;
    for (auto it = m_appliedRequirements.constBegin();
         it != m_appliedRequirements.constEnd(); ++it)
        result.unite(it.value());
    return result;
}

QSet<QString> SubsystemController::desiredUnion() const
{
    QSet<QString> result;
    for (auto it = m_intendedRequirements.constBegin();
         it != m_intendedRequirements.constEnd(); ++it)
        result.unite(it.value());
    return result;
}

void SubsystemController::recordFailure(
    const QString &owner, const QString &subsystem, const QString &reason)
{
    // `reason` may alias m_lastError, so copy it before overwriting.
    const QString failureReason = reason;
    m_lastError =
        QStringLiteral("%1:%2:%3").arg(owner, subsystem, failureReason);
    qWarning().noquote() << "SubsystemController: transaction failed"
                         << m_lastError;
    emit transitionFailed(subsystem, failureReason);
}

bool SubsystemController::retryPending()
{
    bool success = true;
    const auto owners = m_intendedRequirements.keys();
    for (const QString &owner : owners) {
        if (!m_intendedRequirements.contains(owner))
            continue;
        const auto intended = m_intendedRequirements.value(owner);
        if (m_appliedRequirements.value(owner) == intended)
            continue;
        success &= applyRequirements(
            owner, intended,
            m_ownerReasons.value(owner, QStringLiteral("retry")));
    }
    if (m_intendedRequirements == m_appliedRequirements)
        m_retryTimer.stop();
    return success;
}

void SubsystemController::requestStateRefresh(
    const QString &subsystem)
{
    const QString normalized = subsystem.trimmed().toLower();
    if (!validSubsystem(normalized))
        return;
    if (!m_ownsRunner) {
        refreshState(normalized);
        return;
    }
    if (m_stateRefreshThread)
        return;
    m_stateRefreshSubsystem = normalized;
    m_stateRefreshThread = new std::thread([this, normalized]() {
        ProcessSubsystemCommandRunner runner;
        const State state =
            readStateWithRunner(runner, normalized);
        QMetaObject::invokeMethod(
            this, [this, normalized, state]() {
                handleStateRefreshResult(normalized, state);
            },
            Qt::QueuedConnection);
    });
}

void SubsystemController::handleStateRefreshResult(
    const QString &subsystem, const State &state)
{
    if (m_stateRefreshThread) {
        if (m_stateRefreshThread->joinable())
            m_stateRefreshThread->join();
        delete m_stateRefreshThread;
        m_stateRefreshThread = nullptr;
    }
    m_stateRefreshSubsystem.clear();
    const State previous = m_states.value(subsystem);
    if (previous.verifiedAtMs > state.verifiedAtMs)
        return;
    m_states[subsystem] = state;
    if (previous.value != state.value ||
        previous.reason != state.reason ||
        previous.hardwareValue != state.hardwareValue ||
        previous.hardwareReason != state.hardwareReason ||
        previous.touchSleepStatus != state.touchSleepStatus ||
        previous.touchGesture != state.touchGesture) {
        emit subsystemStateChanged(
            subsystem, state.value, state.reason);
    }
}

void SubsystemController::retryPendingTransactions()
{
    if (m_ownsRunner) {
        queueAsyncRequirements();
        return;
    }
    if (retryPending())
        m_retryTimer.stop();
}

QJsonObject SubsystemController::diagnostics() const
{
    QJsonObject intended;
    for (auto it = m_intendedRequirements.constBegin();
         it != m_intendedRequirements.constEnd(); ++it) {
        QJsonArray values;
        for (const QString &value : it.value())
            values.append(value);
        intended[it.key()] = values;
    }

    QJsonObject applied;
    for (auto it = m_appliedRequirements.constBegin();
         it != m_appliedRequirements.constEnd(); ++it) {
        QJsonArray values;
        for (const QString &value : it.value())
            values.append(value);
        applied[it.key()] = values;
    }

    QJsonObject states;
    for (const QString &subsystem : kSubsystems) {
        const State current = state(subsystem);
        QJsonObject item;
        item[QStringLiteral("state")] = current.value;
        item[QStringLiteral("reason")] = current.reason;
        item[QStringLiteral("hardware_state")] = current.hardwareValue;
        item[QStringLiteral("hardware_reason")] = current.hardwareReason;
        if (subsystem == QLatin1String("touch")) {
            item[QStringLiteral("sleep_status")] =
                current.touchSleepStatus;
            item[QStringLiteral("gesture")] =
                current.touchGesture;
        }
        item[QStringLiteral("verified_at_ms")] = current.verifiedAtMs;
        states[subsystem] = item;
    }

    QJsonObject result;
    result[QStringLiteral("intended")] = intended;
    result[QStringLiteral("applied")] = applied;
    result[QStringLiteral("states")] = states;
    result[QStringLiteral("last_error")] = m_lastError;
    result[QStringLiteral("retry_pending")] = m_retryTimer.isActive();
    result[QStringLiteral("async_attempts")] = m_asyncAttemptCount;
    result[QStringLiteral("async_retry_pending")] =
        m_asyncKickTimer.isActive();
    result[QStringLiteral("transitioning")] = isTransitioning();
    result[QStringLiteral("initialized")] = m_initialized;
    result[QStringLiteral("sensor_startup_reset_complete")] =
        !m_sensorStartupResetPending;
    return result;
}
