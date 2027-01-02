#include <QtTest/QtTest>
#include <QDBusConnection>
#include <functional>

#include "audioleasemanager.h"
#include "fakesensorcontroller.h"
#include "monotonic.h"
#include "radiocontroller.h"
#include "sensorcontrollerrouter.h"
#include "sensorleasemanager.h"
#include "subsystemcontroller.h"
#include "subsystempolicy.h"

class FakeSubsystemRunner : public SubsystemCommandRunner
{
public:
    std::function<void()> onRun;
    Result run(const QString &program, const QStringList &arguments,
               int) override
    {
        commands.append(qMakePair(program, arguments));
        if (onRun) {
            auto hook = std::move(onRun);
            onRun = nullptr;
            hook();
        }
        Result result;
        result.success = true;
        result.exitCode = 0;

        if (program == QLatin1String("/usr/libexec/bolide-subsystemctl") &&
            arguments.value(0) == QLatin1String("status")) {
            const QString subsystem = arguments.value(1);
            if (pendingStarts.contains(subsystem)) {
                int &remaining = pendingStarts[subsystem];
                if (--remaining > 0) {
                    result.output = subsystem +
                        QStringLiteral(" starting job-active\n") +
                        QStringLiteral("hardware-") + subsystem +
                        QStringLiteral(" transitioning job-active");
                    return result;
                }
                pendingStarts.remove(subsystem);
                states[subsystem] = QStringLiteral("active");
                hardwareStates[subsystem] = QStringLiteral("active");
                hardwareReasons.remove(subsystem);
            }
            if (pendingStops.contains(subsystem)) {
                int &remaining = pendingStops[subsystem];
                if (--remaining > 0) {
                    result.output = subsystem +
                        QStringLiteral(" stopping job-active\n") +
                        QStringLiteral("hardware-") + subsystem +
                        QStringLiteral(" transitioning job-active");
                    return result;
                }
                pendingStops.remove(subsystem);
                states[subsystem] = QStringLiteral("inactive");
            }
            QString state = states.value(subsystem,
                QStringLiteral("unknown"));
            QString reason = state == QLatin1String("active")
                ? QStringLiteral("ready")
                : reasons.value(subsystem, QStringLiteral("not-active"));
            QString hardwareState =
                hardwareStates.value(subsystem, state);
            QString hardwareReason =
                hardwareReasons.value(subsystem, reason);
            if (subsystem == QLatin1String("touch")) {
                if (state == QLatin1String("active")) {
                    reason = QStringLiteral("easy-wake-ready");
                    hardwareState = QStringLiteral("active");
                    hardwareReason =
                        QStringLiteral("easy-wake-enabled");
                } else {
                    state = QStringLiteral("inactive");
                    reason = QStringLiteral(
                        "consumers-stopped-hardware-stopped");
                    hardwareState = QStringLiteral("inactive");
                    hardwareReason = QStringLiteral("stopped");
                }
            }
            result.output = subsystem + QLatin1Char(' ') + state +
                QLatin1Char(' ') + reason + QLatin1Char('\n') +
                QStringLiteral("hardware-") + subsystem +
                QLatin1Char(' ') + hardwareState +
                QLatin1Char(' ') + hardwareReason;
            return result;
        }

        if (program == QLatin1String("/usr/libexec/bolide-subsystemctl") &&
            arguments.value(0) == QLatin1String("hardware-start")) {
            const QString subsystem = arguments.value(1);
            hardwareStates[subsystem] = QStringLiteral("active");
            hardwareReasons[subsystem] =
                subsystem == QLatin1String("touch")
                    ? QStringLiteral("easy-wake-enabled")
                    : QStringLiteral("ready");
            return result;
        }

        if (program == QLatin1String("/usr/libexec/bolide-subsystemctl") &&
            arguments.value(0) == QLatin1String("start")) {
            const QString subsystem = arguments.value(1);
            if (stopUnneededTouch && subsystem == QLatin1String("touch")) {
                states[subsystem] = QStringLiteral("inactive");
                hardwareStates[subsystem] = QStringLiteral("inactive");
                hardwareReasons[subsystem] = QStringLiteral("stopped");
                return result;
            }
            states[subsystem] = QStringLiteral("active");
            if (subsystem == QLatin1String("touch")) {
                hardwareStates[subsystem] = QStringLiteral("active");
                hardwareReasons[subsystem] =
                    QStringLiteral("easy-wake-enabled");
                reasons[subsystem] =
                    QStringLiteral("easy-wake-ready");
            }
            return result;
        }

        if (program == QLatin1String("/usr/libexec/bolide-subsystemctl") &&
            (arguments.value(0) == QLatin1String("stop") ||
             arguments.value(0) == QLatin1String("hardware-stop"))) {
            const QString subsystem = arguments.value(1);
            if (failStops == subsystem) {
                result.success = false;
                result.exitCode = 1;
                result.error = QStringLiteral("stop failed");
                return result;
            }
            if (terminalAudioStop && subsystem == QLatin1String("audio")) {
                states[subsystem] = QStringLiteral("degraded");
                hardwareStates[subsystem] = QStringLiteral("degraded");
                hardwareReasons[subsystem] =
                    terminalAudioStopReason.isEmpty()
                        ? QStringLiteral("audio-collapse-offline-verified")
                        : terminalAudioStopReason;
                reasons[subsystem] =
                    QStringLiteral("consumers-stopped;hardware-degraded:") +
                        hardwareReasons[subsystem];
            } else {
                states[subsystem] = QStringLiteral("inactive");
                hardwareStates[subsystem] = QStringLiteral("inactive");
                hardwareReasons[subsystem] =
                    subsystem == QLatin1String("touch")
                        ? QStringLiteral("stopped")
                        : QStringLiteral("terminal");
                reasons.remove(subsystem);
            }
            if (terminalModemStop &&
                subsystem == QLatin1String("modem")) {
                states[subsystem] = QStringLiteral("degraded");
                hardwareStates[subsystem] = QStringLiteral("degraded");
                hardwareReasons[subsystem] =
                    terminalModemStopReason.isEmpty()
                        ? QStringLiteral(
                              "modem-collapse-offlining-verified")
                        : terminalModemStopReason;
                reasons[subsystem] =
                    QStringLiteral("consumers-stopped;hardware-degraded:") +
                        hardwareReasons[subsystem];
            }
            return result;
        }

        if (program == QLatin1String("/bin/systemctl") &&
            arguments.size() >= 2) {
            const QString action =
                arguments.contains(QStringLiteral("start"))
                    ? QStringLiteral("start")
                    : arguments.contains(QStringLiteral("stop"))
                        ? QStringLiteral("stop")
                        : arguments.contains(QStringLiteral("restart"))
                            ? QStringLiteral("restart")
                            : arguments.at(0);
            QString subsystem = arguments.last();
            subsystem.replace(QStringLiteral("bolide-subsystem@"), QString());
            subsystem.replace(QStringLiteral(".service"), QString());
            if (action == QLatin1String("is-active")) {
                result.success =
                    states.value(
                        subsystem, QStringLiteral("inactive")) ==
                            QLatin1String("active");
                result.exitCode = result.success ? 0 : 3;
                return result;
            } else if (action == QLatin1String("start") ||
                       action == QLatin1String("restart")) {
                if (failStarts == subsystem) {
                    result.success = false;
                    result.exitCode = 1;
                    result.error = QStringLiteral("start failed");
                    return result;
                }
                if (delayedStart == subsystem ||
                    neverCompletes == subsystem) {
                    pendingStarts[subsystem] =
                        neverCompletes == subsystem
                            ? 100000000
                            : delayedStartPolls;
                    return result;
                }
                states[subsystem] = degraded == subsystem
                    ? QStringLiteral("degraded")
                    : QStringLiteral("active");
                if (subsystem == QLatin1String("touch")) {
                    hardwareStates[subsystem] =
                        QStringLiteral("active");
                    reasons[subsystem] =
                        QStringLiteral("easy-wake-ready");
                    hardwareReasons[subsystem] =
                        QStringLiteral("easy-wake-enabled");
                } else if (action == QLatin1String("restart")) {
                    hardwareStates[subsystem] =
                        QStringLiteral("active");
                    hardwareReasons.remove(subsystem);
                } else {
                    hardwareStates.remove(subsystem);
                    hardwareReasons.remove(subsystem);
                }
            } else if (action == QLatin1String("stop")) {
                if (failStops == subsystem) {
                    result.success = false;
                    result.exitCode = 1;
                    result.error = QStringLiteral("stop failed");
                    return result;
                }
                if (delayedStop == subsystem ||
                    neverCompletes == subsystem) {
                    pendingStops[subsystem] =
                        neverCompletes == subsystem
                            ? 100000000
                            : delayedStopPolls;
                    return result;
                }
                if (terminalAudioStop && subsystem ==
                    QLatin1String("audio")) {
                    states[subsystem] = QStringLiteral("degraded");
                    hardwareStates[subsystem] =
                        QStringLiteral("degraded");
                    hardwareReasons[subsystem] =
                        terminalAudioStopReason.isEmpty()
                            ? QStringLiteral(
                                  "audio-collapse-offline-verified")
                            : terminalAudioStopReason;
                    reasons[subsystem] =
                        QStringLiteral(
                            "consumers-stopped;hardware-degraded:"
                        ) + hardwareReasons[subsystem];
                } else if (terminalWifiStop && subsystem ==
                           QLatin1String("wifi")) {
                    states[subsystem] = QStringLiteral("degraded");
                    hardwareStates[subsystem] =
                        QStringLiteral("degraded");
                    hardwareReasons[subsystem] =
                        terminalWifiStopReason.isEmpty()
                            ? QStringLiteral(
                                  "wifi-collapse-offline-verified")
                            : terminalWifiStopReason;
                    reasons[subsystem] =
                        QStringLiteral(
                            "consumers-stopped;hardware-degraded:"
                        ) + hardwareReasons[subsystem];
                } else if (terminalBluetoothStop &&
                           subsystem == QLatin1String("bluetooth")) {
                    states[subsystem] = QStringLiteral("degraded");
                    hardwareStates[subsystem] =
                        QStringLiteral("degraded");
                    hardwareReasons[subsystem] = QStringLiteral(
                        "bluetooth-collapse-evidence-unconfigured");
                    reasons[subsystem] =
                        QStringLiteral(
                            "consumers-stopped;hardware-degraded:"
                        ) + hardwareReasons[subsystem];
                } else if (terminalModemStop &&
                           subsystem == QLatin1String("modem")) {
                    states[subsystem] = QStringLiteral("degraded");
                    hardwareStates[subsystem] =
                        QStringLiteral("degraded");
                    hardwareReasons[subsystem] =
                        terminalModemStopReason.isEmpty()
                            ? QStringLiteral(
                                  "modem-collapse-offlining-verified")
                            : terminalModemStopReason;
                    reasons[subsystem] =
                        QStringLiteral(
                            "consumers-stopped;hardware-degraded:"
                        ) + hardwareReasons[subsystem];
                } else if (!terminalStopMismatch.isEmpty() &&
                           subsystem == terminalStopMismatch) {
                    states[subsystem] = QStringLiteral("degraded");
                    hardwareStates[subsystem] =
                        QStringLiteral("degraded");
                    hardwareReasons[subsystem] =
                        QStringLiteral("actual-hardware-reason");
                    reasons[subsystem] =
                        QStringLiteral(
                            "consumers-stopped;hardware-degraded:"
                            "different-hardware-reason");
                } else {
                    states[subsystem] = QStringLiteral("inactive");
                    if (subsystem == QLatin1String("touch")) {
                        reasons[subsystem] = QStringLiteral(
                            "consumers-stopped-hardware-stopped");
                        hardwareStates[subsystem] =
                            QStringLiteral("inactive");
                        hardwareReasons[subsystem] =
                            QStringLiteral("stopped");
                    } else {
                        hardwareStates.remove(subsystem);
                        hardwareReasons.remove(subsystem);
                        reasons.remove(subsystem);
                    }
                }
            }
        }
        return result;
    }

    int jobPollIntervalMs() const override { return pollIntervalMs; }
    int jobDeadlineMs() const override { return deadlineMs; }

    QMap<QString, QString> states;
    QMap<QString, QString> hardwareStates;
    QMap<QString, QString> hardwareReasons;
    QString failStarts;
    QString failStops;
    QString degraded;
    bool terminalAudioStop = false;
    bool terminalWifiStop = false;
    bool terminalBluetoothStop = false;
    bool terminalModemStop = false;
    bool stopUnneededTouch = false;
    QString terminalAudioStopReason;
    QString terminalWifiStopReason;
    QString terminalModemStopReason;
    QString terminalStopMismatch;
    QMap<QString, QString> reasons;
    QString delayedStart;
    QString delayedStop;
    QString neverCompletes;
    int delayedStartPolls = 1;
    int delayedStopPolls = 1;
    int pollIntervalMs = 0;
    int deadlineMs = 1000;
    QMap<QString, int> pendingStarts;
    QMap<QString, int> pendingStops;
    QList<QPair<QString, QStringList>> commands;
};

class DelayedSensorController : public FakeSensorController
{
public:
    explicit DelayedSensorController(QObject *parent = nullptr)
        : FakeSensorController(parent)
    {
        ready = false;
        available << QStringLiteral("heart_rate");
    }

    bool discoveryComplete() const override
    {
        return m_discoveryComplete;
    }

    void finishDiscovery()
    {
        m_discoveryComplete = true;
        ready = true;
        emit discoveryFinished(true);
    }

private:
    bool m_discoveryComplete = false;
};

class PreActiveSensorController : public FakeSensorController
{
public:
    explicit PreActiveSensorController(QObject *parent = nullptr)
        : FakeSensorController(parent)
    {
        available << QStringLiteral("heart_rate");
        appliedIntervals[QStringLiteral("heart_rate")] = 1000;
    }

    bool applyConfig(const SensorConfig &config,
                     const QSet<QString> &leasedSensors = {}) override
    {
        const bool applied = FakeSensorController::applyConfig(config, leasedSensors);
        if (config != SensorConfig())
            return applied;
        ++quiesceCount;
        for (auto it = appliedIntervals.begin();
             it != appliedIntervals.end(); ++it) {
            if (it.value() <= 0 || leasedSensors.contains(it.key()))
                continue;
            it.value() = 0;
            intervalRequests.append(qMakePair(it.key(), 0));
        }
        return applied;
    }

    bool setWristTilt(bool enabled) override
    {
        ++tiltRequests;
        if (enabled && tiltFailures-- > 0)
            return false;
        tilt = enabled;
        return true;
    }

    int quiesceCount = 0;
    int tiltFailures = 0;
    int tiltRequests = 0;
    bool tilt = false;
};

class ReplayFailSensorController : public PreActiveSensorController
{
public:
    explicit ReplayFailSensorController(QObject *parent = nullptr)
        : PreActiveSensorController(parent)
    {
        ready = false;
    }

    bool discoveryComplete() const override
    {
        return m_discoveryComplete;
    }

    void finishDiscovery()
    {
        m_discoveryComplete = true;
        ready = true;
        emit discoveryFinished(true);
    }

    bool applyConfig(const SensorConfig &config,
                     const QSet<QString> &leasedSensors = {}) override
    {
        if (config != SensorConfig() &&
            config.heart_rate != SensorMode::Off) {
            return false;
        }
        return PreActiveSensorController::applyConfig(config, leasedSensors);
    }

private:
    bool m_discoveryComplete = false;
};

class TestSubsystems : public QObject
{
    Q_OBJECT

private slots:
    void testSuccessfulBundleCommands();
    void testStartupPublishesQueuedTransitionBeforeLocalApply();
    void testStartFailureRollsBack();
    void testLastReferenceStopsBundle();
    void testDegradedStateIsFailure();
    void testPermanentDegradedStartFailsWithoutWaitingForDeadline();
    void testLiveModemHeldByAudioIsNotStopped();
    void testPendingTransactionRetry();
    void testLongAsyncJobCompletesWithoutRollback();
    void testSettledTouchChangeDoesNotProbeOrRestartOtherBundles();
    void testTouchOnlyStartRetainsHardwareDependency();
    void testTouchOnlyFailureRetriesPromptly();
    void testTimedOutJobDoesNotRollbackConcurrently();
    void testRuntimeReconciliationStopsUnownedBundles();
    void testInactiveBundleRunsDirectHardwareTeardown();
    void testUnownedHardwareFaultSettlesRequirements();
    void testUnownedHardwareNearMatchRequiresTeardown();
    void testActiveBundleHardwareFaultRejectsSettlement();
    void testLifecycleDemandsRequireVerifiedBundles();
    void testDisplayTransitionDoesNotLeaseUserManager();
    void testAudioStopAcceptsOnlyTerminalDegradedState();
    void testWifiStopAcceptsOnlyMatchingTerminalPair();
    void testBluetoothStopAcceptsSharedWcnssDegradedState();
    void testModemStopAcceptsOnlyTerminalDegradedState();
    void testMismatchedDegradedStopRemainsFailure();
    void testDegradedStopAllowlistRejectsPreOfflineFaults();
    void testFaultedHardwareRejectsRemainAfterExit();
    void testStaleActiveUnitUsesRestart();
    void testStartupClearsPreexistingSensorActivityBeforeDemand();
    void testPolicyDemandGatesBundles();
    void testLeaseOwnsSubsystemUntilRelease();
    void testSettledEmptyOwnersArePruned();
    void testLeaseBurstReusesRecentObservations();
    void testTouchOwnedByDisplayIsLeftAlone();
    void testStaleObservationsAreProbedAgain();
    void testEmptyOwnerRefreshDuringStartupSettles();
    void testCancelledInflightStartRemainsPending();
    void testReplacementDuringInflightKeepsNewDemand();
    void testRejectedLeaseCancelsSubsystemIntent();
    void testAudioLeaseAcquireAndReleaseDriveAudio();
    void testAudioLeaseRenewAndExpiry();
    void testAudioLeaseHoldsKernelWakeLock();
    void testAudioLeaseRejectsInvalidArguments();
    void testAudioLeaseDetachedClampExpiryAndCrossSender();
    void testAudioLeaseDetachedSurvivesCallerLoss();
    void testAudioLeaseLimitsConcurrentLeases();
    void testAudioLeaseLeavesProfileAudioRunning();
    void testAudioLeaseDroppedWhenCallerVanishes();
    void testAudioLeaseAuditRingIsBounded();
    void testAudioIdleWatchdogRevokesIdleLeases();
    void testAudioIdleWatchdogOnlyTrustsAFullIdleStretch();
    void testAudioIdleWatchdogSparesAlarmsAndIsOffWithoutProbe();
    void testSensorRouterClearsPreexistingStateBeforeLeases();
    void testSensorRouterRetriesTiltAfterFailedStart();
    void testProfileReapplyKeepsActiveSensorLeases();
    void testSensorRouterKeepsBackendWhenReplayFails();
    void testSensorRouterAcceptsLateDiscovery();
    void testRadioSyncWindowIsBoundedAndRetryable();
    void testRadioRequestedIgnoresProfileSyncState();
    void testIdleShutdownSwitchesOffAnUnusedRadio_data();
    void testIdleShutdownSwitchesOffAnUnusedRadio();
    void testIdleShutdownLeavesProfileHeldRadiosAlone_data();
    void testIdleShutdownLeavesProfileHeldRadiosAlone();
    void testIdleShutdownTrustsOnlyAFullIdleStretch_data();
    void testIdleShutdownTrustsOnlyAFullIdleStretch();
    void testIdleShutdownAfterUnclearChecks();
    void testIdleShutdownHoldsAWakeLockOnlyWhileCounting_data();
    void testIdleShutdownHoldsAWakeLockOnlyWhileCounting();
    void testWakeLockLastsUntilTheRadioIsOff_data();
    void testWakeLockLastsUntilTheRadioIsOff();
    void testIdleShutdownCountsEachRadioSeparately();
    void testAirplaneModeOverridesPolicyButNotManualRadios();
    void testScheduledSyncStartsARadioTheIdleWatchThenStops_data();
    void testScheduledSyncStartsARadioTheIdleWatchThenStops();
    void testAirplaneModePersistsAcrossRestart();
};

void TestSubsystems::testSuccessfulBundleCommands()
{
    FakeSubsystemRunner runner;
    SubsystemController controller(&runner);
    QVERIFY(controller.setRequirements(
        QStringLiteral("profile"),
        {QStringLiteral("wifi"), QStringLiteral("bluetooth")},
        QStringLiteral("test")));
    QVERIFY(controller.isActive(QStringLiteral("wifi")));
    QVERIFY(controller.isActive(QStringLiteral("bluetooth")));
    QVERIFY(!runner.commands.isEmpty());

    bool sawStatus = false;
    for (const auto &command : runner.commands) {
        if (command.first ==
                QLatin1String("/usr/libexec/bolide-subsystemctl") &&
            command.second.value(0) == QLatin1String("status")) {
            sawStatus = true;
        }
        if (command.first == QLatin1String("/bin/systemctl")) {
            QVERIFY(command.second.value(1).startsWith(
                QStringLiteral("bolide-subsystem@")));
        }
    }
    QVERIFY(sawStatus);
}

void TestSubsystems::testStartupPublishesQueuedTransitionBeforeLocalApply()
{
    QFile source(QStringLiteral(CMAKE_SOURCE_DIR "/src/main.cpp"));
    QVERIFY(source.open(QIODevice::ReadOnly));
    const QString main = QString::fromUtf8(source.readAll());
    const int queueIndex = main.indexOf(
        QStringLiteral("QStringLiteral(\"initial profile\")"));
    const int registerIndex = main.indexOf(
        QStringLiteral("bus.registerService"),
        queueIndex);
    const int localApplyIndex = main.indexOf(
        QStringLiteral("Apply only non-subsystem controller state"),
        registerIndex);
    QVERIFY(queueIndex >= 0);
    QVERIFY(registerIndex > queueIndex);
    QVERIFY(localApplyIndex > registerIndex);
}

void TestSubsystems::testStartFailureRollsBack()
{
    FakeSubsystemRunner runner;
    runner.failStarts = QStringLiteral("bluetooth");
    SubsystemController controller(&runner);

    QVERIFY(!controller.setRequirements(
        QStringLiteral("profile"),
        {QStringLiteral("wifi"), QStringLiteral("bluetooth")},
        QStringLiteral("rollback")));
    QCOMPARE(controller.isApplied(
        QStringLiteral("profile"), QStringLiteral("wifi")), false);
    QCOMPARE(runner.states.value(QStringLiteral("wifi")),
             QStringLiteral("inactive"));
    QVERIFY(!controller.diagnostics()
                 .value(QStringLiteral("last_error")).toString().isEmpty());
}

void TestSubsystems::testLastReferenceStopsBundle()
{
    FakeSubsystemRunner runner;
    SubsystemController controller(&runner);
    QVERIFY(controller.setRequirements(
        QStringLiteral("profile"), {QStringLiteral("sensors")},
        QStringLiteral("profile")));
    QVERIFY(controller.setRequirements(
        QStringLiteral("health"), {QStringLiteral("sensors")},
        QStringLiteral("health")));

    QVERIFY(controller.clearRequirements(
        QStringLiteral("profile"), QStringLiteral("profile off")));
    QVERIFY(controller.isActive(QStringLiteral("sensors")));
    QVERIFY(controller.clearRequirements(
        QStringLiteral("health"), QStringLiteral("health off")));
    QVERIFY(!controller.isActive(QStringLiteral("sensors")));
    QCOMPARE(runner.states.value(QStringLiteral("sensors")),
             QStringLiteral("inactive"));
}

void TestSubsystems::testDegradedStateIsFailure()
{
    FakeSubsystemRunner runner;
    runner.degraded = QStringLiteral("gnss");
    SubsystemController controller(&runner);
    QVERIFY(!controller.setRequirements(
        QStringLiteral("profile"), {QStringLiteral("gnss")},
        QStringLiteral("gps")));
    QVERIFY(!controller.isActive(QStringLiteral("gnss")));
    QVERIFY(!controller.isApplied(
        QStringLiteral("profile"), QStringLiteral("gnss")));
}

void TestSubsystems::testPermanentDegradedStartFailsWithoutWaitingForDeadline()
{
    FakeSubsystemRunner runner;
    runner.degraded = QStringLiteral("gnss");
    runner.reasons[QStringLiteral("gnss")] =
        QStringLiteral("gnss-provider-not-installed");
    runner.pollIntervalMs = 50;
    runner.deadlineMs = 20000;
    SubsystemController controller(&runner);
    QSignalSpy failures(&controller, &SubsystemController::transitionFailed);
    QElapsedTimer elapsed;
    elapsed.start();
    QVERIFY(controller.requestRequirements(
        QStringLiteral("profile"),
        {QStringLiteral("gnss"), QStringLiteral("sensors")},
        QStringLiteral("gps")));
    QTRY_VERIFY_WITH_TIMEOUT(!failures.isEmpty(), 5000);
    QVERIFY(elapsed.elapsed() < 5000);
    QCOMPARE(failures.first().value(0).toString(), QStringLiteral("gnss"));
    QCOMPARE(failures.first().value(1).toString(),
             QStringLiteral("gnss-provider-not-installed"));
    // The missing provider must not wedge the transaction: the rest of the
    // profile applies and later profile switches are not rejected.
    QTRY_VERIFY_WITH_TIMEOUT(!controller.isTransitioning(), 5000);
    QVERIFY(controller.isActive(QStringLiteral("sensors")));
    QVERIFY(!controller.isActive(QStringLiteral("gnss")));
    QVERIFY(controller.isRequirementsApplied(
        QStringLiteral("profile"),
        {QStringLiteral("gnss"), QStringLiteral("sensors")}));
    QVERIFY(controller.requestRequirements(
        QStringLiteral("profile"), {QStringLiteral("sensors")},
        QStringLiteral("normal")));
    QTRY_VERIFY_WITH_TIMEOUT(!controller.isTransitioning(), 5000);
    QVERIFY(controller.isRequirementsApplied(
        QStringLiteral("profile"), {QStringLiteral("sensors")}));
    QCOMPARE(runner.states.value(QStringLiteral("gnss")),
             QStringLiteral("inactive"));
}

void TestSubsystems::testLiveModemHeldByAudioIsNotStopped()
{
    FakeSubsystemRunner runner;
    // Audio boots the modem Q6, so a status probe reports it live without a
    // modem unit and stopping it fails while audio runs.
    runner.states[QStringLiteral("modem")] = QStringLiteral("faulted");
    runner.hardwareStates[QStringLiteral("modem")] =
        QStringLiteral("faulted");
    runner.hardwareReasons[QStringLiteral("modem")] =
        QStringLiteral("live-without-active-unit:inactive");
    runner.reasons[QStringLiteral("modem")] =
        QStringLiteral("hardware-stop-failed");
    runner.failStops = QStringLiteral("modem");
    SubsystemController controller(&runner);
    QVERIFY(controller.requestRequirements(
        QStringLiteral("profile"), {QStringLiteral("audio")},
        QStringLiteral("workout")));
    QTRY_VERIFY_WITH_TIMEOUT(!controller.isTransitioning(), 5000);
    QVERIFY(controller.isActive(QStringLiteral("audio")));
    QVERIFY(controller.isRequirementsApplied(
        QStringLiteral("profile"), {QStringLiteral("audio")}));
    QVERIFY(controller.diagnostics()
                .value(QStringLiteral("last_error")).toString().isEmpty());

    // Once audio is gone the modem is released with it.
    runner.failStops.clear();
    QVERIFY(controller.requestRequirements(
        QStringLiteral("profile"), {QStringLiteral("sensors")},
        QStringLiteral("normal")));
    QTRY_VERIFY_WITH_TIMEOUT(!controller.isTransitioning(), 5000);
    QCOMPARE(runner.states.value(QStringLiteral("modem")),
             QStringLiteral("inactive"));
}

void TestSubsystems::testPendingTransactionRetry()
{
    FakeSubsystemRunner runner;
    runner.failStarts = QStringLiteral("sensors");
    SubsystemController controller(&runner);
    QVERIFY(!controller.setRequirements(
        QStringLiteral("health"), {QStringLiteral("sensors")},
        QStringLiteral("health")));
    QVERIFY(controller.diagnostics()
                .value(QStringLiteral("retry_pending")).toBool());

    runner.failStarts.clear();
    QVERIFY(controller.retryPending());
    QVERIFY(controller.isActive(QStringLiteral("sensors")));
    QVERIFY(controller.isApplied(
        QStringLiteral("health"), QStringLiteral("sensors")));
    QVERIFY(!controller.diagnostics()
                 .value(QStringLiteral("retry_pending")).toBool());
}

void TestSubsystems::testLongAsyncJobCompletesWithoutRollback()
{
    FakeSubsystemRunner runner;
    runner.delayedStart = QStringLiteral("sensors");
    runner.delayedStartPolls = 4;
    runner.pollIntervalMs = 250;
    runner.deadlineMs = 10000;
    SubsystemController controller(&runner);
    QVERIFY(controller.requestRequirements(
        QStringLiteral("health"), {QStringLiteral("sensors")},
        QStringLiteral("late sensor job")));
    QTRY_VERIFY_WITH_TIMEOUT(controller.isInitialized(), 10000);
    QVERIFY(controller.isActive(QStringLiteral("sensors")));
    QVERIFY(controller.isApplied(
        QStringLiteral("health"), QStringLiteral("sensors")));
    bool sawNoBlockSubmission = false;
    for (const auto &command : runner.commands) {
        if (command.first == QLatin1String("/bin/systemctl") &&
            command.second.contains(QStringLiteral("--no-block"))) {
            sawNoBlockSubmission = true;
        }

        if (command.first == QLatin1String("/bin/systemctl") &&
            command.second.contains(QStringLiteral("stop"))) {
            QVERIFY(command.second.last() !=
                    QStringLiteral("bolide-subsystem@sensors.service"));
        }
    }
    QVERIFY(sawNoBlockSubmission);
}

void TestSubsystems::testTouchOnlyStartRetainsHardwareDependency()
{
    FakeSubsystemRunner runner;
    SubsystemController controller(&runner);
    QVERIFY(controller.requestRequirements(
        QStringLiteral("health"), {QStringLiteral("sensors")},
        QStringLiteral("startup")));
    QTRY_VERIFY(controller.isInitialized() && !controller.isTransitioning());

    // A standalone hardware unit has StopWhenUnneeded=yes. Only the
    // consumer unit's Requires relationship keeps it alive.
    runner.stopUnneededTouch = true;
    runner.deadlineMs = 20;
    QSignalSpy failures(&controller, &SubsystemController::transitionFailed);
    QVERIFY(controller.requestRequirements(
        QStringLiteral("display-input"), {QStringLiteral("touch")},
        QStringLiteral("wake")));
    QTRY_VERIFY(!controller.isTransitioning());
    QVERIFY(controller.isActive(QStringLiteral("touch")));
    QVERIFY(controller.isApplied(
        QStringLiteral("display-input"), QStringLiteral("touch")));
    QVERIFY(failures.isEmpty());
}

void TestSubsystems::testTouchOnlyFailureRetriesPromptly()
{
    FakeSubsystemRunner runner;
    SubsystemController controller(&runner, true);

    QVERIFY(controller.requestRequirements(
        QStringLiteral("display-input"),
        {QStringLiteral("touch")},
        QStringLiteral("touch active")));
    QTRY_VERIFY_WITH_TIMEOUT(
        controller.isActive(QStringLiteral("touch")), 2000);

    runner.failStops = QStringLiteral("touch");
    QVERIFY(controller.requestRequirements(
        QStringLiteral("display-input"), {},
        QStringLiteral("touch inactive")));
    QTRY_VERIFY_WITH_TIMEOUT(
        !controller.diagnostics()
            .value(QStringLiteral("last_error")).toString().isEmpty(),
        1000);
    runner.failStops.clear();

    QTRY_VERIFY_WITH_TIMEOUT(
        !controller.isActive(QStringLiteral("touch"))
            && controller.isRequirementsApplied(
                QStringLiteral("display-input"), {}),
        1500);
}

void TestSubsystems::testSettledTouchChangeDoesNotProbeOrRestartOtherBundles()
{
    FakeSubsystemRunner runner;
    SubsystemController controller(&runner);
    const auto health = QStringLiteral("health");
    const auto sensors = QStringLiteral("sensors");
    const auto display = QStringLiteral("display-input");
    const auto touch = QStringLiteral("touch");
    QVERIFY(controller.requestRequirements(health, {sensors}, QStringLiteral("steps")));
    QTRY_VERIFY(controller.isInitialized());
    const auto initialSensorState = controller.state(sensors);

    for (bool enabled : {true, false}) {
        runner.commands.clear();
        const auto target = enabled ? QSet<QString>{touch} : QSet<QString>{};
        QVERIFY(controller.requestRequirements(display, target, QStringLiteral("touch demand")));
        QTRY_VERIFY(controller.isRequirementsApplied(display, target));
        QTRY_COMPARE(controller.isActive(touch), enabled);
        QVERIFY(controller.isApplied(health, sensors));
        QCOMPARE(controller.state(sensors).verifiedAtMs, initialSensorState.verifiedAtMs);
        QVERIFY(!runner.commands.isEmpty());
        for (const auto &command : runner.commands) {
            if (command.first == QLatin1String("/bin/systemctl")) {
                QVERIFY(command.second.contains(QStringLiteral("stop")) ||
                        (enabled && command.second.contains(
                            QStringLiteral("start"))));
                QVERIFY(command.second.last()
                            .contains(QStringLiteral("@touch.service")));
            } else {
                QCOMPARE(command.first,
                         QStringLiteral(
                             "/usr/libexec/bolide-subsystemctl"));
                QCOMPARE(command.second.last(), touch);
            }
        }
    }

    runner.commands.clear();
    const auto wifi = QStringLiteral("wifi");
    QVERIFY(controller.requestRequirements(display, {touch}, QStringLiteral("touch demand")));
    QVERIFY(controller.requestRequirements(QStringLiteral("network"), {wifi}, QStringLiteral("Wi-Fi demand")));
    QTRY_VERIFY(controller.isActive(touch) && controller.isActive(wifi));
    QVERIFY(controller.isApplied(health, sensors));
}

void TestSubsystems::testTimedOutJobDoesNotRollbackConcurrently()
{
    FakeSubsystemRunner runner;
    runner.neverCompletes = QStringLiteral("bluetooth");
    runner.deadlineMs = 25;
    SubsystemController controller(&runner);
    QVERIFY(controller.requestRequirements(
        QStringLiteral("profile"),
        {QStringLiteral("sensors"), QStringLiteral("bluetooth")},
        QStringLiteral("timeout")));
    QTRY_VERIFY(controller.diagnostics()
        .value(QStringLiteral("last_error")).toString()
        .contains(QStringLiteral("start-verification-timeout")));
    QCOMPARE(runner.states.value(QStringLiteral("sensors")),
             QStringLiteral("active"));
    QVERIFY(controller.diagnostics()
                .value(QStringLiteral("async_retry_pending")).toBool());
    for (const auto &command : runner.commands) {
        if (command.first == QLatin1String("/bin/systemctl") &&
            command.second.contains(QStringLiteral("stop"))) {
            QVERIFY(command.second.last() !=
                    QStringLiteral("bolide-subsystem@sensors.service"));
        }
    }
}

void TestSubsystems::testRuntimeReconciliationStopsUnownedBundles()
{
    FakeSubsystemRunner runner;
    runner.states[QStringLiteral("wifi")] = QStringLiteral("active");
    runner.states[QStringLiteral("bluetooth")] = QStringLiteral("degraded");
    runner.states[QStringLiteral("sensors")] = QStringLiteral("active");
    runner.states[QStringLiteral("audio")] = QStringLiteral("degraded");
    runner.hardwareStates[QStringLiteral("audio")] =
        QStringLiteral("degraded");
    runner.hardwareReasons[QStringLiteral("audio")] =
        QStringLiteral("audio-collapse-offline-verified");
    runner.reasons[QStringLiteral("audio")] =
        QStringLiteral(
            "consumers-stopped;hardware-degraded:"
            "audio-collapse-offline-verified");
    SubsystemController controller(&runner);

    QVERIFY(controller.requestRequirements(
        QStringLiteral("profile"), QSet<QString>(),
        QStringLiteral("week")));
    QVERIFY(controller.requestRequirements(
        QStringLiteral("health"), {QStringLiteral("sensors")},
        QStringLiteral("health")));
    QVERIFY(controller.isTransitioning());
    QVERIFY(!controller.setRequirements(
        QStringLiteral("profile"), {QStringLiteral("wifi")},
        QStringLiteral("late request")));
    QTRY_VERIFY(controller.isInitialized());

    QVERIFY(!controller.isActive(QStringLiteral("wifi")));
    QVERIFY(!controller.isActive(QStringLiteral("bluetooth")));
    QVERIFY(controller.isActive(QStringLiteral("sensors")));
    QCOMPARE(runner.states.value(QStringLiteral("wifi")),
             QStringLiteral("inactive"));
    QCOMPARE(runner.states.value(QStringLiteral("bluetooth")),
             QStringLiteral("inactive"));
    QCOMPARE(controller.state(QStringLiteral("audio")).value,
             QStringLiteral("degraded"));
    QCOMPARE(controller.state(QStringLiteral("audio")).reason,
             QStringLiteral(
                 "consumers-stopped;hardware-degraded:"
                 "audio-collapse-offline-verified"));
}

void TestSubsystems::testInactiveBundleRunsDirectHardwareTeardown()
{
    FakeSubsystemRunner runner;
    runner.states[QStringLiteral("audio")] = QStringLiteral("unknown");
    runner.hardwareStates[QStringLiteral("audio")] =
        QStringLiteral("faulted");
    runner.hardwareReasons[QStringLiteral("audio")] =
        QStringLiteral("modules-without-active-unit:inactive");
    runner.terminalAudioStop = true;
    SubsystemController controller(&runner);

    QVERIFY(controller.requestRequirements(
        QStringLiteral("profile"), QSet<QString>(),
        QStringLiteral("week boot-owned reconciliation")));
    QTRY_VERIFY_WITH_TIMEOUT(controller.isInitialized(), 5000);

    bool directStop = false;
    bool inactiveUnitStop = false;
    for (const auto &command : runner.commands) {
        if (command.first ==
                QLatin1String("/usr/libexec/bolide-subsystemctl") &&
            command.second == QStringList(
                {QStringLiteral("stop"), QStringLiteral("audio")})) {
            directStop = true;
        }
        if (command.first == QLatin1String("/bin/systemctl") &&
            command.second.contains(QStringLiteral("stop")) &&
            command.second.last() ==
                QStringLiteral("bolide-subsystem@audio.service")) {
            inactiveUnitStop = true;
        }
    }
    QVERIFY(directStop);
    QVERIFY(!inactiveUnitStop);
    QCOMPARE(controller.state(QStringLiteral("audio")).value,
             QStringLiteral("degraded"));
}

void TestSubsystems::testUnownedHardwareFaultSettlesRequirements()
{
    const QList<QPair<QString, QString>> terminalReasons = {
        {QStringLiteral("wifi"),
         QStringLiteral("wcnss-state-not-offline:OFFLINING")},
        {QStringLiteral("audio"),
         QStringLiteral("adsp-state-not-offline:OFFLINING")},
        {QStringLiteral("audio"),
         QStringLiteral("audio-modem-state-not-offline:OFFLINING")},
        {QStringLiteral("modem"),
         QStringLiteral("modem-state-not-offline:OFFLINING")}};
    for (const auto &terminalReason : terminalReasons) {
        const QString subsystem = terminalReason.first;
        const QString reason = terminalReason.second;
        FakeSubsystemRunner runner;
        runner.states[subsystem] = QStringLiteral("stopping");
        runner.hardwareStates[subsystem] = QStringLiteral("faulted");
        runner.hardwareReasons[subsystem] = reason;
        runner.failStops = subsystem;
        runner.deadlineMs = 120000;
        SubsystemController controller(&runner);

        QVERIFY(controller.requestRequirements(
            QStringLiteral("profile"), QSet<QString>(),
            QStringLiteral("week")));
        QVERIFY(controller.requestRequirements(
            QStringLiteral("health"), {QStringLiteral("sensors")},
            QStringLiteral("health")));
        QTRY_VERIFY_WITH_TIMEOUT(controller.isInitialized(), 5000);

        QVERIFY(controller.isActive(QStringLiteral("sensors")));
        QVERIFY(!controller.isActive(subsystem));
        QCOMPARE(controller.state(subsystem).hardwareValue,
                 QStringLiteral("faulted"));
        QCOMPARE(controller.state(subsystem).hardwareReason, reason);
        int statusReads = 0;
        bool directStop = false;
        for (const auto &command : runner.commands) {
            if (command.first ==
                    QLatin1String("/usr/libexec/bolide-subsystemctl") &&
                command.second ==
                    QStringList({QStringLiteral("status"), subsystem})) {
                ++statusReads;
            }
            if (command.first ==
                    QLatin1String("/usr/libexec/bolide-subsystemctl") &&
                command.second ==
                    QStringList({QStringLiteral("stop"), subsystem})) {
                directStop = true;
            }
        }
        QVERIFY(!directStop);
        QVERIFY(!controller.diagnostics()
                     .value(QStringLiteral("transitioning")).toBool());
        QCOMPARE(statusReads, 1);
        QVERIFY(!controller.diagnostics()
                     .value(QStringLiteral("retry_pending")).toBool());
        QVERIFY(!controller.diagnostics()
                     .value(QStringLiteral("async_retry_pending")).toBool());
        QCOMPARE(controller.diagnostics()
                     .value(QStringLiteral("async_attempts")).toInt(), 0);
    }
}

void TestSubsystems::testUnownedHardwareNearMatchRequiresTeardown()
{
    const QList<QPair<QString, QString>> nearMatches = {
        {QStringLiteral("wifi"),
         QStringLiteral("wcnss-state-not-offline")},
        {QStringLiteral("wifi"),
         QStringLiteral("wcnss-state-not-offline:ONLINE")},
        {QStringLiteral("audio"),
         QStringLiteral("adsp-state-not-offline:ONLINE")},
        {QStringLiteral("audio"),
         QStringLiteral("audio-modem-state-not-offline:ONLINE")},
        {QStringLiteral("modem"),
         QStringLiteral("modem-state-not-offline")},
        {QStringLiteral("modem"),
         QStringLiteral("modem-state-not-offline:ONLINE")}};
    for (const auto &nearMatch : nearMatches) {
        const QString subsystem = nearMatch.first;
        const QString reason = nearMatch.second;
        FakeSubsystemRunner runner;
        runner.states[subsystem] = QStringLiteral("stopping");
        runner.hardwareStates[subsystem] =
            QStringLiteral("faulted");
        runner.hardwareReasons[subsystem] = reason;
        runner.failStops = subsystem;
        SubsystemController controller(&runner);

        QVERIFY(controller.requestRequirements(
            QStringLiteral("profile"), QSet<QString>(),
            QStringLiteral("week")));
        QTRY_VERIFY_WITH_TIMEOUT(
            !controller.diagnostics()
                 .value(QStringLiteral("last_error")).toString().isEmpty(),
            1000);

        QVERIFY(!controller.diagnostics()
                     .value(QStringLiteral("initialized")).toBool());
        bool directStop = false;
        for (const auto &command : runner.commands) {
            if (command.first ==
                    QLatin1String("/usr/libexec/bolide-subsystemctl") &&
                command.second ==
                    QStringList({QStringLiteral("stop"),
                                 subsystem})) {
                directStop = true;
                break;
            }
        }
        QVERIFY(directStop);
    }
}

void TestSubsystems::testActiveBundleHardwareFaultRejectsSettlement()
{
    const QList<QPair<QString, QString>> terminalReasons = {
        {QStringLiteral("wifi"),
         QStringLiteral("wcnss-state-not-offline:OFFLINING")},
        {QStringLiteral("audio"),
         QStringLiteral("audio-modem-state-not-offline:OFFLINING")},
        {QStringLiteral("modem"),
         QStringLiteral("modem-state-not-offline:OFFLINING")}};
    for (const auto &terminalReason : terminalReasons) {
        const QString subsystem = terminalReason.first;
        FakeSubsystemRunner runner;
        runner.states[subsystem] = QStringLiteral("active");
        runner.hardwareStates[subsystem] =
            QStringLiteral("faulted");
        runner.hardwareReasons[subsystem] = terminalReason.second;
        runner.failStops = subsystem;
        SubsystemController controller(&runner);

        QVERIFY(controller.requestRequirements(
            QStringLiteral("profile"), QSet<QString>(),
            QStringLiteral("week")));
        QTRY_VERIFY_WITH_TIMEOUT(
            !controller.diagnostics()
                 .value(QStringLiteral("last_error")).toString().isEmpty(),
            1000);

        QVERIFY(controller.diagnostics()
                    .value(QStringLiteral("last_error")).toString()
                    .contains(QStringLiteral("stop failed")));
        QVERIFY(!controller.diagnostics()
                     .value(QStringLiteral("initialized")).toBool());
        QVERIFY(controller.diagnostics()
                    .value(QStringLiteral("async_retry_pending")).toBool());
        QCOMPARE(controller.state(subsystem).hardwareValue,
                 QStringLiteral("faulted"));

        bool attemptedActiveStop = false;
        const QString unit =
            QStringLiteral("bolide-subsystem@%1.service").arg(subsystem);
        for (const auto &command : runner.commands) {
            if (command.first == QLatin1String("/bin/systemctl") &&
                command.second.contains(QStringLiteral("--no-block")) &&
                command.second.contains(QStringLiteral("stop")) &&
                command.second.last() == unit) {
                attemptedActiveStop = true;
                break;
            }
        }
        QVERIFY(attemptedActiveStop);
    }
}

void TestSubsystems::testLifecycleDemandsRequireVerifiedBundles()
{
    QFile source(QStringLiteral(CMAKE_SOURCE_DIR "/src/main.cpp"));
    QVERIFY(source.open(QIODevice::ReadOnly));
    const QString main = QString::fromUtf8(source.readAll());
    const int begin = main.indexOf(
        QStringLiteral("auto updateLifecycleSubsystemDemands"));
    const int end = main.indexOf(
        QStringLiteral("QObject::connect("), begin + 1);
    QVERIFY(begin >= 0);
    QVERIFY(end > begin);
    const QString update = main.mid(begin, end - begin);
    QVERIFY(!update.contains(QStringLiteral("isTransitioning")));
    QVERIFY(update.contains(QStringLiteral("subsystems.isActive")));
}

void TestSubsystems::testDisplayTransitionDoesNotLeaseUserManager()
{
    QFile source(QStringLiteral(CMAKE_SOURCE_DIR "/src/main.cpp"));
    QVERIFY(source.open(QIODevice::ReadOnly));
    const QString main = QString::fromUtf8(source.readAll());
    const int begin = main.indexOf(
        QStringLiteral("&displayController, &DisplayController::stateChanged,"));
    const int end = main.indexOf(
        QStringLiteral("displayController.start()"), begin);
    QVERIFY(begin >= 0);
    QVERIFY(end > begin);
    const QString demand = main.mid(begin, end - begin);
    QVERIFY(demand.contains(QStringLiteral("interactive_display_demand")));
    QVERIFY(!demand.contains(QStringLiteral("state_status")));
    QVERIFY(main.contains(QStringLiteral("glob(\"/dev/input/event*\"")));
    QVERIFY(main.contains(QStringLiteral("EVIOCGBIT(0, sizeof(types))")));
    QVERIFY(main.contains(QStringLiteral("EV_ABS")));
    QVERIFY(main.contains(QStringLiteral("EV_REL")));
    QVERIFY(main.contains(QStringLiteral("handleSystemWake")));
}

void TestSubsystems::testAudioStopAcceptsOnlyTerminalDegradedState()
{
    FakeSubsystemRunner runner;
    runner.terminalAudioStop = true;
    SubsystemController controller(&runner);
    QVERIFY(controller.setRequirements(
        QStringLiteral("profile"), {QStringLiteral("audio")},
        QStringLiteral("audio")));
    QVERIFY(controller.clearRequirements(
        QStringLiteral("profile"), QStringLiteral("week")));
    QCOMPARE(controller.state(QStringLiteral("audio")).value,
             QStringLiteral("degraded"));
    QCOMPARE(controller.state(QStringLiteral("audio")).reason,
             QStringLiteral(
                 "consumers-stopped;hardware-degraded:"
                 "audio-collapse-offline-verified"));
}

void TestSubsystems::testWifiStopAcceptsOnlyMatchingTerminalPair()
{
    FakeSubsystemRunner runner;
    runner.terminalWifiStop = true;
    SubsystemController controller(&runner);
    QVERIFY(controller.setRequirements(
        QStringLiteral("profile"), {QStringLiteral("wifi")},
        QStringLiteral("wifi")));
    QVERIFY(controller.clearRequirements(
        QStringLiteral("profile"), QStringLiteral("week")));
    QCOMPARE(controller.state(QStringLiteral("wifi")).value,
             QStringLiteral("degraded"));
    QCOMPARE(controller.state(QStringLiteral("wifi")).reason,
             QStringLiteral(
                 "consumers-stopped;hardware-degraded:"
                 "wifi-collapse-offline-verified"));
    QCOMPARE(controller.state(QStringLiteral("wifi")).hardwareReason,
             QStringLiteral("wifi-collapse-offline-verified"));
}

void TestSubsystems::testBluetoothStopAcceptsSharedWcnssDegradedState()
{
    FakeSubsystemRunner runner;
    runner.terminalBluetoothStop = true;
    SubsystemController controller(&runner);
    QVERIFY(controller.setRequirements(
        QStringLiteral("profile"), {QStringLiteral("bluetooth")},
        QStringLiteral("bluetooth")));
    QVERIFY(controller.clearRequirements(
        QStringLiteral("profile"), QStringLiteral("week")));
    QCOMPARE(controller.state(QStringLiteral("bluetooth")).value,
             QStringLiteral("degraded"));
    QCOMPARE(controller.state(QStringLiteral("bluetooth")).hardwareReason,
             QStringLiteral("bluetooth-collapse-evidence-unconfigured"));
}

void TestSubsystems::testModemStopAcceptsOnlyTerminalDegradedState()
{
    FakeSubsystemRunner runner;
    runner.terminalModemStop = true;
    SubsystemController controller(&runner);
    QVERIFY(controller.setRequirements(
        QStringLiteral("profile"), {QStringLiteral("modem")},
        QStringLiteral("lte")));
    QVERIFY(controller.clearRequirements(
        QStringLiteral("profile"), QStringLiteral("week")));
    QCOMPARE(controller.state(QStringLiteral("modem")).value,
             QStringLiteral("degraded"));
    QCOMPARE(controller.state(QStringLiteral("modem")).reason,
             QStringLiteral(
                 "consumers-stopped;hardware-degraded:"
                 "modem-collapse-offlining-verified"));
}

void TestSubsystems::testMismatchedDegradedStopRemainsFailure()
{
    FakeSubsystemRunner runner;
    runner.terminalStopMismatch = QStringLiteral("audio");
    SubsystemController controller(&runner);
    QVERIFY(controller.setRequirements(
        QStringLiteral("profile"), {QStringLiteral("audio")},
        QStringLiteral("audio")));
    QVERIFY(!controller.clearRequirements(
        QStringLiteral("profile"), QStringLiteral("week")));
    QVERIFY(!controller.isActive(QStringLiteral("audio")));
    QVERIFY(controller.isApplied(
        QStringLiteral("profile"), QStringLiteral("audio")));
    QVERIFY(!controller.diagnostics()
                 .value(QStringLiteral("last_error")).toString()
                 .isEmpty());
}

void TestSubsystems::testDegradedStopAllowlistRejectsPreOfflineFaults()
{
    const QMap<QString, QStringList> rejected = {
        {QStringLiteral("wifi"), QStringList{
            QStringLiteral("wcnss-state-not-offline"),
            QStringLiteral("wlan-module-retained"),
            QStringLiteral("wcnss-pil-release-unconfirmed"),
            QStringLiteral("wcnss-pil-state-missing"),
            QStringLiteral("wcnss-pil-reference-retained"),
            QStringLiteral("missing"),
            QStringLiteral("unknown")}},
        {QStringLiteral("audio"), QStringList{
            QStringLiteral("adsp-state-not-offline"),
            QStringLiteral("audio-module-retained"),
            QStringLiteral("adsp-pil-release-unconfirmed"),
            QStringLiteral("adsp-pil-reference-retained"),
            QStringLiteral("missing"),
            QStringLiteral("unknown")}},
        {QStringLiteral("modem"), QStringList{
            QStringLiteral("modem-state-not-offline"),
            QStringLiteral("modem-holder-retained"),
            QStringLiteral("modem-pil-release-unconfirmed"),
            QStringLiteral("missing"),
            QStringLiteral("unknown")}}};
    for (auto it = rejected.constBegin();
         it != rejected.constEnd(); ++it) {
        for (const QString &reason : it.value()) {
            FakeSubsystemRunner runner;
            if (it.key() == QLatin1String("wifi")) {
                runner.terminalWifiStop = true;
                runner.terminalWifiStopReason = reason;
            } else if (it.key() == QLatin1String("audio")) {
                runner.terminalAudioStop = true;
                runner.terminalAudioStopReason = reason;
            } else {
                runner.terminalModemStop = true;
                runner.terminalModemStopReason = reason;
            }
            SubsystemController controller(&runner);
            QVERIFY(controller.setRequirements(
                QStringLiteral("profile"), {it.key()},
                QStringLiteral("terminal stop")));
            QVERIFY(!controller.clearRequirements(
                QStringLiteral("profile"),
                QStringLiteral("reject pre-offline degraded")));
            QVERIFY(controller.isApplied(
                QStringLiteral("profile"), it.key()));
            QCOMPARE(controller.state(it.key()).hardwareReason,
                     reason);
        }
    }
}

void TestSubsystems::testFaultedHardwareRejectsRemainAfterExit()
{
    FakeSubsystemRunner runner;
    runner.states[QStringLiteral("wifi")] = QStringLiteral("active");
    runner.hardwareStates[QStringLiteral("wifi")] =
        QStringLiteral("faulted");
    runner.hardwareReasons[QStringLiteral("wifi")] =
        QStringLiteral("stale-remain-after-exit");
    runner.neverCompletes = QStringLiteral("wifi");
    runner.deadlineMs = 25;
    SubsystemController controller(&runner);
    QVERIFY(controller.requestRequirements(
        QStringLiteral("profile"), {QStringLiteral("wifi")},
        QStringLiteral("wifi liveness")));
    QTRY_VERIFY(controller.diagnostics()
        .value(QStringLiteral("last_error")).toString()
        .contains(QStringLiteral("start-verification-timeout")));
    QVERIFY(!controller.isActive(QStringLiteral("wifi")));
    QCOMPARE(controller.state(QStringLiteral("wifi")).value,
             QStringLiteral("starting"));
    QCOMPARE(controller.state(QStringLiteral("wifi")).hardwareValue,
             QStringLiteral("transitioning"));
}

void TestSubsystems::testStaleActiveUnitUsesRestart()
{
    FakeSubsystemRunner runner;
    runner.states[QStringLiteral("wifi")] = QStringLiteral("active");
    runner.reasons[QStringLiteral("wifi")] =
        QStringLiteral("stale-top-level");
    runner.hardwareStates[QStringLiteral("wifi")] =
        QStringLiteral("faulted");
    runner.hardwareReasons[QStringLiteral("wifi")] =
        QStringLiteral("stale-remain-after-exit");
    SubsystemController controller(&runner);
    QVERIFY(controller.requestRequirements(
        QStringLiteral("profile"), {QStringLiteral("wifi")},
        QStringLiteral("replace stale active unit")));
    QTRY_VERIFY(controller.isApplied(
        QStringLiteral("profile"), QStringLiteral("wifi")));
    bool restarted = false;
    for (const auto &command : runner.commands) {
        if (command.first == QLatin1String("/bin/systemctl") &&
            command.second.contains(QStringLiteral("--no-block")) &&
            command.second.contains(QStringLiteral("restart")) &&
            command.second.last() ==
                QLatin1String("bolide-subsystem@wifi.service")) {
            restarted = true;
            break;
        }
    }
    QVERIFY(restarted);

    QFile source(QStringLiteral(
        CMAKE_SOURCE_DIR "/src/subsystemcontroller.cpp"));
    QVERIFY(source.open(QIODevice::ReadOnly));
    const QString contents =
        QString::fromUtf8(source.readAll());
    QVERIFY(contents.contains(
        QStringLiteral(
            "arguments.contains(QStringLiteral(\"restart\"))")));
    QVERIFY(contents.contains(QStringLiteral("startDetached")));
    QVERIFY(contents.contains(
        QStringLiteral("constexpr int kStatusTimeoutMs = 5000")));
}

void TestSubsystems::testStartupClearsPreexistingSensorActivityBeforeDemand()
{
    FakeSubsystemRunner runner;
    runner.states[QStringLiteral("sensors")] = QStringLiteral("active");
    SubsystemController controller(&runner);

    QVERIFY(controller.requestRequirements(
        QStringLiteral("health"), {QStringLiteral("sensors")},
        QStringLiteral("startup health demand")));
    QTRY_VERIFY_WITH_TIMEOUT(controller.isInitialized(), 5000);
    QVERIFY(controller.isApplied(
        QStringLiteral("health"), QStringLiteral("sensors")));

    const QString unit =
        QStringLiteral("bolide-subsystem@sensors.service");
    int stopIndex = -1;
    int startIndex = -1;
    for (int i = 0; i < runner.commands.size(); ++i) {
        const auto &command = runner.commands.at(i);
        if (command.first != QLatin1String("/bin/systemctl") ||
            command.second.last() != unit) {
            continue;
        }
        if (command.second.contains(QStringLiteral("stop")))
            stopIndex = i;
        if (command.second.contains(QStringLiteral("start")))
            startIndex = i;
    }
    QVERIFY(stopIndex >= 0);
    QVERIFY(startIndex > stopIndex);
    QVERIFY(controller.isActive(QStringLiteral("sensors")));
    QVERIFY(controller.diagnostics()
                .value(QStringLiteral("sensor_startup_reset_complete"))
                .toBool());
}

void TestSubsystems::testPolicyDemandGatesBundles()
{
    PowerProfile profile;
    profile.processes.audio_enabled = false;
    profile.processes.pulseaudio = ServiceState::Stopped;
    QVERIFY(profileSubsystemRequirements(profile).isEmpty());

    profile.radios.ble.state = RadioState::On;
    profile.radios.ble.sync_mode = SyncMode::Interval;
    QVERIFY(profileSubsystemRequirements(profile).isEmpty());

    profile.radios.ble.sync_mode = SyncMode::Manual;
    QVERIFY(profileSubsystemRequirements(profile).contains(
        QStringLiteral("bluetooth")));

    profile.radios.lte.state = LteState::CallsOnly;
    QVERIFY(profileSubsystemRequirements(profile).contains(
        QStringLiteral("modem")));

    profile.sensors.gps = GpsMode::Periodic;
    const QSet<QString> gpsRequirements =
        profileSubsystemRequirements(profile);
    QVERIFY(gpsRequirements.contains(QStringLiteral("gnss")));
    QVERIFY(gpsRequirements.contains(QStringLiteral("sensors")));

    HealthSettings health;
    QVERIFY(healthSubsystemRequirements(health).contains(
        QStringLiteral("sensors")));
    health.enabled = false;
    QVERIFY(healthSubsystemRequirements(health).isEmpty());
}

void TestSubsystems::testSettledEmptyOwnersArePruned()
{
    FakeSubsystemRunner runner;
    SubsystemController controller(&runner);
    const QString sensors = QStringLiteral("sensors");

    for (int i = 0; i < 6; ++i) {
        const QString owner = QStringLiteral("lease-%1").arg(i);
        QVERIFY(controller.requestRequirements(
            owner, {sensors}, QStringLiteral("acquire")));
        QTRY_VERIFY_WITH_TIMEOUT(
            controller.isApplied(owner, sensors) &&
                !controller.isTransitioning(), 5000);
        QVERIFY(controller.requestRequirements(
            owner, {}, QStringLiteral("release")));
        QTRY_VERIFY_WITH_TIMEOUT(
            !controller.isApplied(owner, sensors) &&
                !controller.isTransitioning() &&
                !controller.isActive(sensors), 5000);
        QTRY_VERIFY_WITH_TIMEOUT(
            controller.m_intendedRequirements.isEmpty(), 2000);
        QVERIFY(controller.m_appliedRequirements.isEmpty());
        QVERIFY(controller.m_ownerReasons.isEmpty());
        QVERIFY(!controller.hasPendingRequirements(owner));
    }

    // A reused owner still works after being pruned.
    QVERIFY(controller.requestRequirements(
        QStringLiteral("lease-0"), {sensors}, QStringLiteral("again")));
    QTRY_VERIFY_WITH_TIMEOUT(
        controller.isApplied(QStringLiteral("lease-0"), sensors), 5000);
    QCOMPARE(controller.m_intendedRequirements,
             controller.m_appliedRequirements);
}

void TestSubsystems::testLeaseBurstReusesRecentObservations()
{
    FakeSubsystemRunner runner;
    for (const char *name : {"wifi", "bluetooth", "audio", "modem", "gnss"})
        runner.states[QString::fromLatin1(name)] =
            QStringLiteral("inactive");
    SubsystemController controller(&runner);
    const QString sensors = QStringLiteral("sensors");
    const QString health = QStringLiteral("health");
    QVERIFY(controller.requestRequirements(
        health, {sensors}, QStringLiteral("steps")));
    QTRY_VERIFY_WITH_TIMEOUT(
        controller.isApplied(health, sensors) &&
            !controller.isTransitioning(), 5000);

    // A heart-rate burst acquires and releases a lease on the sensors
    // bundle the step lease already holds. Neither transaction may probe
    // any subsystem: a probe forks a shell tree.
    runner.commands.clear();
    const QString hr = QStringLiteral("sensor-lease:hr");
    QVERIFY(controller.requestRequirements(
        hr, {sensors}, QStringLiteral("acquire")));
    QTRY_VERIFY_WITH_TIMEOUT(controller.isApplied(hr, sensors), 5000);
    QVERIFY(controller.requestRequirements(
        hr, {}, QStringLiteral("release")));
    QTRY_VERIFY_WITH_TIMEOUT(
        !controller.isApplied(hr, sensors) &&
            !controller.isTransitioning(), 5000);
    QVERIFY(controller.isApplied(health, sensors));
    QVERIFY(controller.isActive(sensors));
    QVERIFY2(runner.commands.isEmpty(),
             qPrintable(QStringLiteral("unexpected probes: %1")
                            .arg(runner.commands.size())));
}

void TestSubsystems::testTouchOwnedByDisplayIsLeftAlone()
{
    FakeSubsystemRunner runner;
    for (const char *name : {"wifi", "bluetooth", "audio", "modem", "gnss"})
        runner.states[QString::fromLatin1(name)] =
            QStringLiteral("inactive");
    // Armed for a tap by the display, which a touch job would undo.
    runner.states[QStringLiteral("touch")] = QStringLiteral("active");
    SubsystemController controller(&runner);
    controller.setTouchOwnedByDisplay(true);
    const QString sensors = QStringLiteral("sensors");
    const QString tilt = QStringLiteral("wake-gesture");
    QVERIFY(controller.requestRequirements(
        tilt, {sensors}, QStringLiteral("tilt to wake")));
    QTRY_VERIFY_WITH_TIMEOUT(
        controller.isApplied(tilt, sensors) &&
            !controller.isTransitioning(), 5000);
    QVERIFY(controller.requestRequirements(
        tilt, {}, QStringLiteral("off")));
    QTRY_VERIFY_WITH_TIMEOUT(
        !controller.isApplied(tilt, sensors) &&
            !controller.isTransitioning(), 5000);
    for (const auto &command : runner.commands)
        QVERIFY2(!command.second.contains(QStringLiteral("touch")),
                 qPrintable(command.second.join(QLatin1Char(' '))));
}

void TestSubsystems::testStaleObservationsAreProbedAgain()
{
    FakeSubsystemRunner runner;
    for (const char *name : {"wifi", "bluetooth", "audio", "modem", "gnss"})
        runner.states[QString::fromLatin1(name)] =
            QStringLiteral("inactive");
    SubsystemController controller(&runner);
    const QString sensors = QStringLiteral("sensors");
    const QString wifi = QStringLiteral("wifi");
    const QString health = QStringLiteral("health");
    QVERIFY(controller.requestRequirements(
        health, {sensors}, QStringLiteral("steps")));
    QTRY_VERIFY_WITH_TIMEOUT(
        controller.isApplied(health, sensors) &&
            !controller.isTransitioning(), 5000);

    // Age every cached observation past the trust window.
    for (auto it = controller.m_states.begin();
         it != controller.m_states.end(); ++it)
        it->verifiedAtMs -= 31LL * 60 * 1000;
    const qint64 agedWifi = controller.state(wifi).verifiedAtMs;

    runner.commands.clear();
    const QString hr = QStringLiteral("sensor-lease:hr");
    QVERIFY(controller.requestRequirements(
        hr, {sensors}, QStringLiteral("acquire")));
    QTRY_VERIFY_WITH_TIMEOUT(controller.isApplied(hr, sensors), 5000);
    QTRY_VERIFY_WITH_TIMEOUT(!controller.isTransitioning(), 5000);

    QSet<QString> probed;
    for (const auto &command : runner.commands) {
        if (command.first ==
                QLatin1String("/usr/libexec/bolide-subsystemctl") &&
            command.second.value(0) == QLatin1String("status")) {
            probed.insert(command.second.value(1));
        }
    }
    QVERIFY(probed.contains(wifi));
    QVERIFY(probed.contains(sensors));
    QVERIFY(controller.state(wifi).verifiedAtMs > agedWifi);
}

void TestSubsystems::testEmptyOwnerRefreshDuringStartupSettles()
{
    FakeSubsystemRunner runner;
    SubsystemController controller(&runner);
    connect(&controller, &SubsystemController::transitionStateChanged,
            &controller, [&](bool transitioning, const QString &) {
        if (!transitioning)
            controller.requestRequirements(
                QStringLiteral("display-input"), {},
                QStringLiteral("display remains off"));
    });
    QVERIFY(controller.requestRequirements(
        QStringLiteral("health"), {QStringLiteral("sensors")},
        QStringLiteral("startup")));
    QTRY_VERIFY_WITH_TIMEOUT(
        controller.isInitialized() && !controller.isTransitioning(), 2000);
    QVERIFY(!controller.m_intendedRequirements.contains(
        QStringLiteral("display-input")));
    QCOMPARE(controller.m_intendedRequirements,
             controller.m_appliedRequirements);
}

void TestSubsystems::testCancelledInflightStartRemainsPending()
{
    FakeSubsystemRunner runner;
    SubsystemController controller(&runner);
    QVERIFY(controller.requestRequirements(
        QStringLiteral("health"), {QStringLiteral("sensors")},
        QStringLiteral("startup")));
    QTRY_VERIFY(controller.isInitialized() && !controller.isTransitioning());

    const QString owner = QStringLiteral("display-input");
    bool pendingAfterCancellation = false;
    runner.onRun = [&]() {
        controller.requestRequirements(owner, {}, QStringLiteral("blank"));
        pendingAfterCancellation = controller.hasPendingRequirements(owner);
    };
    QVERIFY(controller.requestRequirements(
        owner, {QStringLiteral("touch")}, QStringLiteral("wake")));
    QTRY_VERIFY(!controller.isTransitioning());
    QVERIFY(pendingAfterCancellation);
    QVERIFY(!controller.hasPendingRequirements(owner));
    QVERIFY(!controller.isActive(QStringLiteral("touch")));
    QVERIFY(!controller.m_intendedRequirements.contains(owner));
    QVERIFY(!controller.m_appliedRequirements.contains(owner));
}

void TestSubsystems::testReplacementDuringInflightKeepsNewDemand()
{
    FakeSubsystemRunner runner;
    SubsystemController controller(&runner);
    const QString sensors = QStringLiteral("sensors");
    const QString owner = QStringLiteral("lease");

    QVERIFY(controller.requestRequirements(
        owner, {sensors}, QStringLiteral("acquire")));
    QTRY_VERIFY_WITH_TIMEOUT(controller.isApplied(owner, sensors), 5000);

    // Release; while that transaction runs, the owner is replaced.
    runner.onRun = [&]() {
        QVERIFY(controller.requestRequirements(
            owner, {sensors}, QStringLiteral("replacement")));
    };
    QVERIFY(controller.requestRequirements(
        owner, {}, QStringLiteral("release")));
    QTRY_VERIFY_WITH_TIMEOUT(
        controller.isApplied(owner, sensors) &&
            !controller.isTransitioning() &&
            !controller.hasPendingRequirements(owner), 5000);
    QCOMPARE(controller.m_intendedRequirements.value(owner),
             QSet<QString>{sensors});
    QCOMPARE(controller.m_intendedRequirements,
             controller.m_appliedRequirements);
    QVERIFY(controller.isActive(sensors));

    // Final release prunes and stops the bundle.
    QVERIFY(controller.requestRequirements(
        owner, {}, QStringLiteral("release")));
    QTRY_VERIFY_WITH_TIMEOUT(
        controller.m_appliedRequirements.isEmpty() &&
            controller.m_intendedRequirements.isEmpty() &&
            !controller.isActive(sensors), 5000);
}

void TestSubsystems::testLeaseOwnsSubsystemUntilRelease()
{
    FakeSubsystemRunner runner;
    SubsystemController controller(&runner);
    FakeSensorController sensor;
    sensor.available << QStringLiteral("heart_rate");
    SensorLeaseManager leases(&sensor);
    leases.setSubsystemController(&controller);

    QVERIFY(controller.setRequirements(
        QStringLiteral("health"), {QStringLiteral("sensors")},
        QStringLiteral("health")));
    const QString leaseId = leases.acquireLease(
        QStringLiteral("client"), QStringLiteral("test"),
        QStringLiteral("heart_rate"), 1000, 60000);
    QVERIFY(!leaseId.isEmpty());

    QVERIFY(controller.clearRequirements(
        QStringLiteral("health"), QStringLiteral("health off")));
    QVERIFY(controller.isActive(QStringLiteral("sensors")));
    QVERIFY(leases.releaseLease(leaseId, QStringLiteral("client")));
    QTRY_VERIFY(!controller.isActive(QStringLiteral("sensors")));
    QCOMPARE(runner.states.value(QStringLiteral("sensors")),
             QStringLiteral("inactive"));
}

void TestSubsystems::testAudioLeaseAcquireAndReleaseDriveAudio()
{
    FakeSubsystemRunner runner;
    SubsystemController controller(&runner);
    AudioLeaseManager audio(&controller);
    const QString subsystem = QStringLiteral("audio");
    const QString owner = QStringLiteral("audio-lease");
    const auto stoppedAudio = [&runner]() {
        for (const auto &command : runner.commands) {
            const QString text = command.second.join(QLatin1Char(' '));
            if (text.contains(QLatin1String("stop")) &&
                text.contains(QLatin1String("audio")))
                return true;
        }
        return false;
    };

    // Nothing is armed or requested while no lease exists.
    QVERIFY(!audio.m_expiryTimer.isActive());
    QVERIFY(!audio.leaseState().value(QStringLiteral("active")).toBool());
    QVERIFY(controller.m_intendedRequirements.isEmpty());

    const QJsonObject first = audio.acquire(
        QStringLiteral("client-a"), QStringLiteral("alarm"), 60000);
    QVERIFY(first.value(QStringLiteral("ok")).toBool());
    const QString firstId = first.value(QStringLiteral("leaseId")).toString();
    QVERIFY(!firstId.isEmpty());
    QCOMPARE(first.value(QStringLiteral("ttlMs")).toInt(), 60000);
    QVERIFY(audio.m_expiryTimer.isActive());
    QCOMPARE(controller.m_ownerReasons.value(owner),
             QStringLiteral("audio-lease:alarm"));
    QTRY_VERIFY_WITH_TIMEOUT(
        controller.isApplied(owner, subsystem) &&
            !controller.isTransitioning(), 5000);
    QVERIFY(controller.isActive(subsystem));
    QCOMPARE(runner.states.value(subsystem), QStringLiteral("active"));

    const QJsonObject state = audio.leaseState();
    QVERIFY(state.value(QStringLiteral("active")).toBool());
    QCOMPARE(state.value(QStringLiteral("audioState")).toString(),
             QStringLiteral("active"));
    QVERIFY(state.value(QStringLiteral("audioReady")).toBool());
    const QJsonArray leases = state.value(QStringLiteral("leases")).toArray();
    QCOMPARE(leases.size(), 1);
    const QJsonObject item = leases.first().toObject();
    QCOMPARE(item.value(QStringLiteral("id")).toString(), firstId);
    QCOMPARE(item.value(QStringLiteral("caller")).toString(),
             QStringLiteral("client-a"));
    QCOMPARE(item.value(QStringLiteral("purpose")).toString(),
             QStringLiteral("alarm"));
    const double remaining =
        item.value(QStringLiteral("expiresInMs")).toDouble();
    QVERIFY(remaining > 0 && remaining <= 60000);

    // A second lease keeps audio up; releasing one of two changes nothing.
    const QJsonObject second = audio.acquire(
        QStringLiteral("client-b"), QStringLiteral("music"), 60000);
    QVERIFY(second.value(QStringLiteral("ok")).toBool());
    const QString secondId =
        second.value(QStringLiteral("leaseId")).toString();
    QVERIFY(secondId != firstId);
    QCOMPARE(audio.leaseCount(), 2);
    QTRY_VERIFY_WITH_TIMEOUT(!controller.isTransitioning(), 5000);

    const QJsonObject released = audio.release(
        QStringLiteral("client-a"), firstId);
    QVERIFY(released.value(QStringLiteral("ok")).toBool());
    QCOMPARE(audio.leaseCount(), 1);
    QTest::qWait(50);
    QVERIFY(!controller.isTransitioning());
    QVERIFY(controller.isActive(subsystem));
    QVERIFY(controller.isApplied(owner, subsystem));
    QVERIFY(!stoppedAudio());
    QVERIFY(audio.m_expiryTimer.isActive());

    // The last release lets audio stop again and disarms the timer.
    QVERIFY(audio.release(QStringLiteral("client-b"), secondId)
                .value(QStringLiteral("ok")).toBool());
    QCOMPARE(audio.leaseCount(), 0);
    QVERIFY(!audio.m_expiryTimer.isActive());
    QTRY_VERIFY_WITH_TIMEOUT(
        !controller.isActive(subsystem) && !controller.isTransitioning(),
        5000);
    QCOMPARE(runner.states.value(subsystem), QStringLiteral("inactive"));
    QVERIFY(stoppedAudio());
    QTRY_VERIFY_WITH_TIMEOUT(
        controller.m_intendedRequirements.isEmpty(), 2000);
    QVERIFY(!audio.leaseState().value(QStringLiteral("active")).toBool());

    // Releasing again is rejected without touching the subsystem.
    QVERIFY(!audio.release(QStringLiteral("client-b"), secondId)
                 .value(QStringLiteral("ok")).toBool());
}

void TestSubsystems::testAudioLeaseRenewAndExpiry()
{
    FakeSubsystemRunner runner;
    SubsystemController controller(&runner);
    AudioLeaseManager audio(&controller);
    const QString subsystem = QStringLiteral("audio");
    const QString owner = QStringLiteral("audio-lease");

    // The TTL is clamped to 1 s..10 min and reported back.
    const QJsonObject shortLease = audio.acquire(
        QStringLiteral("client"), QStringLiteral("alarm"), 10);
    QCOMPARE(shortLease.value(QStringLiteral("ttlMs")).toInt(), 1000);
    const QString id = shortLease.value(QStringLiteral("leaseId")).toString();
    QVERIFY(!id.isEmpty());
    const qint64 shortExpiry = audio.m_leases.value(id).expiresAtMs;

    const QJsonObject renewed = audio.renew(
        QStringLiteral("client"), id, 120000);
    QVERIFY(renewed.value(QStringLiteral("ok")).toBool());
    QCOMPARE(renewed.value(QStringLiteral("ttlMs")).toInt(), 120000);
    QVERIFY(audio.m_leases.value(id).expiresAtMs > shortExpiry + 100000);
    QVERIFY(audio.m_expiryTimer.isActive());
    QVERIFY(audio.m_expiryTimer.remainingTime() > 100000);

    const QJsonObject clamped = audio.renew(
        QStringLiteral("client"), id, 24 * 60 * 60 * 1000);
    QCOMPARE(clamped.value(QStringLiteral("ttlMs")).toInt(), 10 * 60 * 1000);

    QTRY_VERIFY_WITH_TIMEOUT(
        controller.isApplied(owner, subsystem) &&
            !controller.isTransitioning(), 5000);
    QVERIFY(controller.isActive(subsystem));

    // The timer re-arms to the earliest expiry; expiry releases audio.
    QSignalSpy expired(&audio, &AudioLeaseManager::leaseExpired);
    audio.m_leases[id].expiresAtMs = AudioLeaseManager::nowMs() + 50;
    audio.scheduleExpiry();
    QVERIFY(audio.m_expiryTimer.remainingTime() <= 60);
    QTRY_COMPARE_WITH_TIMEOUT(audio.leaseCount(), 0, 3000);
    QCOMPARE(expired.count(), 1);
    QCOMPARE(expired.constFirst().constFirst().toString(), id);
    QVERIFY(!audio.m_expiryTimer.isActive());
    QTRY_VERIFY_WITH_TIMEOUT(
        !controller.isActive(subsystem) && !controller.isTransitioning(),
        5000);
    QCOMPARE(runner.states.value(subsystem), QStringLiteral("inactive"));

    // An expired lease can be neither renewed nor released.
    QVERIFY(!audio.renew(QStringLiteral("client"), id, 5000)
                 .value(QStringLiteral("ok")).toBool());
    QVERIFY(!audio.release(QStringLiteral("client"), id)
                 .value(QStringLiteral("ok")).toBool());
}

void TestSubsystems::testAudioLeaseHoldsKernelWakeLock()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const auto touch = [&dir](const char *name) {
        QFile file(dir.filePath(QString::fromLatin1(name)));
        return file.open(QIODevice::WriteOnly);
    };
    const auto contents = [&dir](const char *name) {
        QFile file(dir.filePath(QString::fromLatin1(name)));
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
    };
    QVERIFY(touch("wake_lock"));
    QVERIFY(touch("wake_unlock"));

    FakeSubsystemRunner runner;
    SubsystemController controller(&runner);
    AudioLeaseManager audio(&controller);
    audio.setWakeLockDirectory(dir.path());
    QVERIFY(contents("wake_lock").isEmpty());
    QVERIFY(!audio.diagnostics().value(QStringLiteral("wake_lock_held"))
                 .toBool());

    // A lease takes a timed lock that outlives the lease by a margin.
    const QJsonObject first = audio.acquire(
        QStringLiteral("client"), QStringLiteral("music"), 30000);
    const QString firstId = first.value(QStringLiteral("leaseId")).toString();
    QVERIFY(!firstId.isEmpty());
    QVERIFY(audio.diagnostics().value(QStringLiteral("wake_lock_held"))
                 .toBool());
    const QList<QByteArray> held = contents("wake_lock").split(' ');
    QCOMPARE(held.size(), 2);
    QCOMPARE(held.at(0), QByteArray("bolide_audio_lease"));
    const qint64 heldMs = held.at(1).toLongLong() / 1000000;
    QVERIFY(heldMs > 30000 && heldMs <= 33000);

    // Renewing extends it to the latest expiry among all leases.
    const QJsonObject second = audio.acquire(
        QStringLiteral("client"), QStringLiteral("alarm"), 120000);
    const QString secondId = second.value(QStringLiteral("leaseId")).toString();
    QVERIFY(contents("wake_lock").split(' ').at(1).toLongLong() / 1000000 >
            120000);

    // It stays held until the last lease is gone.
    QVERIFY(audio.release(QStringLiteral("client"), secondId)
                 .value(QStringLiteral("ok")).toBool());
    QVERIFY(contents("wake_unlock").isEmpty());
    QVERIFY(audio.release(QStringLiteral("client"), firstId)
                 .value(QStringLiteral("ok")).toBool());
    QCOMPARE(contents("wake_unlock"), QByteArray("bolide_audio_lease"));
    QVERIFY(!audio.diagnostics().value(QStringLiteral("wake_lock_held"))
                 .toBool());

    // An expired lease drops it as well.
    const QString expiring = audio.acquire(
        QStringLiteral("client"), QStringLiteral("alarm"), 1000)
        .value(QStringLiteral("leaseId")).toString();
    QVERIFY(audio.diagnostics().value(QStringLiteral("wake_lock_held"))
                 .toBool());
    audio.m_leases[expiring].expiresAtMs = AudioLeaseManager::nowMs() - 1;
    audio.expireLeases();
    QVERIFY(!audio.diagnostics().value(QStringLiteral("wake_lock_held"))
                 .toBool());
}

void TestSubsystems::testAudioLeaseRejectsInvalidArguments()
{
    FakeSubsystemRunner runner;
    SubsystemController controller(&runner);
    AudioLeaseManager audio(&controller);
    const auto ok = [](const QJsonObject &reply) {
        return reply.value(QStringLiteral("ok")).toBool();
    };
    const auto reason = [](const QJsonObject &reply) {
        return reply.value(QStringLiteral("reason")).toString();
    };

    const QStringList badPurposes = {
        QString(), QStringLiteral("   "), QStringLiteral("two words"),
        QStringLiteral("line\nbreak"), QStringLiteral("quote\""),
        QString(AudioLeaseManager::MAX_PURPOSE_LENGTH + 1, QLatin1Char('a')),
        QStringLiteral("-leading")};
    for (const QString &purpose : badPurposes) {
        const QJsonObject reply = audio.acquire(
            QStringLiteral("client"), purpose, 5000);
        QVERIFY2(!ok(reply), qPrintable(purpose));
        QCOMPARE(reason(reply), QStringLiteral("invalid-purpose"));
        QVERIFY(reply.value(QStringLiteral("leaseId")).toString().isEmpty());
    }
    QVERIFY(!ok(audio.acquire(QString(), QStringLiteral("alarm"), 5000)));

    const QString longId = audio.acquire(
        QStringLiteral("client"),
        QString(AudioLeaseManager::MAX_PURPOSE_LENGTH, QLatin1Char('a')),
        5000).value(QStringLiteral("leaseId")).toString();
    QVERIFY(!longId.isEmpty());
    const QJsonObject negative = audio.acquire(
        QStringLiteral("client"), QStringLiteral("alarm"), -5);
    QCOMPARE(negative.value(QStringLiteral("ttlMs")).toInt(), 1000);
    QVERIFY(audio.release(QStringLiteral("client"), longId)
                .value(QStringLiteral("ok")).toBool());
    QVERIFY(audio.release(
        QStringLiteral("client"),
        negative.value(QStringLiteral("leaseId")).toString())
                .value(QStringLiteral("ok")).toBool());
    QCOMPARE(audio.leaseCount(), 0);

    // Lease ids work from any connection; only unknown ids are refused.
    const QString id = audio.acquire(
        QStringLiteral("owner"), QStringLiteral("alarm"), 5000)
        .value(QStringLiteral("leaseId")).toString();
    QVERIFY(!id.isEmpty());
    QCOMPARE(reason(audio.renew(QStringLiteral("owner"),
                                QStringLiteral("missing"), 5000)),
             QStringLiteral("unknown-lease"));
    QCOMPARE(reason(audio.release(QStringLiteral("owner"), QString())),
             QStringLiteral("unknown-lease"));
    QVERIFY(audio.hasLease(id));

    // The detached variant validates identically.
    for (const QString &purpose : badPurposes) {
        const QJsonObject reply = audio.acquireDetached(
            QStringLiteral("client"), purpose, 5000);
        QVERIFY2(!ok(reply), qPrintable(purpose));
        QCOMPARE(reason(reply), QStringLiteral("invalid-purpose"));
    }
    QVERIFY(!ok(audio.acquireDetached(QString(), QStringLiteral("alarm"),
                                      5000)));
    QCOMPARE(audio.leaseCount(), 1);

    // With no subsystem controller there is nothing to lease.
    AudioLeaseManager unavailable(nullptr);
    QCOMPARE(reason(unavailable.acquire(
                 QStringLiteral("client"), QStringLiteral("alarm"), 5000)),
             QStringLiteral("audio-subsystem-unavailable"));
    QCOMPARE(reason(unavailable.acquireDetached(
                 QStringLiteral("client"), QStringLiteral("alarm"), 5000)),
             QStringLiteral("audio-subsystem-unavailable"));
    QVERIFY(!unavailable.m_expiryTimer.isActive());
}

void TestSubsystems::testAudioLeaseDetachedClampExpiryAndCrossSender()
{
    FakeSubsystemRunner runner;
    SubsystemController controller(&runner);
    AudioLeaseManager audio(&controller);
    const QString subsystem = QStringLiteral("audio");
    const QString owner = QStringLiteral("audio-lease");

    // Detached leases clamp to 1 s..5 min instead of 10 min.
    const QJsonObject longLease = audio.acquireDetached(
        QStringLiteral(":1.10"), QStringLiteral("alarm"), 60 * 60 * 1000);
    QVERIFY(longLease.value(QStringLiteral("ok")).toBool());
    QCOMPARE(longLease.value(QStringLiteral("ttlMs")).toInt(), 5 * 60 * 1000);
    const QString id = longLease.value(QStringLiteral("leaseId")).toString();
    const QJsonObject shortLease = audio.acquireDetached(
        QStringLiteral(":1.10"), QStringLiteral("alarm"), 1);
    QCOMPARE(shortLease.value(QStringLiteral("ttlMs")).toInt(), 1000);
    QVERIFY(audio.release(QStringLiteral(":1.99"),
                          shortLease.value(QStringLiteral("leaseId")).toString())
                .value(QStringLiteral("ok")).toBool());

    // Never watched: no D-Bus name is tracked for a detached lease.
    QVERIFY(audio.m_callerWatcher.watchedServices().isEmpty());
    QVERIFY(audio.m_leases.value(id).detached);

    const QJsonObject state = audio.leaseState();
    QVERIFY(state.value(QStringLiteral("active")).toBool());
    const QJsonObject item = state.value(QStringLiteral("leases")).toArray()
        .first().toObject();
    QVERIFY(item.value(QStringLiteral("detached")).toBool());
    QTRY_VERIFY_WITH_TIMEOUT(
        controller.isApplied(owner, subsystem) &&
            !controller.isTransitioning(), 5000);
    QVERIFY(controller.isActive(subsystem));

    // A different sender can renew; the clamp stays 5 minutes.
    const QJsonObject renewed = audio.renew(
        QStringLiteral(":1.77"), id, 24 * 60 * 60 * 1000);
    QVERIFY(renewed.value(QStringLiteral("ok")).toBool());
    QCOMPARE(renewed.value(QStringLiteral("ttlMs")).toInt(), 5 * 60 * 1000);

    // It expires on its TTL with no further call and releases audio.
    QSignalSpy expired(&audio, &AudioLeaseManager::leaseExpired);
    audio.m_leases[id].expiresAtMs = AudioLeaseManager::nowMs() + 50;
    audio.scheduleExpiry();
    QTRY_COMPARE_WITH_TIMEOUT(audio.leaseCount(), 0, 3000);
    QCOMPARE(expired.count(), 1);
    QVERIFY(!audio.m_expiryTimer.isActive());
    QTRY_VERIFY_WITH_TIMEOUT(
        !controller.isActive(subsystem) && !controller.isTransitioning(),
        5000);
    QCOMPARE(runner.states.value(subsystem), QStringLiteral("inactive"));

    // A different sender can release both kinds; the last release stops audio.
    const QString detachedId = audio.acquireDetached(
        QStringLiteral(":1.10"), QStringLiteral("alarm"), 60000)
        .value(QStringLiteral("leaseId")).toString();
    const QString normalId = audio.acquire(
        QStringLiteral(":1.11"), QStringLiteral("music"), 60000)
        .value(QStringLiteral("leaseId")).toString();
    QVERIFY(!detachedId.isEmpty() && !normalId.isEmpty());
    QCOMPARE(audio.leaseCount(), 2);
    QTRY_VERIFY_WITH_TIMEOUT(
        controller.isActive(subsystem) && !controller.isTransitioning(), 5000);
    QVERIFY(audio.release(QStringLiteral(":1.55"), normalId)
                .value(QStringLiteral("ok")).toBool());
    QVERIFY(audio.hasLease(detachedId));
    QVERIFY(audio.release(QStringLiteral(":1.56"), detachedId)
                .value(QStringLiteral("ok")).toBool());
    QCOMPARE(audio.leaseCount(), 0);
    QVERIFY(!audio.m_expiryTimer.isActive());
    QTRY_VERIFY_WITH_TIMEOUT(
        !controller.isActive(subsystem) && !controller.isTransitioning(),
        5000);

    // Both kinds count against the shared cap of eight.
    for (int i = 0; i < AudioLeaseManager::MAX_LEASES; ++i) {
        const QString caller = QStringLiteral(":1.%1").arg(i);
        const QJsonObject reply = i % 2
            ? audio.acquire(caller, QStringLiteral("alarm"), 60000)
            : audio.acquireDetached(caller, QStringLiteral("alarm"), 60000);
        QVERIFY(reply.value(QStringLiteral("ok")).toBool());
    }
    const QJsonObject full = audio.acquireDetached(
        QStringLiteral(":1.9"), QStringLiteral("alarm"), 60000);
    QVERIFY(!full.value(QStringLiteral("ok")).toBool());
    QCOMPARE(full.value(QStringLiteral("reason")).toString(),
             QStringLiteral("too-many-leases"));
    QCOMPARE(audio.diagnostics().value(QStringLiteral("detached_count"))
                 .toInt(), 4);
    QTRY_VERIFY_WITH_TIMEOUT(!controller.isTransitioning(), 5000);
}

void TestSubsystems::testAudioLeaseDetachedSurvivesCallerLoss()
{
    QDBusConnection session = QDBusConnection::sessionBus();
    if (!session.isConnected())
        QSKIP("no D-Bus session bus (run under dbus-run-session)");

    const QString connectionName = QStringLiteral("audio-lease-oneshot");
    QString caller;
    {
        QDBusConnection transient = QDBusConnection::connectToBus(
            QDBusConnection::SessionBus, connectionName);
        QVERIFY(transient.isConnected());
        caller = transient.baseService();
    }
    QVERIFY(caller.startsWith(QLatin1Char(':')));

    FakeSubsystemRunner runner;
    SubsystemController controller(&runner);
    AudioLeaseManager audio(&controller);
    audio.setBusConnection(session);
    const QString subsystem = QStringLiteral("audio");

    // One caller holds a detached and a normal lease; losing the caller
    // drops only the normal one and keeps audio on for the detached one.
    const QString detachedId = audio.acquireDetached(
        caller, QStringLiteral("alarm"), 60000)
        .value(QStringLiteral("leaseId")).toString();
    QVERIFY(!detachedId.isEmpty());
    QVERIFY(audio.m_callerWatcher.watchedServices().isEmpty());
    const QString normalId = audio.acquire(
        caller, QStringLiteral("music"), 60000)
        .value(QStringLiteral("leaseId")).toString();
    QVERIFY(!normalId.isEmpty());
    QCOMPARE(audio.m_callerWatcher.watchedServices().size(), 1);
    QTRY_VERIFY_WITH_TIMEOUT(
        controller.isActive(subsystem) && !controller.isTransitioning(), 5000);

    QDBusConnection::disconnectFromBus(connectionName);
    QTRY_VERIFY_WITH_TIMEOUT(!audio.hasLease(normalId), 5000);
    QVERIFY(audio.hasLease(detachedId));
    QVERIFY(audio.m_callerWatcher.watchedServices().isEmpty());
    QVERIFY(audio.m_expiryTimer.isActive());
    QTest::qWait(100);
    QVERIFY(controller.isActive(subsystem));
    QVERIFY(controller.isApplied(QStringLiteral("audio-lease"), subsystem));

    // A later release, from any sender, lets audio stop.
    QVERIFY(audio.release(QStringLiteral(":1.999"), detachedId)
                .value(QStringLiteral("ok")).toBool());
    QTRY_VERIFY_WITH_TIMEOUT(
        !controller.isActive(subsystem) && !controller.isTransitioning(),
        5000);
}

void TestSubsystems::testAudioLeaseLimitsConcurrentLeases()
{
    FakeSubsystemRunner runner;
    SubsystemController controller(&runner);
    AudioLeaseManager audio(&controller);

    QStringList ids;
    for (int i = 0; i < AudioLeaseManager::MAX_LEASES; ++i) {
        const QJsonObject reply = audio.acquire(
            QStringLiteral("client-%1").arg(i), QStringLiteral("alarm"),
            60000);
        QVERIFY(reply.value(QStringLiteral("ok")).toBool());
        ids.append(reply.value(QStringLiteral("leaseId")).toString());
    }
    QCOMPARE(audio.leaseCount(), 8);

    const QJsonObject rejected = audio.acquire(
        QStringLiteral("client-9"), QStringLiteral("alarm"), 60000);
    QVERIFY(!rejected.value(QStringLiteral("ok")).toBool());
    QCOMPARE(rejected.value(QStringLiteral("reason")).toString(),
             QStringLiteral("too-many-leases"));
    QVERIFY(rejected.value(QStringLiteral("leaseId")).toString().isEmpty());
    QCOMPARE(audio.leaseCount(), 8);

    QVERIFY(audio.release(QStringLiteral("client-0"), ids.first())
                .value(QStringLiteral("ok")).toBool());
    QVERIFY(audio.acquire(QStringLiteral("client-9"),
                          QStringLiteral("alarm"), 60000)
                .value(QStringLiteral("ok")).toBool());
    QCOMPARE(audio.leaseCount(), 8);
    QTRY_VERIFY_WITH_TIMEOUT(!controller.isTransitioning(), 5000);
}

void TestSubsystems::testAudioLeaseLeavesProfileAudioRunning()
{
    FakeSubsystemRunner runner;
    SubsystemController controller(&runner);
    AudioLeaseManager audio(&controller);
    const QString subsystem = QStringLiteral("audio");
    QVERIFY(controller.setRequirements(
        QStringLiteral("profile"), {subsystem}, QStringLiteral("profile")));
    QVERIFY(controller.isActive(subsystem));
    runner.commands.clear();

    const QString id = audio.acquire(
        QStringLiteral("client"), QStringLiteral("alarm"), 60000)
        .value(QStringLiteral("leaseId")).toString();
    QVERIFY(!id.isEmpty());
    QTRY_VERIFY_WITH_TIMEOUT(
        controller.isApplied(QStringLiteral("audio-lease"), subsystem) &&
            !controller.isTransitioning(), 5000);
    QVERIFY(audio.release(QStringLiteral("client"), id)
                .value(QStringLiteral("ok")).toBool());
    QTRY_VERIFY_WITH_TIMEOUT(
        !controller.isApplied(QStringLiteral("audio-lease"), subsystem) &&
            !controller.isTransitioning(), 5000);
    QTRY_VERIFY_WITH_TIMEOUT(
        controller.m_intendedRequirements.size() == 1, 2000);

    // The profile still owns audio, so it was never stopped.
    QVERIFY(controller.isActive(subsystem));
    QCOMPARE(runner.states.value(subsystem), QStringLiteral("active"));
    QVERIFY(controller.isApplied(QStringLiteral("profile"), subsystem));
    for (const auto &command : runner.commands) {
        const QString text = command.second.join(QLatin1Char(' '));
        QVERIFY2(!(text.contains(QLatin1String("stop")) &&
                   text.contains(QLatin1String("audio"))),
                 qPrintable(text));
    }
}

void TestSubsystems::testAudioLeaseDroppedWhenCallerVanishes()
{
    QDBusConnection session = QDBusConnection::sessionBus();
    if (!session.isConnected())
        QSKIP("no D-Bus session bus (run under dbus-run-session)");

    const QString connectionA = QStringLiteral("audio-lease-caller-a");
    const QString connectionB = QStringLiteral("audio-lease-caller-b");
    QString callerA;
    QString callerB;
    {
        QDBusConnection a = QDBusConnection::connectToBus(
            QDBusConnection::SessionBus, connectionA);
        QDBusConnection b = QDBusConnection::connectToBus(
            QDBusConnection::SessionBus, connectionB);
        QVERIFY(a.isConnected() && b.isConnected());
        callerA = a.baseService();
        callerB = b.baseService();
    }
    QVERIFY(callerA.startsWith(QLatin1Char(':')));
    QVERIFY(callerA != callerB);

    FakeSubsystemRunner runner;
    SubsystemController controller(&runner);
    AudioLeaseManager audio(&controller);
    audio.setBusConnection(session);
    const QString subsystem = QStringLiteral("audio");

    QVERIFY(audio.acquire(callerA, QStringLiteral("alarm"), 60000)
                .value(QStringLiteral("ok")).toBool());
    QVERIFY(audio.acquire(callerA, QStringLiteral("music"), 60000)
                .value(QStringLiteral("ok")).toBool());
    QVERIFY(audio.acquire(callerB, QStringLiteral("call"), 60000)
                .value(QStringLiteral("ok")).toBool());
    QCOMPARE(audio.m_callerWatcher.watchedServices().size(), 2);
    QTRY_VERIFY_WITH_TIMEOUT(
        controller.isActive(subsystem) && !controller.isTransitioning(),
        5000);

    // A crashed caller loses its leases; another caller keeps audio up.
    QDBusConnection::disconnectFromBus(connectionA);
    QTRY_COMPARE_WITH_TIMEOUT(audio.leaseCount(), 1, 5000);
    QCOMPARE(audio.leaseState().value(QStringLiteral("leases")).toArray()
                 .first().toObject().value(QStringLiteral("caller"))
                 .toString(), callerB);
    QVERIFY(!audio.m_callerWatcher.watchedServices().contains(callerA));
    QVERIFY(controller.isActive(subsystem));

    QDBusConnection::disconnectFromBus(connectionB);
    QTRY_COMPARE_WITH_TIMEOUT(audio.leaseCount(), 0, 5000);
    QVERIFY(!audio.m_expiryTimer.isActive());
    QVERIFY(audio.m_callerWatcher.watchedServices().isEmpty());
    QTRY_VERIFY_WITH_TIMEOUT(
        !controller.isActive(subsystem) && !controller.isTransitioning(),
        5000);
    QCOMPARE(runner.states.value(subsystem), QStringLiteral("inactive"));
}

void TestSubsystems::testAudioLeaseAuditRingIsBounded()
{
    FakeSubsystemRunner runner;
    SubsystemController controller(&runner);
    AudioLeaseManager audio(&controller);

    for (int i = 0; i < 100; ++i) {
        const QString id = audio.acquire(
            QStringLiteral("client"), QStringLiteral("alarm"), 5000)
            .value(QStringLiteral("leaseId")).toString();
        QVERIFY(audio.release(QStringLiteral("client"), id)
                    .value(QStringLiteral("ok")).toBool());
    }
    QCOMPARE(audio.m_auditEvents.size(), 128);

    const QJsonObject diagnostics = audio.diagnostics();
    QCOMPARE(diagnostics.value(QStringLiteral("audit")).toArray().size(),
             128);
    QCOMPARE(diagnostics.value(QStringLiteral("lease_count")).toInt(), 0);
    QCOMPARE(diagnostics.value(QStringLiteral("max_leases")).toInt(), 8);
    QVERIFY(!diagnostics.value(QStringLiteral("requirement_held")).toBool());
    QVERIFY(!diagnostics.value(QStringLiteral("expiry_timer_active")).toBool());
    QTRY_VERIFY_WITH_TIMEOUT(
        !controller.isTransitioning() &&
            controller.m_intendedRequirements.isEmpty(), 5000);
}

void TestSubsystems::testAudioIdleWatchdogRevokesIdleLeases()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QFile(dir.filePath(QStringLiteral("wake_lock"))).open(QIODevice::WriteOnly);
    QFile(dir.filePath(QStringLiteral("wake_unlock")))
        .open(QIODevice::WriteOnly);
    FakeSubsystemRunner runner;
    SubsystemController controller(&runner);
    AudioLeaseManager audio(&controller);
    audio.setWakeLockDirectory(dir.path());
    AudioLeaseManager::Activity answer = AudioLeaseManager::Activity::Idle;
    int probes = 0;
    audio.setActivityProbe(
        [&answer, &probes](AudioLeaseManager::ActivityReport report) {
            ++probes;
            report(answer);
        });

    // No lease, no timer: an idle system pays nothing for the watchdog.
    QVERIFY(!audio.m_idleTimer.isActive());

    const QString id = audio.acquire(QStringLiteral("client"),
                                     QStringLiteral("music"), 90000)
        .value(QStringLiteral("leaseId")).toString();
    QVERIFY(!id.isEmpty());
    QVERIFY(audio.m_idleTimer.isActive());

    // Idle, but not for a minute yet.
    audio.pollIdle();
    QCOMPARE(probes, 1);
    QVERIFY(audio.hasLease(id));

    // The client keeps renewing, which must not count as use.
    audio.m_idleSinceMs = AudioLeaseManager::nowMs() - 30000;
    QVERIFY(audio.renew(QStringLiteral("client"), id, 90000)
                 .value(QStringLiteral("ok")).toBool());
    audio.pollIdle();
    QVERIFY(audio.hasLease(id));
    audio.m_idleSinceMs = AudioLeaseManager::nowMs() - 61000;
    QSignalSpy revoked(&audio, &AudioLeaseManager::leaseRevoked);
    audio.pollIdle();

    QVERIFY(!audio.hasLease(id));
    QCOMPARE(revoked.count(), 1);
    QCOMPARE(revoked.first().at(0).toString(), id);
    QVERIFY(!audio.m_idleTimer.isActive());
    QVERIFY(!audio.m_requirementHeld);
    QVERIFY(!audio.m_wakeLockHeld);
    QVERIFY(!audio.m_expiryTimer.isActive());
    QTRY_VERIFY_WITH_TIMEOUT(controller.m_intendedRequirements.isEmpty(), 5000);

    // The client is told why, so it does not just acquire again.
    const QJsonObject refused =
        audio.renew(QStringLiteral("client"), id, 90000);
    QVERIFY(!refused.value(QStringLiteral("ok")).toBool());
    QCOMPARE(refused.value(QStringLiteral("reason")).toString(),
             QStringLiteral("idle-revoked"));
    QCOMPARE(audio.renew(QStringLiteral("client"), QStringLiteral("nope"),
                         90000).value(QStringLiteral("reason")).toString(),
             QStringLiteral("unknown-lease"));

    const QJsonObject diagnostics = audio.diagnostics();
    const QJsonObject watchdog =
        diagnostics.value(QStringLiteral("idle_watchdog")).toObject();
    QCOMPARE(watchdog.value(QStringLiteral("revocations")).toInt(), 1);
    QCOMPARE(watchdog.value(QStringLiteral("last_probe")).toString(),
             QStringLiteral("idle"));
    bool audited = false;
    for (const QJsonValue &event :
         diagnostics.value(QStringLiteral("audit")).toArray())
        audited |= event.toObject().value(QStringLiteral("event")).toString() ==
            QLatin1String("idle-revoked");
    QVERIFY(audited);

    // A later request starts a fresh clock.
    answer = AudioLeaseManager::Activity::Idle;
    const QString again = audio.acquire(QStringLiteral("client"),
                                        QStringLiteral("music"), 90000)
        .value(QStringLiteral("leaseId")).toString();
    audio.pollIdle();
    QVERIFY(audio.hasLease(again));
}

void TestSubsystems::testAudioIdleWatchdogOnlyTrustsAFullIdleStretch()
{
    FakeSubsystemRunner runner;
    SubsystemController controller(&runner);
    AudioLeaseManager audio(&controller);
    AudioLeaseManager::Activity answer = AudioLeaseManager::Activity::Active;
    audio.setActivityProbe(
        [&answer](AudioLeaseManager::ActivityReport report) {
            report(answer);
        });
    const QString id = audio.acquire(QStringLiteral("client"),
                                     QStringLiteral("music"), 90000)
        .value(QStringLiteral("leaseId")).toString();

    // Playing keeps restarting the clock, however old it was.
    audio.m_idleSinceMs = AudioLeaseManager::nowMs() - 600000;
    audio.pollIdle();
    QVERIFY(audio.hasLease(id));
    QVERIFY(AudioLeaseManager::nowMs() - audio.m_idleSinceMs < 5000);

    // A probe that cannot tell never revokes and restarts the clock too, so an
    // idle reading after the gap does not inherit the time before it.
    answer = AudioLeaseManager::Activity::Unknown;
    audio.m_idleSinceMs = AudioLeaseManager::nowMs() - 600000;
    audio.pollIdle();
    QVERIFY(audio.hasLease(id));
    QCOMPARE(audio.diagnostics().value(QStringLiteral("idle_watchdog"))
                 .toObject().value(QStringLiteral("last_probe")).toString(),
             QStringLiteral("unknown"));
    answer = AudioLeaseManager::Activity::Idle;
    audio.pollIdle();
    QVERIFY(audio.hasLease(id));

    // A probe still in flight is not asked again.
    int probes = 0;
    AudioLeaseManager::ActivityReport pending;
    audio.setActivityProbe(
        [&pending, &probes](AudioLeaseManager::ActivityReport report) {
            ++probes;
            pending = report;
        });
    audio.pollIdle();
    audio.pollIdle();
    QCOMPARE(probes, 1);

    // An answer that arrives after the last lease is gone is ignored.
    QVERIFY(audio.release(QStringLiteral("client"), id)
                 .value(QStringLiteral("ok")).toBool());
    pending(AudioLeaseManager::Activity::Idle);
    QVERIFY(!audio.m_idleTimer.isActive());
}

void TestSubsystems::testAudioIdleWatchdogSparesAlarmsAndIsOffWithoutProbe()
{
    FakeSubsystemRunner runner;
    SubsystemController controller(&runner);
    AudioLeaseManager audio(&controller);

    // Without a probe nothing is ever revoked and no timer runs.
    const QString plain = audio.acquire(QStringLiteral("client"),
                                        QStringLiteral("music"), 90000)
        .value(QStringLiteral("leaseId")).toString();
    QVERIFY(!audio.m_idleTimer.isActive());
    QVERIFY(!audio.diagnostics().value(QStringLiteral("idle_watchdog"))
                  .toObject().value(QStringLiteral("enabled")).toBool());
    QVERIFY(audio.release(QStringLiteral("client"), plain)
                 .value(QStringLiteral("ok")).toBool());

    audio.setActivityProbe([](AudioLeaseManager::ActivityReport report) {
        report(AudioLeaseManager::Activity::Idle);
    });
    const QString alarm = audio.acquireDetached(
        QStringLiteral("script"), QStringLiteral("alarm"), 120000)
        .value(QStringLiteral("leaseId")).toString();
    const QString call = audio.acquire(QStringLiteral("client"),
                                       QStringLiteral("call-incoming"), 90000)
        .value(QStringLiteral("leaseId")).toString();
    const QString music = audio.acquire(QStringLiteral("client"),
                                        QStringLiteral("music"), 90000)
        .value(QStringLiteral("leaseId")).toString();
    QCOMPARE(audio.leaseCount(), 3);

    // The idle music lease goes; the alarm and the call keep the stack up.
    audio.m_idleSinceMs = AudioLeaseManager::nowMs() - 61000;
    audio.pollIdle();
    QVERIFY(!audio.hasLease(music));
    QVERIFY(audio.hasLease(alarm));
    QVERIFY(audio.hasLease(call));
    QVERIFY(audio.m_requirementHeld);
    QVERIFY(audio.m_idleTimer.isActive());

    // With only exempt leases left, even a very old clock revokes nothing.
    audio.m_idleSinceMs = AudioLeaseManager::nowMs() - 600000;
    audio.pollIdle();
    QCOMPARE(audio.leaseCount(), 2);
}

void TestSubsystems::testRejectedLeaseCancelsSubsystemIntent()
{
    FakeSubsystemRunner runner;
    runner.failStarts = QStringLiteral("sensors");
    SubsystemController controller(&runner);
    FakeSensorController sensor;
    sensor.available << QStringLiteral("heart_rate");
    SensorLeaseManager leases(&sensor);
    leases.setSubsystemController(&controller);

    const QString leaseId = leases.acquireLease(
        QStringLiteral("client"), QStringLiteral("rejected"),
        QStringLiteral("heart_rate"), 1000, 60000);
    QVERIFY(leaseId.isEmpty());
    QVERIFY(!controller.isActive(QStringLiteral("sensors")));
    QVERIFY(controller.diagnostics()
                .value(QStringLiteral("intended")).toObject().isEmpty());
}

void TestSubsystems::testSensorRouterClearsPreexistingStateBeforeLeases()
{
    FakeSubsystemRunner runner;
    SubsystemController controller(&runner);
    QVERIFY(controller.setRequirements(
        QStringLiteral("health"), {QStringLiteral("sensors")},
        QStringLiteral("health")));

    PreActiveSensorController *created = nullptr;
    SensorControllerRouter router(
        &controller,
        [&created](QObject *parent) -> SensorController * {
            created = new PreActiveSensorController(parent);
            return created;
        },
        0);
    QVERIFY(created);
    QVERIFY(router.isReady());
    QVERIFY(created->quiesceCount > 0);
    QCOMPARE(created->appliedIntervalMs(QStringLiteral("heart_rate")), 0);
    QVERIFY(!created->intervalRequests.isEmpty());
    QCOMPARE(created->intervalRequests.constFirst().second, 0);

    SensorLeaseManager leases(&router);
    leases.setSubsystemController(&controller);
    const QString leaseId = leases.acquireLease(
        QStringLiteral("client"), QStringLiteral("validated demand"),
        QStringLiteral("heart_rate"), 5000, 60000);
    QVERIFY(!leaseId.isEmpty());
    QCOMPARE(created->appliedIntervalMs(QStringLiteral("heart_rate")), 5000);
    QVERIFY(leases.releaseLease(leaseId, QStringLiteral("client")));
    QCOMPARE(created->appliedIntervalMs(QStringLiteral("heart_rate")), 0);
}

void TestSubsystems::testSensorRouterKeepsBackendWhenReplayFails()
{
    FakeSubsystemRunner runner;
    SubsystemController controller(&runner);
    QVERIFY(controller.setRequirements(
        QStringLiteral("health"), {QStringLiteral("sensors")},
        QStringLiteral("health")));
    ReplayFailSensorController *created = nullptr;
    SensorControllerRouter router(
        &controller,
        [&created](QObject *parent) -> SensorController * {
            created = new ReplayFailSensorController(parent);
            return created;
        },
        0);
    QVERIFY(created);
    QVERIFY(!router.isReady());
    SensorConfig active;
    active.heart_rate = SensorMode::High;
    QVERIFY(!router.applyConfig(active));
    // A setting the device refuses must not take the other sensors away.
    created->finishDiscovery();
    QVERIFY(router.isReady());
    QVERIFY(created->quiesceCount > 0);
    QVERIFY(router.setSensorInterval(QStringLiteral("heart_rate"), 1000));
}

void TestSubsystems::testSensorRouterRetriesTiltAfterFailedStart()
{
    FakeSubsystemRunner runner;
    SubsystemController controller(&runner);
    QVERIFY(controller.setRequirements(
        QStringLiteral("health"), {QStringLiteral("sensors")},
        QStringLiteral("health")));
    PreActiveSensorController *backend = nullptr;
    SensorControllerRouter router(&controller, [&](QObject *parent) {
        return backend = new PreActiveSensorController(parent);
    }, 0);
    QVERIFY(router.isReady());
    QTimer *retry = router.findChild<QTimer *>(QStringLiteral("tiltRetry"));
    QVERIFY(retry);
    retry->setInterval(1);

    backend->tiltFailures = 2;
    QVERIFY(!router.setWristTilt(true));
    QTRY_VERIFY(backend->tilt);
    QCOMPARE(backend->tiltRequests, 3);
    QVERIFY(!retry->isActive());

    // Turning it off ends the retries.
    backend->tiltFailures = 1;
    QVERIFY(!router.setWristTilt(true));
    QVERIFY(router.setWristTilt(false));
    QVERIFY(!retry->isActive());
    QVERIFY(!backend->tilt);
}

void TestSubsystems::testProfileReapplyKeepsActiveSensorLeases()
{
    FakeSubsystemRunner runner;
    SubsystemController controller(&runner);
    QVERIFY(controller.setRequirements(QStringLiteral("health"),
                                      {QStringLiteral("sensors")}, QStringLiteral("test")));
    PreActiveSensorController *backend = nullptr;
    SensorControllerRouter router(&controller, [&](QObject *parent) {
        backend = new PreActiveSensorController(parent);
        backend->available << QStringLiteral("step_count")
                           << QStringLiteral("accelerometer");
        return backend;
    }, 0);
    QVERIFY(router.isReady());
    int activityReadings = 0;
    int stepReadings = 0;
    connect(
        &router, &SensorController::accelerometerReadingAvailable,
        [&activityReadings](const SensorController::SensorReading &) {
            ++activityReadings;
        });
    connect(
        &router, &SensorController::stepCountReadingAvailable,
        [&stepReadings](const SensorController::SensorReading &) {
            ++stepReadings;
        });
    SensorController::SensorReading accelerometerReading;
    accelerometerReading.valid = true;
    accelerometerReading.source = QStringLiteral("sensorfw");
    accelerometerReading.x = 100.0;
    accelerometerReading.z = 1000.0;
    backend->notifyAccelerometer(accelerometerReading);
    QCOMPARE(activityReadings, 1);
    backend->notifyStepCount(backend->stepCount);
    QCOMPARE(stepReadings, 1);
    SensorLeaseManager leases(&router);
    leases.setSubsystemController(&controller);
    const QString hr = leases.acquireLease(QStringLiteral("health"), QStringLiteral("burst"),
                                           QStringLiteral("heart_rate"), 1000, 35000);
    const QString steps = leases.acquireLease(QStringLiteral("health"), QStringLiteral("steps"),
                                              QStringLiteral("step_count"), 300000, 600000);
    QVERIFY(!hr.isEmpty());
    QVERIFY(!steps.isEmpty());
    backend->intervalRequests.clear();

    // A docked display setting can reapply Week's all-off base sensor config.
    QVERIFY(leases.applyProfileConfig(SensorConfig()));
    for (const auto &request : backend->intervalRequests)
        QVERIFY(request.second > 0);
    QCOMPARE(router.appliedIntervalMs(QStringLiteral("heart_rate")), 1000);
    QCOMPARE(router.appliedIntervalMs(QStringLiteral("step_count")), 300000);

    QVERIFY(leases.releaseLease(hr));
    QCOMPARE(router.appliedIntervalMs(QStringLiteral("heart_rate")), 0);
    QCOMPARE(router.appliedIntervalMs(QStringLiteral("step_count")), 300000);
}

void TestSubsystems::testSensorRouterAcceptsLateDiscovery()
{
    FakeSubsystemRunner runner;
    SubsystemController controller(&runner);
    DelayedSensorController *created = nullptr;
    SensorControllerRouter router(
        &controller,
        [&created](QObject *parent) -> SensorController * {
            created = new DelayedSensorController(parent);
            return created;
        },
        0);

    QCOMPARE(router.backendName(), QStringLiteral("backend_not_ready"));
    QVERIFY(controller.setRequirements(
        QStringLiteral("health"), {QStringLiteral("sensors")},
        QStringLiteral("health")));
    QVERIFY(created);
    QVERIFY(!router.isReady());
    QCOMPARE(router.backendName(), QStringLiteral("backend_not_ready"));

    created->finishDiscovery();
    QVERIFY(router.isReady());
    QCOMPARE(router.backendName(), QStringLiteral("fake"));
    QVERIFY(router.isAvailable(QStringLiteral("heart_rate")));

    created->ready = false;
    created->notifyBackendChanged();
    QVERIFY(!router.isReady());
    QCOMPARE(router.backendName(), QStringLiteral("backend_not_ready"));
    created->ready = true;
    created->notifyBackendChanged();
    QVERIFY(router.isReady());

    QVERIFY(controller.clearRequirements(
        QStringLiteral("health"), QStringLiteral("health off")));
    QVERIFY(!router.isReady());
    QCOMPARE(router.backendName(), QStringLiteral("backend_not_ready"));
}

void TestSubsystems::testRadioRequestedIgnoresProfileSyncState()
{
    FakeSubsystemRunner runner;
    SubsystemController controller(&runner);
    RadioController radio(&controller);

    // A profile enabling Wi-Fi sync is not a user request for the radio.
    RadioConfig config;
    config.wifi.state = RadioState::On;
    config.ble.state = RadioState::On;
    QVERIFY(radio.applyConfig(config));
    QVERIFY(!radio.wifiRequested());
    QVERIFY(!radio.bleRequested());

    QVERIFY(radio.setWifiState(true));
    QVERIFY(radio.wifiRequested());
    QVERIFY(!radio.bleRequested());

    // Switching profile again must not clear the manual request.
    QVERIFY(radio.applyConfig(config));
    QVERIFY(radio.wifiRequested());

    QVERIFY(radio.setWifiState(false));
    QVERIFY(!radio.wifiRequested());
}

namespace {
qint64 testNowMs()
{
    return monotonicNanoseconds() / 1000000;
}

// The radio under test: the idle watch is the same class for both.
struct IdleTarget {
    RadioController &radio;
    bool ble;

    QString subsystem() const
    {
        return ble ? QStringLiteral("bluetooth") : QStringLiteral("wifi");
    }
    QString otherSubsystem() const
    {
        return ble ? QStringLiteral("wifi") : QStringLiteral("bluetooth");
    }
    QByteArray lockName() const
    {
        return ble ? QByteArray("bolide_ble_idle")
                   : QByteArray("bolide_wifi_idle");
    }
    RadioIdleWatch &watch() const
    {
        return ble ? radio.bleIdle() : radio.wifiIdle();
    }
    bool request(bool on) const
    {
        return ble ? radio.setBleState(on) : radio.setWifiState(on);
    }
    bool requested() const
    {
        return ble ? radio.bleRequested() : radio.wifiRequested();
    }
    QJsonObject idleDiagnostics() const
    {
        return radio.diagnostics()
            .value(ble ? QStringLiteral("ble_idle")
                       : QStringLiteral("wifi_idle"))
            .toObject();
    }
    RadioConfig profileConfigWithRadioOn() const
    {
        RadioConfig config;
        (ble ? config.ble : config.wifi).state = RadioState::On;
        return config;
    }
};

void addIdleRadioRows()
{
    QTest::addColumn<bool>("ble");
    QTest::newRow("bluetooth") << true;
    QTest::newRow("wifi") << false;
}

bool pollIdleWatch(RadioIdleWatch &watch)
{
    return QMetaObject::invokeMethod(&watch, "poll", Qt::DirectConnection);
}
}

void TestSubsystems::testIdleShutdownSwitchesOffAnUnusedRadio_data()
{
    addIdleRadioRows();
}

void TestSubsystems::testIdleShutdownSwitchesOffAnUnusedRadio()
{
    QFETCH(bool, ble);
    FakeSubsystemRunner runner;
    SubsystemController controller(&runner);
    RadioController radio(&controller);
    const IdleTarget target{radio, ble};
    RadioIdleWatch &watch = target.watch();
    QSignalSpy shutdowns(&radio, &RadioController::radioIdleShutdown);
    RadioIdleWatch::Activity answer = RadioIdleWatch::Activity::Idle;
    int probes = 0;
    watch.setProbe([&answer, &probes](RadioIdleWatch::Report report) {
        ++probes;
        report(answer);
    });

    // No request, no timer: an idle system pays nothing for the watch.
    QVERIFY(!watch.m_timer.isActive());
    QVERIFY(target.request(true));
    QVERIFY(watch.m_timer.isActive());

    // Idle, but not for long enough yet.
    QVERIFY(pollIdleWatch(watch));
    QCOMPARE(probes, 1);
    QVERIFY(target.requested());
    QCOMPARE(shutdowns.count(), 0);

    watch.m_idleSinceMs = testNowMs() - 121000;
    QVERIFY(pollIdleWatch(watch));
    QVERIFY(!target.requested());
    QCOMPARE(shutdowns.count(), 1);
    QCOMPARE(shutdowns.first().first().toString(), target.subsystem());
    QVERIFY(!watch.m_timer.isActive());
    QTRY_VERIFY(!controller.isActive(target.subsystem()));
    QCOMPARE(target.idleDiagnostics().value(QStringLiteral("shutdowns"))
                 .toInt(), 1);

    // Turning it on again starts a fresh countdown.
    QVERIFY(target.request(true));
    QVERIFY(watch.m_timer.isActive());
    QVERIFY(watch.m_idleSinceMs > testNowMs() - 1000);

    // The user switching it off is not an idle shutdown.
    QVERIFY(target.request(false));
    QVERIFY(!watch.m_timer.isActive());
    QCOMPARE(shutdowns.count(), 1);

    // A profile's radio is not the user's request and is never cut.
    QVERIFY(radio.applyConfig(target.profileConfigWithRadioOn()));
    QVERIFY(!watch.m_timer.isActive());
}

void TestSubsystems::testIdleShutdownLeavesProfileHeldRadiosAlone_data()
{
    addIdleRadioRows();
}

void TestSubsystems::testIdleShutdownLeavesProfileHeldRadiosAlone()
{
    QFETCH(bool, ble);
    FakeSubsystemRunner runner;
    SubsystemController controller(&runner);
    RadioController radio(&controller);
    const IdleTarget target{radio, ble};
    RadioIdleWatch &watch = target.watch();
    QSignalSpy shutdowns(&radio, &RadioController::radioIdleShutdown);
    watch.setProbe([](RadioIdleWatch::Report report) {
        report(RadioIdleWatch::Activity::Idle);
    });
    const auto poll = [&watch] { QVERIFY(pollIdleWatch(watch)); };

    // A profile that calls for the radio keeps it on, however idle it is,
    // and the toggle is not flipped off under a radio that stays up.
    QVERIFY(controller.setRequirements(
        QStringLiteral("profile"), {target.subsystem()},
        QStringLiteral("test")));
    QVERIFY(target.request(true));
    watch.m_idleSinceMs = testNowMs() - 121000;
    poll();
    QVERIFY(target.requested());
    QCOMPARE(shutdowns.count(), 0);
    QCOMPARE(watch.m_idleSinceMs, qint64(-1));
    QVERIFY(controller.isActive(target.subsystem()));

    // A profile that does not (Week) leaves the radio to the idle watch,
    // which still wants a full idle stretch after the profile let go.
    QVERIFY(controller.requestRequirements(
        QStringLiteral("profile"), QSet<QString>(), QStringLiteral("test")));
    poll();
    QCOMPARE(shutdowns.count(), 0);
    watch.m_idleSinceMs = testNowMs() - 121000;
    poll();
    QCOMPARE(shutdowns.count(), 1);
    QVERIFY(!target.requested());
    QTRY_VERIFY(!controller.isActive(target.subsystem()));

    // The other radio's demand never counts as a reason to hold this one.
    QVERIFY(controller.requestRequirements(
        QStringLiteral("profile"), {target.otherSubsystem()},
        QStringLiteral("test")));
    QVERIFY(target.request(true));
    watch.m_idleSinceMs = testNowMs() - 121000;
    poll();
    QCOMPARE(shutdowns.count(), 2);
}

void TestSubsystems::testIdleShutdownTrustsOnlyAFullIdleStretch_data()
{
    addIdleRadioRows();
}

void TestSubsystems::testIdleShutdownTrustsOnlyAFullIdleStretch()
{
    QFETCH(bool, ble);
    FakeSubsystemRunner runner;
    SubsystemController controller(&runner);
    RadioController radio(&controller);
    const IdleTarget target{radio, ble};
    RadioIdleWatch &watch = target.watch();
    QSignalSpy shutdowns(&radio, &RadioController::radioIdleShutdown);
    RadioIdleWatch::Activity answer = RadioIdleWatch::Activity::Active;
    bool busy = false;
    watch.setBusyGuard([&busy] { return busy; });
    watch.setProbe([&answer](RadioIdleWatch::Report report) {
        report(answer);
    });
    QVERIFY(target.request(true));
    const auto poll = [&watch] { QVERIFY(pollIdleWatch(watch)); };
    const auto expectStillOnAndClockReset = [&] {
        poll();
        QVERIFY(target.requested());
        QCOMPARE(shutdowns.count(), 0);
        QCOMPARE(watch.m_idleSinceMs, qint64(-1));
    };

    // A connected device, a joined network or discovery is use, however
    // long the radio has been on.
    watch.m_idleSinceMs = testNowMs() - 600000;
    expectStillOnAndClockReset();

    // Not being able to tell is not, unless a limit is set.
    answer = RadioIdleWatch::Activity::Unknown;
    watch.m_idleSinceMs = testNowMs() - 600000;
    expectStillOnAndClockReset();

    // The idle stretch has to be seen end to end: the first idle answer
    // after use starts the clock instead of finishing it.
    answer = RadioIdleWatch::Activity::Idle;
    poll();
    QVERIFY(target.requested());
    QVERIFY(watch.m_idleSinceMs >= 0);
    QVERIFY(testNowMs() - watch.m_idleSinceMs < 5000);

    // Something else needing the radio (an audio lease) holds it even if
    // the helper says idle.
    busy = true;
    watch.m_idleSinceMs = testNowMs() - 600000;
    expectStillOnAndClockReset();
    busy = false;

    // A reply that arrives after the radio went off is ignored.
    RadioIdleWatch::Report late;
    watch.setProbe([&late](RadioIdleWatch::Report report) {
        late = std::move(report);
    });
    QVERIFY(target.request(true));
    poll();
    QVERIFY(late);
    QVERIFY(target.request(false));
    late(RadioIdleWatch::Activity::Idle);
    QCOMPARE(shutdowns.count(), 0);
    QCOMPARE(watch.m_idleSinceMs, qint64(-1));

    // Without a probe the idle shutdown is off.
    watch.setProbe(nullptr);
    QVERIFY(target.request(true));
    QVERIFY(!watch.m_timer.isActive());
}

void TestSubsystems::testIdleShutdownAfterUnclearChecks()
{
    QTemporaryDir dir;
    for (const char *name : {"wake_lock", "wake_unlock"})
        QFile(dir.filePath(QLatin1String(name))).open(QIODevice::WriteOnly);
    FakeSubsystemRunner runner;
    SubsystemController controller(&runner);
    RadioController radio(&controller);
    RadioIdleWatch &watch = radio.bleIdle();
    RadioIdleWatch::Activity answer = RadioIdleWatch::Activity::Unknown;
    bool audio = false;
    watch.setMostUnclear(3);
    watch.setWakeLockDirectory(dir.path());
    watch.setBusyGuard([&audio] { return audio; });
    watch.setProbe([&answer](RadioIdleWatch::Report report) {
        report(answer);
    });
    QVERIFY(radio.setBleState(true));
    const auto poll = [&watch](int times) {
        for (int i = 0; i < times; ++i)
            QVERIFY(pollIdleWatch(watch));
    };
    // Any use in between starts the count again.
    poll(2);
    QVERIFY(watch.m_wakeLockHeld);
    audio = true;
    poll(1);
    QVERIFY(!watch.m_wakeLockHeld);
    audio = false;
    poll(2);
    answer = RadioIdleWatch::Activity::Active;
    poll(1);
    answer = RadioIdleWatch::Activity::Unknown;
    poll(2);
    // A strap, or anything else with a requirement of its own.
    QVERIFY(controller.requestRequirements(
        QStringLiteral("heart-rate-strap"), {QStringLiteral("bluetooth")},
        QStringLiteral("test")));
    poll(5);
    QVERIFY(radio.bleRequested());
    controller.clearRequirements(QStringLiteral("heart-rate-strap"),
                                 QStringLiteral("test"));
    // An idle answer does not: both kinds in turns would never end.
    poll(2);
    answer = RadioIdleWatch::Activity::Idle;
    poll(1);
    QVERIFY(radio.bleRequested());
    answer = RadioIdleWatch::Activity::Unknown;
    poll(1);
    QVERIFY(!radio.bleRequested());
    QTRY_VERIFY(!watch.m_wakeLockHeld);
}

void TestSubsystems::testIdleShutdownHoldsAWakeLockOnlyWhileCounting_data()
{
    addIdleRadioRows();
}

void TestSubsystems::testIdleShutdownHoldsAWakeLockOnlyWhileCounting()
{
    QFETCH(bool, ble);
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QFile(dir.filePath(QStringLiteral("wake_lock"))).open(QIODevice::WriteOnly);
    QFile(dir.filePath(QStringLiteral("wake_unlock")))
        .open(QIODevice::WriteOnly);
    const auto contents = [&dir](const char *name) {
        QFile file(dir.filePath(QString::fromLatin1(name)));
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
    };

    FakeSubsystemRunner runner;
    SubsystemController controller(&runner);
    RadioController radio(&controller);
    const IdleTarget target{radio, ble};
    RadioIdleWatch &watch = target.watch();
    const auto held = [&target] {
        return target.idleDiagnostics()
            .value(QStringLiteral("wake_lock_held")).toBool();
    };
    RadioIdleWatch::Activity answer = RadioIdleWatch::Activity::Idle;
    watch.setWakeLockDirectory(dir.path());
    watch.setProbe([&answer](RadioIdleWatch::Report report) {
        report(answer);
    });
    QVERIFY(contents("wake_lock").isEmpty());

    // The system would suspend and freeze the countdown, so it is held up
    // for the countdown: a timed lock that outlives the timeout.
    QVERIFY(target.request(true));
    QVERIFY(held());
    const QList<QByteArray> lock = contents("wake_lock").split(' ');
    QCOMPARE(lock.size(), 2);
    QCOMPARE(lock.at(0), target.lockName());
    const qint64 heldMs = lock.at(1).toLongLong() / 1000000;
    QVERIFY(heldMs > RadioIdleWatch::DEFAULT_TIMEOUT_MS &&
            heldMs <= RadioIdleWatch::DEFAULT_TIMEOUT_MS +
                RadioIdleWatch::DEFAULT_POLL_MS + 3000);

    // A radio in use needs no countdown, so it needs no lock.
    answer = RadioIdleWatch::Activity::Active;
    QVERIFY(pollIdleWatch(watch));
    QVERIFY(!held());
    QCOMPARE(contents("wake_unlock"), target.lockName());

    // A cue that activity ended probes at once and rides out the window in
    // which a disconnect is still expected.
    QFile(dir.filePath(QStringLiteral("wake_unlock")))
        .open(QIODevice::WriteOnly | QIODevice::Truncate);
    watch.activityMayHaveChanged();
    QVERIFY(held());
    QVERIFY(pollIdleWatch(watch));
    QVERIFY(held());
    watch.m_kickUntilMs = testNowMs() - 1;
    QVERIFY(pollIdleWatch(watch));
    QVERIFY(!held());

    // Switching the radio off, by whoever, drops the lock.
    answer = RadioIdleWatch::Activity::Idle;
    QVERIFY(pollIdleWatch(watch));
    QVERIFY(held());
    QVERIFY(target.request(false));
    QTRY_VERIFY(!held());
}

void TestSubsystems::testWakeLockLastsUntilTheRadioIsOff_data()
{
    QTest::addColumn<bool>("ble");
    QTest::addColumn<QString>("how");
    for (const char *how : {"idle", "user", "airplane", "fails"}) {
        for (bool ble : {true, false})
            QTest::newRow(qPrintable(QStringLiteral("%1 %2").arg(
                ble ? QStringLiteral("bluetooth") : QStringLiteral("wifi"),
                QLatin1String(how)))) << ble << how;
    }
}

void TestSubsystems::testWakeLockLastsUntilTheRadioIsOff()
{
    QFETCH(bool, ble);
    QFETCH(QString, how);
    QTemporaryDir dir;
    for (const char *name : {"wake_lock", "wake_unlock"})
        QFile(dir.filePath(QLatin1String(name))).open(QIODevice::WriteOnly);
    FakeSubsystemRunner runner;
    SubsystemController controller(&runner);
    RadioController radio(&controller);
    const IdleTarget target{radio, ble};
    RadioIdleWatch &watch = target.watch();
    watch.setWakeLockDirectory(dir.path());
    watch.setProbe([](RadioIdleWatch::Report report) {
        report(RadioIdleWatch::Activity::Idle);
    });
    QVERIFY(target.request(true));
    QTRY_VERIFY(controller.isActive(target.subsystem()) &&
                !controller.isTransitioning());
    QVERIFY(watch.m_wakeLockHeld);
    if (how == QLatin1String("fails"))
        runner.failStops = target.subsystem();
    bool heldWhenOff = false;
    connect(&controller, &SubsystemController::subsystemStateChanged, this,
            [&](const QString &subsystem, const QString &state) {
        if (subsystem == target.subsystem() &&
            state == QLatin1String("inactive"))
            heldWhenOff = watch.m_wakeLockHeld;
    });
    if (how == QLatin1String("user")) {
        QVERIFY(target.request(false));
    } else if (how == QLatin1String("airplane")) {
        radio.setAirplaneMode(true);
    } else {
        watch.m_idleSinceMs = testNowMs() - 121000;
        QVERIFY(pollIdleWatch(watch));
    }
    QVERIFY(!target.requested());
    QVERIFY(controller.isActive(target.subsystem()));
    QVERIFY(watch.m_wakeLockHeld);
    QFile lock(dir.filePath(QStringLiteral("wake_lock")));
    QVERIFY(lock.open(QIODevice::ReadOnly));
    const qint64 heldMs = lock.readAll().split(' ').at(1).toLongLong() / 1000000;
    QVERIFY(heldMs >= RadioIdleWatch::SWITCH_OFF_MS &&
            heldMs <= RadioIdleWatch::SWITCH_OFF_MS + 3000);
    if (how == QLatin1String("fails")) {
        QSignalSpy tries(&controller,
                         &SubsystemController::transitionStateChanged);
        QTRY_VERIFY(!tries.isEmpty() &&
                    !tries.last().first().toBool());
        // It is tried again, so the lock stays.
        QTest::qWait(20);
        QVERIFY(controller.isTransitioning());
        QVERIFY(watch.m_wakeLockHeld);
        // As after the last try.
        controller.requestShutdown();
        emit controller.transitionStateChanged(false, QStringLiteral("test"));
        QTRY_VERIFY(!watch.m_wakeLockHeld);
        return;
    }
    QTRY_VERIFY(!watch.m_wakeLockHeld);
    QVERIFY(heldWhenOff);
    QVERIFY(!controller.isActive(target.subsystem()));
}

void TestSubsystems::testIdleShutdownCountsEachRadioSeparately()
{
    FakeSubsystemRunner runner;
    SubsystemController controller(&runner);
    RadioController radio(&controller);
    QSignalSpy shutdowns(&radio, &RadioController::radioIdleShutdown);
    RadioIdleWatch::Activity bluetooth = RadioIdleWatch::Activity::Active;
    RadioIdleWatch::Activity wifi = RadioIdleWatch::Activity::Idle;
    radio.bleIdle().setProbe([&bluetooth](RadioIdleWatch::Report report) {
        report(bluetooth);
    });
    radio.wifiIdle().setProbe([&wifi](RadioIdleWatch::Report report) {
        report(wifi);
    });
    QVERIFY(radio.setBleState(true));
    QVERIFY(radio.setWifiState(true));

    // A connected speaker keeps Bluetooth up while an unused Wi-Fi goes off.
    radio.bleIdle().m_idleSinceMs = testNowMs() - 600000;
    radio.wifiIdle().m_idleSinceMs = testNowMs() - 600000;
    QVERIFY(pollIdleWatch(radio.bleIdle()));
    QVERIFY(pollIdleWatch(radio.wifiIdle()));
    QCOMPARE(shutdowns.count(), 1);
    QCOMPARE(shutdowns.first().first().toString(), QStringLiteral("wifi"));
    QVERIFY(radio.bleRequested());
    QVERIFY(!radio.wifiRequested());
    QTRY_VERIFY(!controller.isActive(QStringLiteral("wifi")));
    QTRY_VERIFY(controller.isActive(QStringLiteral("bluetooth")));
    QVERIFY(radio.bleIdle().m_timer.isActive());
    QVERIFY(!radio.wifiIdle().m_timer.isActive());
}

void TestSubsystems::testRadioSyncWindowIsBoundedAndRetryable()
{
    FakeSubsystemRunner runner;
    SubsystemController controller(&runner);
    RadioController radio(&controller);
    QSignalSpy triggered(&radio, &RadioController::syncTriggered);
    QSignalSpy windows(&radio, &RadioController::syncWindowChanged);

    RadioConfig config;
    config.ble.state = RadioState::On;
    config.ble.sync_mode = SyncMode::Interval;
    config.ble.interval_hours = 2;
    config.ble.max_duration_minutes = 5;
    QVERIFY(radio.applyConfig(config));

    QVERIFY(QMetaObject::invokeMethod(
        &radio, "onSyncTimer", Qt::DirectConnection));
    QTRY_COMPARE(triggered.count(), 1);
    QTRY_VERIFY(controller.isActive(QStringLiteral("bluetooth")));
    QVERIFY(radio.diagnostics()
                .value(QStringLiteral("sync_window_active")).toBool());
    QCOMPARE(windows.last().at(0).toBool(), true);

    radio.syncCompleted();
    QVERIFY(!radio.diagnostics()
                 .value(QStringLiteral("sync_requirement_requested"))
                 .toBool());
    QTRY_VERIFY(!controller.isActive(QStringLiteral("bluetooth")));
    QVERIFY(!radio.diagnostics()
                 .value(QStringLiteral("sync_window_active")).toBool());
    QCOMPARE(windows.last().at(0).toBool(), false);

    runner.failStarts = QStringLiteral("bluetooth");
    QVERIFY(QMetaObject::invokeMethod(
        &radio, "onSyncTimer", Qt::DirectConnection));
    QCOMPARE(triggered.count(), 1);
    QVERIFY(!controller.isActive(QStringLiteral("bluetooth")));
    QVERIFY(!radio.diagnostics()
                 .value(QStringLiteral("sync_window_active")).toBool());
    QTRY_VERIFY(!radio.diagnostics()
                 .value(QStringLiteral("last_error")).toString().isEmpty());

    runner.failStarts.clear();
    QVERIFY(controller.retryPending());
    QCOMPARE(triggered.count(), 2);
    QVERIFY(controller.isActive(QStringLiteral("bluetooth")));
    QVERIFY(radio.diagnostics()
                .value(QStringLiteral("sync_window_active")).toBool());

    const int windowCount = windows.count();
    radio.stop();
    QVERIFY(!radio.diagnostics()
                 .value(QStringLiteral("sync_window_active")).toBool());
    // The failed-start retry above still has its bounded five-second backoff.
    QTRY_VERIFY_WITH_TIMEOUT(
        !controller.isActive(QStringLiteral("bluetooth")), 7000);
    QCOMPARE(windows.count(), windowCount + 1);
    radio.stop();
    QCOMPARE(windows.count(), windowCount + 1);

    config.ble.state = RadioState::Off;
    QVERIFY(radio.applyConfig(config));
    QVERIFY(!controller.diagnostics()
                 .value(QStringLiteral("retry_pending")).toBool());
    QVERIFY(radio.diagnostics()
                .value(QStringLiteral("sync_subsystem")).toString().isEmpty());
}

void TestSubsystems::testScheduledSyncStartsARadioTheIdleWatchThenStops_data()
{
    addIdleRadioRows();
}

void TestSubsystems::testScheduledSyncStartsARadioTheIdleWatchThenStops()
{
    QFETCH(bool, ble);
    FakeSubsystemRunner runner;
    SubsystemController controller(&runner);
    RadioController radio(&controller);
    const IdleTarget target{radio, ble};
    RadioIdleWatch &watch = target.watch();
    QSignalSpy starts(&radio, &RadioController::radioScheduledStart);
    QSignalSpy shutdowns(&radio, &RadioController::radioIdleShutdown);
    watch.setProbe([](RadioIdleWatch::Report report) {
        report(RadioIdleWatch::Activity::Idle);
    });

    QCOMPARE(radio.startScheduledSync(QStringLiteral("nfc")),
             QStringLiteral("failed"));
    QCOMPARE(starts.count(), 0);

    // The sync is the user's own request, so the idle watch is counting.
    QCOMPARE(radio.startScheduledSync(target.subsystem()),
             QStringLiteral("started"));
    QVERIFY(target.requested());
    QVERIFY(watch.m_timer.isActive());
    QCOMPARE(starts.count(), 1);
    QCOMPARE(starts.first().first().toString(), target.subsystem());
    QTRY_VERIFY(controller.isActive(target.subsystem()));
    QVERIFY(!controller.isActive(target.otherSubsystem()));

    // Already on, by hand or from an earlier sync: nothing to restart.
    QCOMPARE(radio.startScheduledSync(target.subsystem()),
             QStringLiteral("already_on"));
    QCOMPARE(starts.count(), 1);

    // Nothing is forced off: the idle watch does it after its idle stretch.
    QCOMPARE(shutdowns.count(), 0);
    watch.m_idleSinceMs = testNowMs() - 121000;
    QVERIFY(pollIdleWatch(watch));
    QVERIFY(!target.requested());
    QCOMPARE(shutdowns.count(), 1);
    QTRY_VERIFY(!controller.isActive(target.subsystem()));

    // The next scheduled sync starts it again.
    QCOMPARE(radio.startScheduledSync(target.subsystem()),
             QStringLiteral("started"));
    QCOMPARE(starts.count(), 2);

    // Airplane mode keeps the schedule from starting a radio.
    QVERIFY(radio.setAirplaneMode(true));
    QTRY_VERIFY(!controller.isActive(target.subsystem()));
    QCOMPARE(radio.startScheduledSync(target.subsystem()),
             QStringLiteral("airplane"));
    QVERIFY(!target.requested());
    QCOMPARE(starts.count(), 2);
}

void TestSubsystems::testAirplaneModeOverridesPolicyButNotManualRadios()
{
    FakeSubsystemRunner runner;
    SubsystemController controller(&runner);
    RadioController radio(&controller);
    QSignalSpy triggered(&radio, &RadioController::syncTriggered);

    RadioConfig config;
    config.ble.state = RadioState::On;
    config.ble.sync_mode = SyncMode::Interval;
    config.ble.interval_hours = 2;
    config.ble.max_duration_minutes = 5;
    QVERIFY(radio.applyConfig(config));
    QVERIFY(controller.requestRequirements(
        QStringLiteral("profile"),
        {QStringLiteral("bluetooth"), QStringLiteral("wifi")},
        QStringLiteral("profile")));
    QVERIFY(radio.setWifiState(true));
    QTRY_VERIFY(controller.isActive(QStringLiteral("wifi")));
    QTRY_VERIFY(controller.isActive(QStringLiteral("bluetooth")));

    QVERIFY(radio.setAirplaneMode(true));
    QTRY_VERIFY(!controller.isActive(QStringLiteral("wifi")));
    QTRY_VERIFY(!controller.isActive(QStringLiteral("bluetooth")));
    QVERIFY(!radio.wifiRequested());

    // Neither the profile nor its sync schedule can start a radio.
    QVERIFY(controller.requestRequirements(
        QStringLiteral("profile"),
        {QStringLiteral("bluetooth"), QStringLiteral("wifi")},
        QStringLiteral("profile again")));
    QVERIFY(QMetaObject::invokeMethod(
        &radio, "onSyncTimer", Qt::DirectConnection));
    QCOMPARE(triggered.count(), 0);
    QVERIFY(!controller.isActive(QStringLiteral("bluetooth")));
    QVERIFY(!controller.isActive(QStringLiteral("wifi")));
    QVERIFY(!controller.diagnostics()
                 .value(QStringLiteral("retry_pending")).toBool());

    // The user can still switch one radio on by hand.
    QVERIFY(radio.setBleState(true));
    QTRY_VERIFY(controller.isActive(QStringLiteral("bluetooth")));
    QVERIFY(!controller.isActive(QStringLiteral("wifi")));

    // Leaving airplane mode hands the radios back to the profile.
    QVERIFY(radio.setAirplaneMode(false));
    QTRY_VERIFY(controller.isActive(QStringLiteral("wifi")));
    QVERIFY(controller.isActive(QStringLiteral("bluetooth")));
}

void TestSubsystems::testAirplaneModePersistsAcrossRestart()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("state/airplane-mode"));
    FakeSubsystemRunner runner;
    {
        SubsystemController controller(&runner);
        RadioController radio(&controller);
        radio.setAirplaneStatePath(path);
        QVERIFY(!radio.airplaneMode());
        QVERIFY(radio.setAirplaneMode(true));
    }
    {
        SubsystemController controller(&runner);
        RadioController radio(&controller);
        radio.setAirplaneStatePath(path);
        QVERIFY(radio.airplaneMode());
        QVERIFY(controller.requestRequirements(
            QStringLiteral("profile"), {QStringLiteral("wifi")},
            QStringLiteral("profile")));
        QVERIFY(!controller.isActive(QStringLiteral("wifi")));
        QVERIFY(radio.setAirplaneMode(false));
    }
    SubsystemController controller(&runner);
    RadioController radio(&controller);
    radio.setAirplaneStatePath(path);
    QVERIFY(!radio.airplaneMode());
}

QTEST_MAIN(TestSubsystems)
#include "tst_subsystems.moc"
