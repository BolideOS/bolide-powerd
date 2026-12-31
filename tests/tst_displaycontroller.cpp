#include <QtTest/QtTest>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingReply>
#include <QTemporaryDir>

#include "common.h"
#include "dbusinterface.h"
#include "displaycontroller.h"
#include "displaybackend.h"
#include "subsystemcontroller.h"
#include "touchquiesce.h"
#include "batterymonitor.h"
#include "monotonic.h"
#include "physicalinputreader.h"

class FakeMceDisplayAdapter : public DisplayBackend
{
    Q_OBJECT

public:
    enum class Kind {
        DisplayQuery,
        ConfigGet,
        ConfigSet,
        DisplaySet
    };

    struct Request {
        quint64 id = 0;
        Kind kind = Kind::DisplayQuery;
        QString key;
        QVariant value;
        bool replied = false;
    };

    explicit FakeMceDisplayAdapter(QObject *parent = nullptr)
        : DisplayBackend(parent)
    {
    }

    bool available() const override { return m_available; }
    bool supportsDisplayLeases() const override { return true; }
    bool supportsTouchControl() const override { return true; }
    bool supportsInputPolicy() const override
    {
        return m_supportsInputPolicy;
    }
    LowPowerDisplayCapabilities lowPowerDisplayCapabilities() const override
    {
        return m_lowPowerDisplayCapabilities;
    }

    quint64 queryDisplayState() override
    {
        return add(Kind::DisplayQuery, QString(), QVariant());
    }

    quint64 getConfig(const QString &path) override
    {
        return add(Kind::ConfigGet, path, QVariant());
    }

    quint64 setConfig(
        const QString &path, const QVariant &value) override
    {
        return add(Kind::ConfigSet, path, value);
    }

    quint64 requestDisplayState(const QString &state) override
    {
        return add(Kind::DisplaySet, state, QVariant());
    }

    quint64 requestDisplayState(
        const QString &state, qint64 physicalInputMonotonicNs,
        qint64 lifecycleRequestMonotonicNs) override
    {
        physicalInputNs = physicalInputMonotonicNs;
        lifecycleRequestNs = lifecycleRequestMonotonicNs;
        return requestDisplayState(state);
    }

    void setAvailable(bool available)
    {
        if (m_available == available)
            return;
        m_available = available;
        emit availabilityChanged(available);
    }

    void finish(quint64 id, bool success, const QVariant &value,
                const QString &error = QString())
    {
        Request *request = find(id);
        if (request)
            request->replied = true;
        emit operationFinished(id, success, value, error);
    }

    void finishInitial(const QString &displayState)
    {
        const QList<quint64> ids = pendingIds();
        for (quint64 id : ids) {
            Request *request = find(id);
            if (!request)
                continue;
            if (request->kind == Kind::DisplayQuery) {
                finish(id, true, displayState);
            } else if (request->kind == Kind::ConfigGet) {
                if (request->key == QLatin1String("aod"))
                    finish(id, true, false);
                else if (request->key == QLatin1String("tilt"))
                    finish(id, true, true);
                else if (request->key == QLatin1String("tap"))
                    finish(id, true, QString());
                else if (request->key == QLatin1String("blank"))
                    finish(id, true, 0);
                else
                    finish(id, false, QVariant(),
                           QStringLiteral("unexpected config path"));
            }
        }
    }

    QList<quint64> pendingIds() const
    {
        QList<quint64> ids;
        for (const Request &request : requests) {
            if (!request.replied)
                ids.append(request.id);
        }
        return ids;
    }

    quint64 nextPending(Kind kind, const QString &key = QString()) const
    {
        for (auto it = requests.crbegin(); it != requests.crend(); ++it) {
            if (!it->replied && it->kind == kind &&
                (key.isEmpty() || it->key == key))
                return it->id;
        }
        return 0;
    }

    Request request(quint64 id) const
    {
        for (const Request &request : requests) {
            if (request.id == id)
                return request;
        }
        return Request();
    }

    bool m_available = true;
    bool m_supportsInputPolicy = true;
    LowPowerDisplayCapabilities m_lowPowerDisplayCapabilities;
    qint64 physicalInputNs = 0;
    qint64 lifecycleRequestNs = 0;
    QList<Request> requests;

private:
    Request *find(quint64 id)
    {
        for (Request &request : requests) {
            if (request.id == id)
                return &request;
        }
        return nullptr;
    }

    quint64 add(Kind kind, const QString &key, const QVariant &value)
    {
        Request request;
        request.id = ++m_nextId;
        request.kind = kind;
        request.key = key;
        request.value = value;
        requests.append(request);
        return request.id;
    }

    quint64 m_nextId = 0;
};

class FakeTouchSubsystemRunner : public SubsystemCommandRunner
{
public:
    Result run(const QString &program, const QStringList &arguments,
               int) override
    {
        Result result;
        result.success = true;
        result.exitCode = 0;
        if (program ==
                QLatin1String("/usr/libexec/bolide-subsystemctl") &&
            arguments.value(0) == QLatin1String("status")) {
            const QString subsystem = arguments.value(1);
            if (subsystem == QLatin1String("touch")) {
                result.output =
                    QStringLiteral("touch %1 %2\nhardware-touch %3 %4")
                        .arg(touchState, touchReason,
                             touchHardwareState, touchHardwareReason) +
                    QStringLiteral(
                        "\ntouch-diagnostics "
                        "sleep_status=%1 gesture=%2")
                        .arg(touchSleepStatus, touchGesture);
            } else if (subsystem == QLatin1String("sensors")) {
                result.output = QStringLiteral(
                    "sensors inactive reset-complete\n"
                    "hardware-sensors inactive stopped");
            } else {
                result.output =
                    subsystem + QStringLiteral(" unknown not-requested\n") +
                    QStringLiteral("hardware-") + subsystem +
                    QStringLiteral(" unknown not-requested");
            }
            return result;
        }
        const bool helper =
            program == QLatin1String("/usr/libexec/bolide-subsystemctl");
        if (!helper && program != QLatin1String("/bin/systemctl"))
            return result;
        QString action =
            arguments.contains(QStringLiteral("start"))
                ? QStringLiteral("start")
                : arguments.contains(QStringLiteral("stop"))
                    ? QStringLiteral("stop")
                    : arguments.value(0);
        const QString last = arguments.last();
        if (helper) {
            if (arguments.value(1) != QLatin1String("touch"))
                return result;
            action = arguments.value(0);
            if (action == QLatin1String("hardware-start"))
                action = QStringLiteral("start");
            else if (action == QLatin1String("hardware-stop"))
                action = QStringLiteral("stop");
        }
        if (action == QLatin1String("is-active")) {
            result.success =
                last.contains(QStringLiteral("@touch.service")) &&
                touchState == QLatin1String("active");
            return result;
        }
        if (!helper && !last.contains(QStringLiteral("@touch.service")))
            return result;
        if (action == QLatin1String("start")) {
            if (touchState == QLatin1String("active"))
                return result;
            ++touchStarts;
            if (holdStart) {
                touchState = QStringLiteral("starting");
                touchReason = QStringLiteral("job-active");
                touchHardwareState =
                    QStringLiteral("transitioning");
                touchHardwareReason = QStringLiteral("job-active");
                return result;
            }
            if (failStart) {
                result.success = false;
                result.exitCode = 1;
                touchState = QStringLiteral("faulted");
                touchReason = QStringLiteral(
                    "touch-write-retryable-fault");
                touchHardwareState = QStringLiteral("faulted");
                touchHardwareReason =
                    QStringLiteral("touch-write-retryable-fault");
                return result;
            }
            setTouchActive();
        } else if (action == QLatin1String("stop")) {
            if (touchState == QLatin1String("inactive"))
                return result;
            ++touchStops;
            if (failStop) {
                result.success = false;
                result.exitCode = 1;
                touchState = QStringLiteral("faulted");
                touchReason =
                    QStringLiteral("touch-readback-mismatch");
                touchHardwareState = QStringLiteral("faulted");
                touchHardwareReason =
                    QStringLiteral("touch-readback-mismatch");
                return result;
            }
            if (holdStop)
                return result;
            setTouchInactive();
        }
        return result;
    }

    void setTouchActive()
    {
        touchState = QStringLiteral("active");
        touchReason = QStringLiteral("easy-wake-ready");
        touchHardwareState = QStringLiteral("active");
        touchHardwareReason = QStringLiteral("easy-wake-enabled");
    }

    void setTouchInactive()
    {
        touchState = QStringLiteral("inactive");
        touchReason =
            QStringLiteral("consumers-stopped-hardware-stopped");
        touchHardwareState = QStringLiteral("inactive");
        touchHardwareReason = QStringLiteral("stopped");
    }

    QString touchState = QStringLiteral("inactive");
    QString touchReason =
        QStringLiteral("consumers-stopped-hardware-stopped");
    QString touchHardwareState = QStringLiteral("inactive");
    QString touchHardwareReason = QStringLiteral("stopped");
    QString touchSleepStatus = QStringLiteral("on");
    QString touchGesture = QStringLiteral("0x01");
    int touchStarts = 0;
    int touchStops = 0;
    bool failStart = false;
    bool holdStart = false;
    bool failStop = false;
    bool holdStop = false;
};

class TestDisplayController : public QObject
{
    Q_OBJECT

private slots:
    void init();
    void cleanup();
    void initialStateWaitsForMceAndExactReadback();
    void lateMceOwnerAndServiceRestartInvalidateCallbacks();
    void policyReadbackMismatchIsFaulted();
    void inputLeasesAreRefcountedAndPreblankSerialized();
    void pendingForegroundRequestProtectsTheWakeUntilItsDeadline();
    void pendingPanelTransitionObservesWithoutRepeatingTheWrite();
    void weekOffStopsTouchBeforeBlank();
    void nativeWakeAndBlankSerializeTouch();
    void nativeWakeCompletesWhileTouchStarts();
    void touchStateEventsDoNotExtendNativeInactivity();
    void initialNativeOnDoesNotArmInactivity();
    void nativeFailedBlankIsRetriedUntilPanelIsOff();
    void nativeInactivityTimerSurvivesQueuedForeignOperation();
    void nativeProfileWithHeldLeaseNeedsNoBlankConfig();
    void blankWatchdogDoesNotBlankNeverArmedDisplay();
    void userInteractionExtendsArmedInactivity();
    void heldTouchContactDefersNativeInactivity();
    void profileChangeKeepsTheScreenOn();
    void heldTouchContactIsBounded();
    void touchBeforeBlankStartsCancelsIt();
    void touchWhileTouchStopsCancelsBlankAndRestoresTouch();
    void touchAfterPanelRequestDoesNotCancelBlank();
    void touchContactTrackerFollowsSlotsAndOverflow();
    void expiredLeaseStopsTouchBeforeBlank();
    void mceOutageExpiresLeaseLogically();
    void activeLeaseDriftIsRepaired();
    void unrelatedTransitionDoesNotBlockPhysicalTapOff();
    void invalidMceSignalIsRetriedWithoutSynthesizingState();
    void displayOffRefreshesTouchSleepObservation();
    void touchDiagnosticsOnlyRefreshEmitsOnce();
    void retryableTouchStartFailureIsNotApplied();
    void retryableTouchStopFailureKeepsLease();
    void releasingLeaseWaitsForOnAfterUnexpectedBlank();
    void releasingLeaseAfterPhysicalOffKeepsDisplayDark();
    void publicTimeoutReconcilesLateTouchActivation();
    void queuedPublicOperationHonorsOwnDeadline();
    void aodLpmReadbackCompletesBlankRequest();
    void batteryOnlyChangesPublishNewDisplayState();
    void mceIsOwnedOnlyByDisplayAdapter();
    void displayTransportPreservesCallerOwnership();
    void physicalWakeDispatchesNativeDisplayWithoutEventLoopTurn();
    void physicalButtonTogglesNativeDisplay();
    void physicalButtonForcesBlankAfterTouchGrace();
    void physicalOffQuiescesTouchBeforeBlankAndWaitsForStop();
    void physicalOffWithoutQuiesceKeepsGraceAndWaitsForStop();
    void physicalOffWithInactiveTouchSkipsQuiesce();
    void requestedAndInactivityOffGoDarkBeforeTouchStop_data();
    void requestedAndInactivityOffGoDarkBeforeTouchStop();
    void offDuringTouchStartGoesDarkOnceTouchIsUp_data();
    void offDuringTouchStartGoesDarkOnceTouchIsUp();
    void wakeDuringTouchStopRestoresTouch();
    void wakeBeforeTouchStopStartsWaitsForStop();
    void touchQuiesceClearsEasyWakeOnlyWhenSafe();
    void lowPowerDisplayCapabilitiesDefaultToFalse();
    void inactivityTimeoutDefaultsTo7000Ms();
    void inactivityTimeoutRejectsUnlistedValues();
    void inactivityTimeoutChangeAffectsArmedTimer();
    void inactivityTimeoutPersistsAcrossInstances();

private:
    void finishInitial(const QString &displayState =
                       QStringLiteral("on"));
    void startNativeWithTouchActive();
    void finishBlank();
    void finishSetReadback(
        const QString &key, const QVariant &value);
    void finishDisplayReadback(const QString &state);
    QJsonObject resultFor(
        QSignalSpy &spy, quint64 operationId) const;

    FakeMceDisplayAdapter *m_mce = nullptr;
    FakeTouchSubsystemRunner *m_runner = nullptr;
    SubsystemController *m_subsystems = nullptr;
    DisplayController *m_display = nullptr;
};

void TestDisplayController::init()
{
    m_mce = new FakeMceDisplayAdapter(this);
    m_runner = new FakeTouchSubsystemRunner;
    m_subsystems = new SubsystemController(m_runner, this);
    m_display = new DisplayController(
        m_mce, m_subsystems, nullptr, this);
}

void TestDisplayController::cleanup()
{
    delete m_display;
    delete m_subsystems;
    delete m_mce;
    delete m_runner;
    m_display = nullptr;
    m_subsystems = nullptr;
    m_mce = nullptr;
    m_runner = nullptr;
}

void TestDisplayController::finishInitial(const QString &displayState)
{
    m_display->start();
    m_mce->finishInitial(displayState);
    QTRY_VERIFY_WITH_TIMEOUT(
        m_display->state()
            .value(QStringLiteral("state_status")).toString() ==
                QLatin1String("applied"),
        1000);
}

void TestDisplayController::finishSetReadback(
    const QString &key, const QVariant &value)
{
    quint64 setId = 0;
    QTRY_VERIFY_WITH_TIMEOUT(
        (setId = m_mce->nextPending(
             FakeMceDisplayAdapter::Kind::ConfigSet)) != 0,
        1000);
    QCOMPARE(m_mce->request(setId).key, key);
    m_mce->finish(setId, true, true);
    quint64 getId = 0;
    QTRY_VERIFY_WITH_TIMEOUT(
        (getId = m_mce->nextPending(
             FakeMceDisplayAdapter::Kind::ConfigGet,
             m_mce->request(setId).key)) != 0,
        1000);
    m_mce->finish(getId, true, value);
}

void TestDisplayController::finishDisplayReadback(
    const QString &state)
{
    quint64 setId = 0;
    QTRY_VERIFY_WITH_TIMEOUT(
        (setId = m_mce->nextPending(
             FakeMceDisplayAdapter::Kind::DisplaySet)) != 0,
        1000);
    m_mce->finish(setId, true, QVariant());
    quint64 getId = 0;
    QTRY_VERIFY_WITH_TIMEOUT(
        (getId = m_mce->nextPending(
             FakeMceDisplayAdapter::Kind::DisplayQuery)) != 0,
        1000);
    m_mce->finish(getId, true, state);
}

QJsonObject TestDisplayController::resultFor(
    QSignalSpy &spy, quint64 operationId) const
{
    for (const QList<QVariant> &arguments : spy) {
        if (arguments.value(0).toULongLong() ==
                static_cast<qulonglong>(operationId))
            return arguments.value(1).toJsonObject();
    }
    return QJsonObject();
}

void TestDisplayController::physicalWakeDispatchesNativeDisplayWithoutEventLoopTurn()
{
    FakeMceDisplayAdapter native;
    native.m_supportsInputPolicy = false;
    DisplayController controller(&native, nullptr);
    bool dispatchedBeforeTransitionPublish = false;
    connect(
        &controller, &DisplayController::stateChanged,
        [&](const QJsonObject &state) {
            if (state.value(QStringLiteral("display")).toObject()
                    .value(QStringLiteral("serialization_state")).toString() ==
                    QLatin1String("transitioning")) {
                dispatchedBeforeTransitionPublish =
                    native.nextPending(
                        FakeMceDisplayAdapter::Kind::DisplaySet) != 0;
            }
        });
    controller.start();
    native.finishInitial(QStringLiteral("off"));
    QVERIFY(controller.displayState() == QStringLiteral("off"));

    controller.notePhysicalWakeInput(1000000, 1005000);
    const quint64 requestId = native.nextPending(
        FakeMceDisplayAdapter::Kind::DisplaySet,
        QStringLiteral("on"));
    QVERIFY(requestId != 0);
    QVERIFY(dispatchedBeforeTransitionPublish);
    QCOMPARE(native.physicalInputNs, qint64(1000000));
    QCOMPARE(native.lifecycleRequestNs, qint64(1005000));
}

void TestDisplayController::physicalButtonTogglesNativeDisplay()
{
    FakeMceDisplayAdapter native;
    native.m_supportsInputPolicy = false;
    DisplayController controller(&native, nullptr);
    controller.start();
    native.finishInitial(QStringLiteral("off"));
    QTRY_COMPARE(controller.displayState(), QStringLiteral("off"));

    QSignalSpy blanked(
        &controller, &DisplayController::physicalButtonBlankedDisplay);
    bool boostedBeforeBackend = false;
    int boosts = 0;
    connect(&controller, &DisplayController::displayOnRequested, [&]() {
        ++boosts;
        boostedBeforeBackend = native.nextPending(
            FakeMceDisplayAdapter::Kind::DisplaySet) == 0;
    });
    QVERIFY(controller.handlePhysicalButtonInput(1000000, 1005000));
    // The CPU boost fires before the renderer is asked to light the panel.
    QCOMPARE(boosts, 1);
    QVERIFY(boostedBeforeBackend);
    // A press that wakes the display is not a blanking press.
    QCOMPARE(blanked.count(), 0);
    const quint64 wake = native.nextPending(
        FakeMceDisplayAdapter::Kind::DisplaySet, QStringLiteral("on"));
    QVERIFY(wake != 0);
    native.finish(wake, true, QVariant());
    const quint64 wakeReadback = native.nextPending(
        FakeMceDisplayAdapter::Kind::DisplayQuery);
    QVERIFY(wakeReadback != 0);
    native.finish(wakeReadback, true, QStringLiteral("on"));
    QTRY_COMPARE(controller.displayState(), QStringLiteral("on"));
    // A physical wake is not a key-off: lifecycle compat restores stay valid.
    const QString offKey = QStringLiteral("last_physical_off_unix_ms");
    QCOMPARE(controller.state().value(offKey).toDouble(), 0.0);

    const qint64 beforeOff = QDateTime::currentMSecsSinceEpoch();
    QVERIFY(!controller.handlePhysicalButtonInput(2000000, 2005000));
    QCOMPARE(blanked.count(), 1);
    const qint64 afterOff = QDateTime::currentMSecsSinceEpoch();
    const qint64 offMs = static_cast<qint64>(
        controller.state().value(offKey).toDouble());
    QVERIFY(offMs >= beforeOff && offMs <= afterOff);
    QVERIFY(controller.stateJson().contains(
        QStringLiteral("\"last_physical_off_unix_ms\":%1").arg(offMs)));
    quint64 blank = 0;
    QTRY_VERIFY_WITH_TIMEOUT(
        (blank = native.nextPending(
            FakeMceDisplayAdapter::Kind::DisplaySet,
            QStringLiteral("off"))) != 0,
        1000);
    QVERIFY(blank != 0);
    QCOMPARE(boosts, 1);
}

void TestDisplayController::startNativeWithTouchActive()
{
    delete m_display;
    m_mce->m_supportsInputPolicy = false;
    // The synchronous controller would block this thread on a stalled stop.
    delete m_subsystems;
    m_subsystems = new SubsystemController(m_runner, true, this);
    m_display = new DisplayController(
        m_mce, m_subsystems, nullptr, this);
    m_display->start();
    m_mce->finishInitial(QStringLiteral("off"));
    QTRY_COMPARE(m_display->displayState(), QStringLiteral("off"));

    m_display->requestDisplayState(true);
    finishDisplayReadback(QStringLiteral("on"));
    QTRY_COMPARE(m_display->displayState(), QStringLiteral("on"));
    QTRY_VERIFY(m_subsystems->isRequirementsApplied(
        QStringLiteral("display-input"),
        QSet<QString>{QStringLiteral("touch")}));
    QCOMPARE(m_runner->touchState, QStringLiteral("active"));
    QTRY_VERIFY_WITH_TIMEOUT(m_display->m_currentOperationId == 0, 1000);
}

void TestDisplayController::finishBlank()
{
    finishDisplayReadback(QStringLiteral("off"));
    QTRY_VERIFY_WITH_TIMEOUT(!m_display->displayOn(), 1000);
}

void TestDisplayController::physicalButtonForcesBlankAfterTouchGrace()
{
    startNativeWithTouchActive();
    m_display->m_touchQuiesce = [](QString *) { return false; };

    m_runner->holdStop = true;
    QElapsedTimer timer;
    timer.start();
    QVERIFY(!m_display->handlePhysicalButtonInput(
        2000000, 2005000));
    quint64 blank = 0;
    QTRY_VERIFY_WITH_TIMEOUT(
        (blank = m_mce->nextPending(
            FakeMceDisplayAdapter::Kind::DisplaySet,
            QStringLiteral("off"))) != 0,
        2500);
    // The stalled touch stop gets the full grace before the blank.
    QVERIFY(timer.elapsed() >= 1100);
    QVERIFY(timer.elapsed() < 2200);
    QVERIFY(m_runner->touchStops > 0);
    m_runner->holdStop = false;
    m_runner->setTouchInactive();
    m_mce->finish(blank, true, QVariant());
}

void TestDisplayController::physicalOffQuiescesTouchBeforeBlankAndWaitsForStop()
{
    startNativeWithTouchActive();
    int quiesceCalls = 0;
    bool touchRequestedAtQuiesce = true;
    m_display->m_touchQuiesce = [&](QString *) {
        ++quiesceCalls;
        touchRequestedAtQuiesce =
            m_subsystems->hasPendingRequirements(
                QStringLiteral("display-input"));
        return true;
    };

    m_runner->holdStop = true;
    QVERIFY(!m_display->handlePhysicalButtonInput(
        2000000, 2005000));
    // The blank goes out in the key's own call, before any touch job.
    QCOMPARE(quiesceCalls, 1);
    QVERIFY(!touchRequestedAtQuiesce);
    QVERIFY(m_mce->nextPending(
        FakeMceDisplayAdapter::Kind::DisplaySet,
        QStringLiteral("off")) != 0);
    QCOMPARE(m_runner->touchStops, 0);
    QVERIFY(!m_subsystems->hasPendingRequirements(
        QStringLiteral("display-input")));

    finishBlank();
    // The touch stop starts only after the panel is dark and holds the op.
    QTRY_VERIFY_WITH_TIMEOUT(m_runner->touchStops > 0, 1000);
    QVERIFY(m_display->m_currentOperationId != 0);
    QCOMPARE(m_mce->nextPending(
                 FakeMceDisplayAdapter::Kind::DisplaySet,
                 QStringLiteral("on")),
             quint64(0));
    QTest::qWait(300);
    QVERIFY(m_display->m_currentOperationId != 0);
    QCOMPARE(quiesceCalls, 1);

    m_runner->holdStop = false;
    m_runner->setTouchInactive();
    QTRY_VERIFY_WITH_TIMEOUT(m_display->m_currentOperationId == 0, 3000);
    QVERIFY(m_display->touchStateApplied(false));
    QVERIFY(!m_display->displayOn());
}

void TestDisplayController::physicalOffWithoutQuiesceKeepsGraceAndWaitsForStop()
{
    startNativeWithTouchActive();
    int quiesceCalls = 0;
    m_display->m_touchQuiesce = [&](QString *reason) {
        ++quiesceCalls;
        *reason = QStringLiteral("touch-asleep");
        return false;
    };

    m_runner->holdStop = true;
    QElapsedTimer timer;
    timer.start();
    QVERIFY(!m_display->handlePhysicalButtonInput(
        2000000, 2005000));
    QCOMPARE(quiesceCalls, 1);
    QTRY_VERIFY_WITH_TIMEOUT(m_runner->touchStops > 0, 1000);
    QVERIFY(timer.elapsed() < 1000);
    QCOMPARE(m_mce->nextPending(
                 FakeMceDisplayAdapter::Kind::DisplaySet,
                 QStringLiteral("off")),
             quint64(0));

    QTRY_VERIFY_WITH_TIMEOUT(
        m_mce->nextPending(
            FakeMceDisplayAdapter::Kind::DisplaySet,
            QStringLiteral("off")) != 0,
        2500);
    QVERIFY(timer.elapsed() >= 1100);
    finishBlank();
    // Dark panel, but the op stays until the touch stop is verified.
    QTest::qWait(300);
    QVERIFY(m_display->m_currentOperationId != 0);
    QVERIFY(!m_display->touchStateApplied(false));

    m_runner->holdStop = false;
    m_runner->setTouchInactive();
    QTRY_VERIFY_WITH_TIMEOUT(m_display->m_currentOperationId == 0, 3000);
    QVERIFY(m_display->touchStateApplied(false));
}

void TestDisplayController::physicalOffWithInactiveTouchSkipsQuiesce()
{
    FakeMceDisplayAdapter native;
    native.m_supportsInputPolicy = false;
    DisplayController controller(&native, nullptr);
    int quiesceCalls = 0;
    controller.m_touchQuiesce = [&](QString *) {
        ++quiesceCalls;
        return true;
    };
    controller.start();
    native.finishInitial(QStringLiteral("on"));
    QTRY_COMPARE(controller.displayState(), QStringLiteral("on"));

    QVERIFY(!controller.handlePhysicalButtonInput(1000000, 1005000));
    QVERIFY(native.nextPending(
        FakeMceDisplayAdapter::Kind::DisplaySet,
        QStringLiteral("off")) != 0);
    QCOMPARE(quiesceCalls, 0);
}

void TestDisplayController::requestedAndInactivityOffGoDarkBeforeTouchStop_data()
{
    QTest::addColumn<bool>("inactivity");
    QTest::newRow("requested") << false;
    QTest::newRow("inactivity") << true;
}

void TestDisplayController::requestedAndInactivityOffGoDarkBeforeTouchStop()
{
    QFETCH(bool, inactivity);
    startNativeWithTouchActive();
    m_display->m_touchQuiesce = [](QString *) { return true; };
    m_runner->holdStop = true;

    if (inactivity) {
        m_display->m_nativeInactivityTimer.stop();
        m_display->onNativeInactivityTimeout();
    } else {
        m_display->requestDisplayState(false);
    }
    QTRY_VERIFY_WITH_TIMEOUT(
        m_mce->nextPending(
            FakeMceDisplayAdapter::Kind::DisplaySet,
            QStringLiteral("off")) != 0,
        1000);
    QCOMPARE(m_runner->touchStops, 0);

    // Easy-wake is already cleared: a late touch must not keep the panel on.
    m_display->noteUserInteraction();
    finishBlank();
    QTRY_VERIFY_WITH_TIMEOUT(m_runner->touchStops > 0, 1000);
    QVERIFY(m_display->m_currentOperationId != 0);
    QVERIFY(m_display->state()
                .value(QStringLiteral("fault")).toString().isEmpty());

    m_runner->holdStop = false;
    m_runner->setTouchInactive();
    QTRY_VERIFY_WITH_TIMEOUT(m_display->m_currentOperationId == 0, 3000);
    QVERIFY(m_display->touchStateApplied(false));
    QVERIFY(!m_display->displayOn());
}

void TestDisplayController::offDuringTouchStartGoesDarkOnceTouchIsUp_data()
{
    QTest::addColumn<bool>("button");
    QTest::newRow("requested") << false;
    QTest::newRow("button") << true;
}

void TestDisplayController::offDuringTouchStartGoesDarkOnceTouchIsUp()
{
    QFETCH(bool, button);
    delete m_display;
    m_mce->m_supportsInputPolicy = false;
    delete m_subsystems;
    m_subsystems = new SubsystemController(m_runner, true, this);
    m_display = new DisplayController(
        m_mce, m_subsystems, nullptr, this);
    m_display->m_touchQuiesce = [](QString *) { return true; };
    finishInitial(QStringLiteral("off"));

    m_runner->holdStart = true;
    m_display->requestDisplayState(true);
    finishDisplayReadback(QStringLiteral("on"));
    QTRY_VERIFY_WITH_TIMEOUT(m_runner->touchStarts > 0, 1000);
    QTRY_VERIFY_WITH_TIMEOUT(m_display->m_currentOperationId == 0, 1000);
    QVERIFY(m_subsystems->isTransitioning());

    m_runner->holdStop = true;
    QSignalSpy waiting(m_display, &DisplayController::displayOffWaiting);
    if (button)
        m_display->handlePhysicalButtonInput(2000000, 2005000);
    else
        m_display->requestDisplayState(false);
    QTest::qWait(200);
    QCOMPARE(m_mce->nextPending(
                 FakeMceDisplayAdapter::Kind::DisplaySet,
                 QStringLiteral("off")),
             quint64(0));
    QCOMPARE(waiting.count(), 1);

    m_runner->setTouchActive();
    QTRY_VERIFY_WITH_TIMEOUT(
        m_mce->nextPending(
            FakeMceDisplayAdapter::Kind::DisplaySet,
            QStringLiteral("off")) != 0,
        900);
    QCOMPARE(m_runner->touchStops, 0);
    finishBlank();
    QTRY_VERIFY_WITH_TIMEOUT(m_runner->touchStops > 0, 1000);
    m_runner->holdStop = false;
    m_runner->setTouchInactive();
    QTRY_VERIFY_WITH_TIMEOUT(m_display->m_currentOperationId == 0, 3000);
    QVERIFY(m_display->touchStateApplied(false));
}

void TestDisplayController::wakeDuringTouchStopRestoresTouch()
{
    startNativeWithTouchActive();
    m_display->m_touchQuiesce = [](QString *) { return true; };

    m_runner->holdStop = true;
    QVERIFY(!m_display->handlePhysicalButtonInput(
        2000000, 2005000));
    finishBlank();
    QTRY_VERIFY_WITH_TIMEOUT(
        m_subsystems->isStopping(QStringLiteral("touch")), 1000);
    QVERIFY(m_display->m_currentOperationId != 0);

    // The wake takes over the waiting blank at once, not after the stop.
    QVERIFY(m_display->handlePhysicalButtonInput(3000000, 3005000));
    QVERIFY(m_mce->nextPending(
        FakeMceDisplayAdapter::Kind::DisplaySet,
        QStringLiteral("on")) != 0);
    finishDisplayReadback(QStringLiteral("on"));
    QTRY_COMPARE(m_display->displayState(), QStringLiteral("on"));

    m_runner->holdStop = false;
    m_runner->setTouchInactive();
    QTRY_VERIFY_WITH_TIMEOUT(m_runner->touchStarts > 0, 3000);
    QTRY_VERIFY_WITH_TIMEOUT(m_display->touchStateApplied(true), 3000);
    QCOMPARE(m_runner->touchState, QStringLiteral("active"));
    QVERIFY(m_display->displayOn());
}

void TestDisplayController::wakeBeforeTouchStopStartsWaitsForStop()
{
    startNativeWithTouchActive();
    m_display->m_touchQuiesce = [](QString *) { return true; };

    m_runner->holdStop = true;
    QVERIFY(!m_display->handlePhysicalButtonInput(
        2000000, 2005000));
    quint64 blank = 0;
    QVERIFY((blank = m_mce->nextPending(
        FakeMceDisplayAdapter::Kind::DisplaySet,
        QStringLiteral("off"))) != 0);
    m_mce->finish(blank, true, QVariant());
    quint64 readback = 0;
    QTRY_VERIFY_WITH_TIMEOUT(
        (readback = m_mce->nextPending(
            FakeMceDisplayAdapter::Kind::DisplayQuery)) != 0, 1000);
    // The panel turns dark and the stop is requested in this call; the wake
    // lands before that job starts, so the new touch requirement would match
    // the stale state and leave easy-wake cleared.
    m_mce->finish(readback, true, QStringLiteral("off"));
    QVERIFY(!m_subsystems->isStopping(QStringLiteral("touch")));
    QVERIFY(m_display->handlePhysicalButtonInput(3000000, 3005000));
    QCOMPARE(m_mce->nextPending(
                 FakeMceDisplayAdapter::Kind::DisplaySet,
                 QStringLiteral("on")),
             quint64(0));

    // Once the stop job runs, the wake takes over and touch is restored.
    QTRY_VERIFY_WITH_TIMEOUT(
        m_mce->nextPending(
            FakeMceDisplayAdapter::Kind::DisplaySet,
            QStringLiteral("on")) != 0,
        2000);
    QTRY_VERIFY_WITH_TIMEOUT(m_runner->touchStops > 0, 1000);
    finishDisplayReadback(QStringLiteral("on"));
    m_runner->holdStop = false;
    m_runner->setTouchInactive();
    QTRY_VERIFY_WITH_TIMEOUT(m_runner->touchStarts > 0, 3000);
    QTRY_VERIFY_WITH_TIMEOUT(m_display->touchStateApplied(true), 3000);
    QCOMPARE(m_runner->touchState, QStringLiteral("active"));
}

void TestDisplayController::touchQuiesceClearsEasyWakeOnlyWhenSafe()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString root = dir.path();
    const QString device = root + QStringLiteral("/0-0024");
    QVERIFY(QDir().mkpath(device));
    const auto put = [](const QString &path, const QByteArray &data) {
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QCOMPARE(file.write(data), qint64(data.size()));
    };
    const auto read = [](const QString &path) {
        QFile file(path);
        file.open(QIODevice::ReadOnly);
        return QString::fromUtf8(file.readAll()).trimmed();
    };
    put(device + QStringLiteral("/uevent"),
        "DRIVER=cyttsp5_i2c_adapter\nOF_NAME=touch\n");
    put(device + QStringLiteral("/easy_wakeup_gesture"), "0x01\n");
    put(device + QStringLiteral("/sleep_status"), "on\n");
    put(device + QStringLiteral("/easy_wakeup_enable"), "1\n");
    const QString enable = device + QStringLiteral("/easy_wakeup_enable");
    QString reason;

    // A tree outside /sys/devices is only accepted for tests.
    QVERIFY(!TouchQuiesce::disableEasyWake(root, true, &reason));
    QCOMPARE(reason, QStringLiteral("touch-node-outside-allowlist"));
    QCOMPARE(read(enable), QStringLiteral("1"));

    // The controller drops the write once it sleeps.
    put(device + QStringLiteral("/sleep_status"), "off\n");
    QVERIFY(!TouchQuiesce::disableEasyWake(root, false, &reason));
    QCOMPARE(reason, QStringLiteral("touch-asleep"));
    QCOMPARE(read(enable), QStringLiteral("1"));
    put(device + QStringLiteral("/sleep_status"), "on\n");

    put(device + QStringLiteral("/easy_wakeup_gesture"), "0x02\n");
    QVERIFY(!TouchQuiesce::disableEasyWake(root, false, &reason));
    QCOMPARE(reason, QStringLiteral("touch-easy-wake-gesture-not-one"));
    put(device + QStringLiteral("/easy_wakeup_gesture"), "0x01\n");

    put(device + QStringLiteral("/uevent"), "DRIVER=other\n");
    QVERIFY(!TouchQuiesce::disableEasyWake(root, false, &reason));
    QCOMPARE(reason, QStringLiteral("touch-driver-uevent-mismatch"));
    put(device + QStringLiteral("/uevent"),
        "DRIVER=cyttsp5_i2c_adapter\n");

    QVERIFY(TouchQuiesce::disableEasyWake(root, false, &reason));
    QCOMPARE(read(enable), QStringLiteral("0"));

    // Already clear stays a success even while the panel sleeps.
    put(device + QStringLiteral("/sleep_status"), "off\n");
    QVERIFY(TouchQuiesce::disableEasyWake(root, false, &reason));

    const QString second = root + QStringLiteral("/0-0025");
    QVERIFY(QDir().mkpath(second));
    put(second + QStringLiteral("/easy_wakeup_enable"), "1\n");
    QVERIFY(!TouchQuiesce::disableEasyWake(root, false, &reason));
    QCOMPARE(reason, QStringLiteral("touch-node-ambiguous"));

    // No touch driver on the host: the default seam fails harmlessly.
    QVERIFY(!TouchQuiesce::disableEasyWake(
        dir.path() + QStringLiteral("/missing"), false, &reason));
    QCOMPARE(reason, QStringLiteral("touch-driver-missing"));
}

void TestDisplayController::lowPowerDisplayCapabilitiesDefaultToFalse()
{
    DisplayController noBackend(nullptr, nullptr);
    const QJsonObject missing =
        noBackend.diagnostics()
            .value(QStringLiteral("low_power_display_capabilities"))
            .toObject();
    QVERIFY(!missing.value(QStringLiteral("known")).toBool());
    QVERIFY(!missing.value(QStringLiteral("plane_exists")).toBool());
    QCOMPARE(missing.value(QStringLiteral("fault")).toString(),
             QStringLiteral("display_backend_unavailable"));

    const QJsonObject unknown =
        m_display->diagnostics()
            .value(QStringLiteral("low_power_display_capabilities"))
            .toObject();
    QVERIFY(!unknown.value(QStringLiteral("known")).toBool());
    QVERIFY(!unknown.value(QStringLiteral("plane_exists")).toBool());
    QVERIFY(!unknown.value(QStringLiteral("retained")).toBool());
    QVERIFY(!unknown.value(QStringLiteral("static_content")).toBool());
    QVERIFY(!unknown.value(QStringLiteral("privacy_marking")).toBool());
    QVERIFY(!unknown.value(QStringLiteral("staleness_tracking")).toBool());
    QVERIFY(!unknown.value(QStringLiteral("atomic_switch")).toBool());

    m_mce->m_lowPowerDisplayCapabilities.known = true;
    m_mce->m_lowPowerDisplayCapabilities.planeExists = true;
    m_mce->m_lowPowerDisplayCapabilities.retained = true;
    m_mce->m_lowPowerDisplayCapabilities.staticContent = true;
    m_mce->m_lowPowerDisplayCapabilities.privacyMarking = true;
    m_mce->m_lowPowerDisplayCapabilities.stalenessTracking = true;
    m_mce->m_lowPowerDisplayCapabilities.atomicSwitch = true;
    const QJsonObject qualified =
        m_display->diagnostics()
            .value(QStringLiteral("low_power_display_capabilities"))
            .toObject();
    QVERIFY(qualified.value(QStringLiteral("known")).toBool());
    QVERIFY(qualified.value(QStringLiteral("plane_exists")).toBool());
    QVERIFY(qualified.value(QStringLiteral("retained")).toBool());
    QVERIFY(qualified.value(QStringLiteral("static_content")).toBool());
    QVERIFY(qualified.value(QStringLiteral("privacy_marking")).toBool());
    QVERIFY(qualified.value(QStringLiteral("staleness_tracking")).toBool());
    QVERIFY(qualified.value(QStringLiteral("atomic_switch")).toBool());
}

void TestDisplayController::inactivityTimeoutDefaultsTo7000Ms()
{
    QCOMPARE(m_display->inactivityTimeoutMs(), 7000);
    const QList<int> choices = DisplayController::inactivityTimeoutChoicesMs();
    QCOMPARE(choices,
             QList<int>({5000, 7000, 15000, 30000, 60000, 120000, 300000}));
}

void TestDisplayController::inactivityTimeoutRejectsUnlistedValues()
{
    QVERIFY(!m_display->setInactivityTimeoutMs(6999));
    QCOMPARE(m_display->inactivityTimeoutMs(), 7000);
    QVERIFY(m_display->setInactivityTimeoutMs(30000));
    QCOMPARE(m_display->inactivityTimeoutMs(), 30000);
}

void TestDisplayController::inactivityTimeoutChangeAffectsArmedTimer()
{
    m_mce->m_supportsInputPolicy = false;
    QVERIFY(m_display->setInactivityTimeoutMs(5000));
    finishInitial(QStringLiteral("off"));
    m_display->requestDisplayState(true);
    finishDisplayReadback(QStringLiteral("on"));
    QTRY_COMPARE_WITH_TIMEOUT(m_runner->touchStarts, 1, 1000);
    // With the native timeout lowered to 5 s the panel should blank well
    // before the old 7 s default would have fired.
    QTest::qWait(5600);
    QTRY_COMPARE_WITH_TIMEOUT(m_runner->touchStops, 1, 1000);
}

void TestDisplayController::inactivityTimeoutPersistsAcrossInstances()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("display-timeout.conf"));

    DisplayController first(m_mce, m_subsystems, nullptr, this);
    first.setInactivityTimeoutStatePath(path);
    QCOMPARE(first.inactivityTimeoutMs(), 7000);
    QVERIFY(first.setInactivityTimeoutMs(15000));

    DisplayController second(m_mce, m_subsystems, nullptr, this);
    second.setInactivityTimeoutStatePath(path);
    QCOMPARE(second.inactivityTimeoutMs(), 15000);
}

void TestDisplayController::initialStateWaitsForMceAndExactReadback()
{
    m_display->start();
    QCOMPARE(
        m_display->state()
            .value(QStringLiteral("state_status")).toString(),
        QStringLiteral("unknown"));
    QCOMPARE(m_mce->pendingIds().size(), 5);
    m_mce->finishInitial(QStringLiteral("on"));
    QTRY_COMPARE_WITH_TIMEOUT(
        m_display->state()
            .value(QStringLiteral("state_status")).toString(),
        QStringLiteral("applied"), 1000);
    QCOMPARE(m_display->displayState(), QStringLiteral("on"));
    const QJsonObject touch =
        m_display->state()
            .value(QStringLiteral("touch_diagnostics")).toObject();
    QVERIFY(!touch.value(
        QStringLiteral("hardware_reason")).toString().isEmpty());
    QCOMPARE(touch.value(
        QStringLiteral("sleep_status")).toString(),
        QStringLiteral("on"));
    QCOMPARE(touch.value(
        QStringLiteral("easy_wake_gesture")).toString(),
        QStringLiteral("0x01"));
}

void TestDisplayController::
lateMceOwnerAndServiceRestartInvalidateCallbacks()
{
    m_mce->setAvailable(false);
    m_display->start();
    QCOMPARE(m_mce->pendingIds().size(), 0);

    m_mce->setAvailable(true);
    const QList<quint64> oldRequests = m_mce->pendingIds();
    QCOMPARE(oldRequests.size(), 5);
    m_mce->setAvailable(false);
    m_mce->setAvailable(true);
    const QList<quint64> newRequests = m_mce->pendingIds();
    QVERIFY(!newRequests.isEmpty());
    QVERIFY(newRequests.last() > oldRequests.last());

    for (quint64 id : oldRequests)
        m_mce->finish(id, true, QVariant());
    QVERIFY(!m_display->state()
                .value(QStringLiteral("display"))
                .toObject()
                .value(QStringLiteral("known")).toBool());
    QCOMPARE(m_display->state()
                 .value(QStringLiteral("state_status")).toString(),
             QStringLiteral("unknown"));
    m_mce->finishInitial(QStringLiteral("on"));
    QTRY_COMPARE_WITH_TIMEOUT(
        m_display->state()
            .value(QStringLiteral("state_status")).toString(),
        QStringLiteral("applied"), 1000);
}

void TestDisplayController::policyReadbackMismatchIsFaulted()
{
    finishInitial();
    QSignalSpy finished(
        m_display, &DisplayController::operationFinished);
    QJsonObject policy;
    policy[QStringLiteral("aod_enabled")] = true;
    const quint64 operation =
        m_display->setPolicy(policy);
    quint64 setId = 0;
    QTRY_VERIFY_WITH_TIMEOUT(
        (setId = m_mce->nextPending(
             FakeMceDisplayAdapter::Kind::ConfigSet)) != 0,
        1000);
    m_mce->finish(setId, true, true);
    quint64 getId = 0;
    QTRY_VERIFY_WITH_TIMEOUT(
        (getId = m_mce->nextPending(
             FakeMceDisplayAdapter::Kind::ConfigGet)) != 0,
        1000);
    m_mce->finish(getId, true, false);
    QTRY_VERIFY_WITH_TIMEOUT(
        finished.count() > 0, 1000);
    const QJsonObject result = resultFor(finished, operation);
    QCOMPARE(result.value(QStringLiteral("outcome")).toString(),
             QStringLiteral("unknown"));
    QVERIFY(result.value(QStringLiteral("retryable")).toBool());
    QCOMPARE(m_display->state()
                 .value(QStringLiteral("state_status")).toString(),
             QStringLiteral("fault"));
    QVERIFY(!m_display->state()
                .value(QStringLiteral("aod_enabled")).toBool());
}

void TestDisplayController::pendingForegroundRequestProtectsTheWakeUntilItsDeadline()
{
    QSignalSpy changes(m_display, &DisplayController::stateChanged);
    const auto reportedDemand = [&] {
        return changes.last().at(0).toJsonObject()
            .value(QStringLiteral("interactive_display_demand")).toBool();
    };

    const quint64 blank = m_display->requestDisplayState(false);
    QVERIFY(!changes.isEmpty());
    QVERIFY(!reportedDemand());
    m_display->onOperationDeadline(blank);

    const quint64 acquire = m_display->acquireInputLease(
        QStringLiteral("shell"), QStringLiteral("settings"), 60000);
    QVERIFY(reportedDemand());
    QCOMPARE(changes.last().at(0).toJsonObject()
                 .value(QStringLiteral("lease_count")).toInt(), 0);
    m_display->onOperationDeadline(acquire);
    QVERIFY(!reportedDemand());

    const quint64 unblank = m_display->requestDisplayState(true);
    QVERIFY(reportedDemand());
    m_display->onOperationDeadline(unblank);
    QVERIFY(!reportedDemand());
}

void TestDisplayController::pendingPanelTransitionObservesWithoutRepeatingTheWrite()
{
    using Kind = FakeMceDisplayAdapter::Kind;
    finishInitial();
    QSignalSpy finished(m_display, &DisplayController::operationFinished);
    const auto blank = m_display->requestDisplayState(false);
    finishDisplayReadback(QStringLiteral("on"));
    QVERIFY(resultFor(finished, blank).isEmpty());
    QCOMPARE(m_mce->nextPending(Kind::DisplaySet), quint64(0));

    quint64 retry = 0;
    QTRY_VERIFY_WITH_TIMEOUT((retry = m_mce->nextPending(Kind::DisplayQuery)) != 0, 1000);
    m_mce->finish(retry, true, QStringLiteral("on"));
    QVERIFY(resultFor(finished, blank).isEmpty());
    QCOMPARE(m_mce->nextPending(Kind::DisplaySet), quint64(0));

    emit m_mce->displayStateChanged(QStringLiteral("off"));
    QTRY_COMPARE(resultFor(finished, blank).value(QStringLiteral("outcome")).toString(),
                 QStringLiteral("applied"));
    QTest::qWait(550);
    QCOMPARE(m_mce->nextPending(Kind::DisplayQuery), quint64(0));
    QCOMPARE(m_mce->nextPending(Kind::DisplaySet), quint64(0));
}

void TestDisplayController::
inputLeasesAreRefcountedAndPreblankSerialized()
{
    finishInitial();
    QSignalSpy finished(
        m_display, &DisplayController::operationFinished);
    const quint64 first =
        m_display->acquireInputLease(
            QStringLiteral("shell"), QStringLiteral("settings"),
            60000);
    finishSetReadback(
        QStringLiteral("blank"), 3);
    QTRY_COMPARE(m_runner->touchStarts, 1);
    QTRY_VERIFY_WITH_TIMEOUT(
        resultFor(finished, first)
            .value(QStringLiteral("outcome")).toString() ==
                QLatin1String("applied"),
        1000);
    const QString firstId =
        resultFor(finished, first)
            .value(QStringLiteral("lease_id")).toString();
    QVERIFY(!firstId.isEmpty());

    const quint64 second =
        m_display->acquireInputLease(
            QStringLiteral("shell"), QStringLiteral("settings"),
            60000);
    QTRY_VERIFY_WITH_TIMEOUT(
        resultFor(finished, second)
            .value(QStringLiteral("outcome")).toString() ==
                QLatin1String("applied"),
        1000);
    const QString secondId =
        resultFor(finished, second)
            .value(QStringLiteral("lease_id")).toString();
    QVERIFY(secondId != firstId);
    QCOMPARE(m_runner->touchStarts, 1);

    const quint64 releaseFirst =
        m_display->releaseInputLease(
            QStringLiteral("shell"), firstId);
    QTRY_VERIFY_WITH_TIMEOUT(
        !resultFor(finished, releaseFirst).isEmpty(), 1000);
    QCOMPARE(m_runner->touchStops, 0);

    const quint64 releaseLast =
        m_display->releaseInputLease(
            QStringLiteral("shell"), secondId);
    QTRY_COMPARE_WITH_TIMEOUT(m_runner->touchStops, 1, 1000);
    finishSetReadback(
        QStringLiteral("blank"), 0);
    QTRY_VERIFY_WITH_TIMEOUT(
        resultFor(finished, releaseLast)
            .value(QStringLiteral("outcome")).toString() ==
                QLatin1String("applied"),
        1000);
    QCOMPARE(m_display->state()
                 .value(QStringLiteral("lease_count")).toInt(), 0);
}

void TestDisplayController::weekOffStopsTouchBeforeBlank()
{
    finishInitial();
    QSignalSpy finished(
        m_display, &DisplayController::operationFinished);
    const quint64 acquire =
        m_display->acquireInputLease(
            QStringLiteral("shell"), QStringLiteral("settings"),
            60000);
    finishSetReadback(
        QStringLiteral("blank"), 3);
    QTRY_VERIFY_WITH_TIMEOUT(
        !resultFor(finished, acquire).isEmpty(), 1000);

    SystemConfig week;
    week.always_on_display = false;
    week.tilt_to_wake = false;
    m_display->applyProfilePolicy(
        week, QStringLiteral("week"));
    finishSetReadback(
        QStringLiteral("tilt"), false);
    QTRY_COMPARE_WITH_TIMEOUT(m_runner->touchStops, 1, 1000);
    finishSetReadback(
        QStringLiteral("blank"), 0);
    finishDisplayReadback(QStringLiteral("off"));
    QTRY_VERIFY_WITH_TIMEOUT(
        !m_display->displayOn() &&
        m_display->state()
            .value(QStringLiteral("lease_count")).toInt() == 0 &&
        m_display->state()
            .value(QStringLiteral("state_status")).toString() ==
                QLatin1String("applied"),
        1000);
    QVERIFY(m_runner->touchStops > 0);
    QCOMPARE(m_display->state()
                 .value(QStringLiteral("touch_diagnostics"))
                 .toObject()
                 .value(QStringLiteral("hardware_state")).toString(),
             QStringLiteral("inactive"));
}

void TestDisplayController::nativeWakeAndBlankSerializeTouch()
{
    delete m_display;
    m_mce->m_supportsInputPolicy = false;
    m_display = new DisplayController(
        m_mce, m_subsystems, nullptr, this);
    QSignalSpy finished(
        m_display, &DisplayController::operationFinished);
    finishInitial(QStringLiteral("off"));

    const quint64 wake =
        m_display->requestDisplayState(true);
    QTRY_COMPARE_WITH_TIMEOUT(m_runner->touchStarts, 1, 1000);
    finishDisplayReadback(QStringLiteral("on"));
    QTRY_VERIFY_WITH_TIMEOUT(
        !resultFor(finished, wake).isEmpty(), 1000);
    QCOMPARE(resultFor(finished, wake)
                 .value(QStringLiteral("outcome")).toString(),
             QStringLiteral("applied"));
    QVERIFY(m_display->displayOn());

    const quint64 blank =
        m_display->requestDisplayState(false);
    QTRY_COMPARE_WITH_TIMEOUT(m_runner->touchStops, 1, 1000);
    finishDisplayReadback(QStringLiteral("off"));
    QTRY_VERIFY_WITH_TIMEOUT(
        !resultFor(finished, blank).isEmpty(), 1000);
    QCOMPARE(resultFor(finished, blank)
                 .value(QStringLiteral("outcome")).toString(),
             QStringLiteral("applied"));
    QVERIFY(!m_display->displayOn());
}

void TestDisplayController::nativeWakeCompletesWhileTouchStarts()
{
    delete m_display;
    m_mce->m_supportsInputPolicy = false;
    delete m_subsystems;
    m_subsystems = new SubsystemController(m_runner, true, this);
    m_display = new DisplayController(
        m_mce, m_subsystems, nullptr, this);
    QSignalSpy finished(
        m_display, &DisplayController::operationFinished);
    finishInitial(QStringLiteral("off"));

    m_runner->holdStart = true;
    const quint64 wake =
        m_display->requestDisplayState(true);
    finishDisplayReadback(QStringLiteral("on"));

    QTRY_VERIFY_WITH_TIMEOUT(
        !resultFor(finished, wake).isEmpty(), 1000);
    QCOMPARE(resultFor(finished, wake)
                 .value(QStringLiteral("outcome")).toString(),
             QStringLiteral("applied"));
    QVERIFY(m_display->displayOn());
    QTRY_VERIFY_WITH_TIMEOUT(m_runner->touchStarts > 0, 1000);
    QVERIFY(!m_display->touchStateApplied(true));
}

void TestDisplayController::touchStateEventsDoNotExtendNativeInactivity()
{
    delete m_display;
    m_mce->m_supportsInputPolicy = false;
    m_display = new DisplayController(
        m_mce, m_subsystems, nullptr, this);
    finishInitial(QStringLiteral("off"));

    m_display->requestDisplayState(true);
    finishDisplayReadback(QStringLiteral("on"));
    QTRY_COMPARE_WITH_TIMEOUT(m_runner->touchStarts, 1, 1000);
    QTest::qWait(6200);
    m_display->onSubsystemRequirementsApplied(
        QStringLiteral("display-input"));
    QTRY_COMPARE_WITH_TIMEOUT(m_runner->touchStops, 1, 1500);
    finishDisplayReadback(QStringLiteral("off"));
    QTRY_VERIFY_WITH_TIMEOUT(!m_display->displayOn(), 1000);
}

void TestDisplayController::initialNativeOnDoesNotArmInactivity()
{
    delete m_display;
    m_mce->m_supportsInputPolicy = false;
    m_display = new DisplayController(
        m_mce, m_subsystems, nullptr, this);
    m_display->start();
    m_mce->finishInitial(QStringLiteral("on"));
    QTRY_COMPARE(m_display->displayState(), QStringLiteral("on"));
    QVERIFY(!m_display->m_nativeInactivityTimer.isActive());
    QVERIFY(!m_display->diagnostics()
                 .value(QStringLiteral("native_inactivity_timer_active")).toBool());

    m_display->requestDisplayState(true);
    QVERIFY(m_display->m_nativeInactivityTimer.isActive());
    QVERIFY(m_display->diagnostics()
                .value(QStringLiteral("native_inactivity_armed")).toBool());
    QVERIFY(m_display->diagnostics()
                .value(QStringLiteral("native_inactivity_remaining_ms")).toInt() > 0);
}

void TestDisplayController::nativeFailedBlankIsRetriedUntilPanelIsOff()
{
    delete m_display;
    m_mce->m_supportsInputPolicy = false;
    m_display = new DisplayController(
        m_mce, m_subsystems, nullptr, this);
    finishInitial(QStringLiteral("off"));
    m_display->requestDisplayState(true);
    finishDisplayReadback(QStringLiteral("on"));
    QTRY_COMPARE_WITH_TIMEOUT(m_runner->touchStarts, 1, 1000);
    QVERIFY(m_display->displayOn());

    m_display->requestDisplayState(false);
    QTRY_COMPARE_WITH_TIMEOUT(m_runner->touchStops, 1, 1000);
    quint64 setId = 0;
    QTRY_VERIFY_WITH_TIMEOUT(
        (setId = m_mce->nextPending(
             FakeMceDisplayAdapter::Kind::DisplaySet)) != 0, 1000);
    m_mce->finish(setId, false, QVariant(),
                  QStringLiteral("mce-unreachable"));
    QTRY_COMPARE_WITH_TIMEOUT(
        m_display->diagnostics()
            .value(QStringLiteral("blank_failures")).toInt(), 1, 1000);
    QVERIFY(m_display->diagnostics()
                .value(QStringLiteral("blank_owed")).toBool());

    // The failed blank must be retried without any user input.
    QTRY_VERIFY_WITH_TIMEOUT(
        m_display->diagnostics()
            .value(QStringLiteral("blank_reissues")).toInt() >= 1,
        15000);
    quint64 retryId = 0;
    for (int i = 0; i < 160 && retryId == 0; ++i) {
        // Answer the observation queries a faulted controller issues; the
        // panel is still lit because the first blank never reached MCE.
        const quint64 query = m_mce->nextPending(
            FakeMceDisplayAdapter::Kind::DisplayQuery);
        if (query != 0)
            m_mce->finish(query, true, QStringLiteral("on"));
        retryId = m_mce->nextPending(
            FakeMceDisplayAdapter::Kind::DisplaySet);
        if (retryId == 0)
            QTest::qWait(100);
    }
    QVERIFY(retryId != 0);
    QVERIFY(m_display->touchStateApplied(false));
    m_mce->finish(retryId, true, QVariant());
    quint64 queryId = 0;
    QTRY_VERIFY_WITH_TIMEOUT(
        (queryId = m_mce->nextPending(
             FakeMceDisplayAdapter::Kind::DisplayQuery)) != 0, 1000);
    m_mce->finish(queryId, true, QStringLiteral("off"));
    QTRY_VERIFY_WITH_TIMEOUT(!m_display->displayOn(), 1000);
    QVERIFY(!m_display->diagnostics()
                 .value(QStringLiteral("blank_owed")).toBool());
    QVERIFY(!m_display->diagnostics()
                 .value(QStringLiteral("blank_watchdog_active")).toBool());
}

void TestDisplayController::nativeProfileWithHeldLeaseNeedsNoBlankConfig()
{
    delete m_display;
    m_mce->m_supportsInputPolicy = false;
    m_display = new DisplayController(
        m_mce, m_subsystems, nullptr, this);
    finishInitial(QStringLiteral("off"));
    m_display->requestDisplayState(true);
    finishDisplayReadback(QStringLiteral("on"));
    QTRY_COMPARE_WITH_TIMEOUT(m_runner->touchStarts, 1, 1000);

    QSignalSpy finished(m_display, &DisplayController::operationFinished);
    const quint64 acquire = m_display->acquireInputLease(
        QStringLiteral("app"), QStringLiteral("blanking-pause"), 60000);
    QTRY_VERIFY_WITH_TIMEOUT(
        !resultFor(finished, acquire).isEmpty(), 1000);

    SystemConfig balanced;
    balanced.always_on_display = false;
    balanced.tilt_to_wake = false;
    QVERIFY(m_display->applyProfilePolicy(
        balanced, QStringLiteral("balanced")) != 0);
    QTRY_COMPARE_WITH_TIMEOUT(
        m_display->state()
            .value(QStringLiteral("state_status")).toString(),
        QStringLiteral("applied"), 1000);
    QCOMPARE(m_display->state()
                 .value(QStringLiteral("fault")).toString(), QString());
    QCOMPARE(m_mce->nextPending(
                 FakeMceDisplayAdapter::Kind::ConfigSet), quint64(0));
}

void TestDisplayController::
    nativeInactivityTimerSurvivesQueuedForeignOperation()
{
    delete m_display;
    m_mce->m_supportsInputPolicy = false;
    m_display = new DisplayController(
        m_mce, m_subsystems, nullptr, this);
    finishInitial(QStringLiteral("off"));
    m_display->requestDisplayState(true);
    finishDisplayReadback(QStringLiteral("on"));
    QTRY_COMPARE_WITH_TIMEOUT(m_runner->touchStarts, 1, 1000);

    DisplayController::Operation foreign;
    foreign.id = 900001;
    foreign.type = DisplayController::OperationType::Reconcile;
    foreign.internal = true;
    m_display->m_operations.insert(foreign.id, foreign);
    m_display->m_operationQueue.append(foreign.id);

    // The single-shot timer must be re-armed, not dropped, when another
    // operation is queued at the moment it fires.
    m_display->m_nativeInactivityTimer.stop();
    m_display->onNativeInactivityTimeout();
    QVERIFY(m_display->m_nativeInactivityTimer.isActive());
    QVERIFY(m_display->diagnostics()
                .value(QStringLiteral("native_inactivity_armed")).toBool());
    QVERIFY(m_display->displayOn());

    // The foreign operation finishes; the re-armed timer must now blank.
    m_display->m_operationQueue.removeAll(foreign.id);
    m_display->m_operations.remove(foreign.id);

    QTRY_COMPARE_WITH_TIMEOUT(m_runner->touchStops, 1, 5000);
    quint64 setId = 0;
    QTRY_VERIFY_WITH_TIMEOUT(
        (setId = m_mce->nextPending(
             FakeMceDisplayAdapter::Kind::DisplaySet)) != 0, 3000);
    m_mce->finish(setId, true, QVariant());
    quint64 queryId = 0;
    QTRY_VERIFY_WITH_TIMEOUT(
        (queryId = m_mce->nextPending(
             FakeMceDisplayAdapter::Kind::DisplayQuery)) != 0, 1000);
    m_mce->finish(queryId, true, QStringLiteral("off"));
    QTRY_VERIFY_WITH_TIMEOUT(!m_display->displayOn(), 1000);
}

void TestDisplayController::blankWatchdogDoesNotBlankNeverArmedDisplay()
{
    delete m_display;
    m_mce->m_supportsInputPolicy = false;
    m_display = new DisplayController(
        m_mce, m_subsystems, nullptr, this);
    m_display->start();
    m_mce->finishInitial(QStringLiteral("on"));
    QTRY_COMPARE(m_display->displayState(), QStringLiteral("on"));

    // A panel found on at boot was never asked to blank; the watchdog
    // must observe it without taking ownership of it.
    QTest::qWait(3600);
    QCOMPARE(m_display->diagnostics()
                 .value(QStringLiteral("blank_reissues")).toInt(), 0);
    QVERIFY(!m_display->diagnostics()
                 .value(QStringLiteral("blank_owed")).toBool());
    QCOMPARE(m_mce->nextPending(
                 FakeMceDisplayAdapter::Kind::DisplaySet), quint64(0));
    QCOMPARE(m_runner->touchStops, 0);
    QVERIFY(m_display->displayOn());
}

void TestDisplayController::userInteractionExtendsArmedInactivity()
{
    delete m_display;
    m_mce->m_supportsInputPolicy = false;
    m_display = new DisplayController(
        m_mce, m_subsystems, nullptr, this);
    finishInitial(QStringLiteral("off"));
    m_display->requestDisplayState(true);
    finishDisplayReadback(QStringLiteral("on"));
    QTRY_COMPARE_WITH_TIMEOUT(
        m_runner->touchStarts, 1, 1000);
    QTest::qWait(6200);
    m_display->noteUserInteraction();
    QTest::qWait(1000);
    QVERIFY(m_display->displayOn());
    QCOMPARE(m_runner->touchStops, 0);
}

void TestDisplayController::profileChangeKeepsTheScreenOn()
{
    delete m_display;
    m_mce->m_supportsInputPolicy = false;
    m_display = new DisplayController(
        m_mce, m_subsystems, nullptr, this);
    finishInitial(QStringLiteral("off"));
    m_display->requestDisplayState(true);
    finishDisplayReadback(QStringLiteral("on"));
    QTRY_COMPARE_WITH_TIMEOUT(m_runner->touchStarts, 1, 1000);
    QTRY_VERIFY_WITH_TIMEOUT(m_display->m_operationQueue.isEmpty(), 1000);
    // As after a restart with the panel lit: nothing is timing it yet.
    m_display->m_nativeInactivityArmed = false;
    m_display->m_nativeInactivityTimer.stop();

    SystemConfig week;
    week.always_on_display = false;
    week.tilt_to_wake = false;
    m_display->applyProfilePolicy(week, QStringLiteral("week"));
    QTest::qWait(200);
    QVERIFY(m_display->displayOn());
    QCOMPARE(m_runner->touchStops, 0);
    for (const auto &operation : m_display->m_operations)
        QVERIFY(operation.type != DisplayController::OperationType::Display);
    // It still goes off by itself when nobody touches it.
    QVERIFY(m_display->m_nativeInactivityTimer.isActive());
}

void TestDisplayController::heldTouchContactDefersNativeInactivity()
{
    delete m_display;
    m_mce->m_supportsInputPolicy = false;
    m_display = new DisplayController(
        m_mce, m_subsystems, nullptr, this);
    finishInitial(QStringLiteral("off"));
    m_display->requestDisplayState(true);
    finishDisplayReadback(QStringLiteral("on"));
    QTRY_COMPARE_WITH_TIMEOUT(m_runner->touchStarts, 1, 1000);

    // Press-and-hold (e.g. opening the watch face chooser) sends one
    // contact edge and then no input while the finger rests.
    m_display->noteTouchContact(true);
    m_display->m_nativeInactivityTimer.stop();
    m_display->onNativeInactivityTimeout();
    QVERIFY(m_display->m_nativeInactivityTimer.isActive());
    QVERIFY(m_display->diagnostics()
                .value(QStringLiteral("native_inactivity_armed")).toBool());
    QVERIFY(m_display->displayOn());
    QCOMPARE(m_runner->touchStops, 0);

    // After the lift the normal inactivity blank applies again.
    m_display->noteTouchContact(false);
    m_display->m_nativeInactivityTimer.stop();
    m_display->onNativeInactivityTimeout();
    QTRY_COMPARE_WITH_TIMEOUT(m_runner->touchStops, 1, 1000);
    quint64 setId = 0;
    QTRY_VERIFY_WITH_TIMEOUT(
        (setId = m_mce->nextPending(
             FakeMceDisplayAdapter::Kind::DisplaySet)) != 0, 3000);
    m_mce->finish(setId, true, QVariant());
    quint64 queryId = 0;
    QTRY_VERIFY_WITH_TIMEOUT(
        (queryId = m_mce->nextPending(
             FakeMceDisplayAdapter::Kind::DisplayQuery)) != 0, 1000);
    m_mce->finish(queryId, true, QStringLiteral("off"));
    QTRY_VERIFY_WITH_TIMEOUT(!m_display->displayOn(), 1000);
}

void TestDisplayController::heldTouchContactIsBounded()
{
    delete m_display;
    m_mce->m_supportsInputPolicy = false;
    m_display = new DisplayController(
        m_mce, m_subsystems, nullptr, this);
    finishInitial(QStringLiteral("off"));
    m_display->requestDisplayState(true);
    finishDisplayReadback(QStringLiteral("on"));
    QTRY_COMPARE_WITH_TIMEOUT(m_runner->touchStarts, 1, 1000);

    // A contact held for 15 s only earns the rest of the 20 s bound.
    m_display->noteTouchContact(true);
    m_display->m_touchContactSinceNs =
        monotonicNanoseconds() - 15000LL * 1000000LL;
    m_display->m_nativeInactivityTimer.stop();
    m_display->onNativeInactivityTimeout();
    QVERIFY(m_display->m_nativeInactivityTimer.isActive());
    QVERIFY(m_display->m_nativeInactivityTimer.interval() <= 5000);
    QVERIFY(m_display->displayOn());

    // A stuck contact cannot keep the panel lit past the bound.
    m_display->m_touchContactSinceNs =
        monotonicNanoseconds() - 21000LL * 1000000LL;
    m_display->m_nativeInactivityTimer.stop();
    m_display->onNativeInactivityTimeout();
    QTRY_COMPARE_WITH_TIMEOUT(m_runner->touchStops, 1, 1000);
    QVERIFY(!m_display->diagnostics()
                 .value(QStringLiteral("touch_contact_down")).toBool());
}

void TestDisplayController::touchBeforeBlankStartsCancelsIt()
{
    delete m_display;
    m_mce->m_supportsInputPolicy = false;
    m_display = new DisplayController(
        m_mce, m_subsystems, nullptr, this);
    finishInitial(QStringLiteral("off"));
    m_display->requestDisplayState(true);
    finishDisplayReadback(QStringLiteral("on"));
    QTRY_COMPARE_WITH_TIMEOUT(m_runner->touchStarts, 1, 1000);

    m_display->m_nativeInactivityTimer.stop();
    m_display->onNativeInactivityTimeout();
    QVERIFY(!m_display->diagnostics()
                 .value(QStringLiteral("native_inactivity_armed")).toBool());

    // A tap that lands after the timer fired but before the blank began
    // must behave like any other tap.
    m_display->noteTouchContact(true);
    const QJsonObject diagnostics = m_display->diagnostics();
    QVERIFY(diagnostics.value(
        QStringLiteral("native_inactivity_armed")).toBool());
    QVERIFY(!diagnostics.value(QStringLiteral("blank_owed")).toBool());
    QCOMPARE(diagnostics.value(QStringLiteral("blank_cancels")).toInt(), 1);
    QVERIFY(m_display->m_nativeInactivityTimer.isActive());

    QTest::qWait(500);
    QVERIFY(m_display->displayOn());
    QCOMPARE(m_runner->touchStops, 0);
    QCOMPARE(m_mce->nextPending(
                 FakeMceDisplayAdapter::Kind::DisplaySet), quint64(0));

    // The re-armed timer still blanks once the user is idle.
    m_display->noteTouchContact(false);
    m_display->m_nativeInactivityTimer.stop();
    m_display->onNativeInactivityTimeout();
    QTRY_COMPARE_WITH_TIMEOUT(m_runner->touchStops, 1, 1000);
}

void TestDisplayController::touchWhileTouchStopsCancelsBlankAndRestoresTouch()
{
    delete m_display;
    m_mce->m_supportsInputPolicy = false;
    m_display = new DisplayController(
        m_mce, m_subsystems, nullptr, this);
    finishInitial(QStringLiteral("off"));
    m_display->requestDisplayState(true);
    finishDisplayReadback(QStringLiteral("on"));
    QTRY_COMPARE_WITH_TIMEOUT(m_runner->touchStarts, 1, 1000);

    // The touch controller is slow to stop, so the blank is still waiting
    // for it when the user touches the screen.
    m_runner->holdStop = true;
    m_display->m_nativeInactivityTimer.stop();
    m_display->onNativeInactivityTimeout();
    QTRY_VERIFY_WITH_TIMEOUT(m_runner->touchStops >= 1, 1000);
    QCOMPARE(m_mce->nextPending(
                 FakeMceDisplayAdapter::Kind::DisplaySet), quint64(0));

    m_display->noteTouchContact(true);
    QCOMPARE(m_display->diagnostics()
                 .value(QStringLiteral("blank_cancels")).toInt(), 1);
    QVERIFY(m_display->diagnostics()
                .value(QStringLiteral("native_inactivity_armed")).toBool());

    // Touch is wanted again: no further stop is attempted and the panel is
    // never asked to turn off.
    QTRY_VERIFY_WITH_TIMEOUT(m_display->touchStateApplied(true), 3000);
    const int stopsAfterCancel = m_runner->touchStops;
    QTest::qWait(1500);
    QCOMPARE(m_runner->touchStops, stopsAfterCancel);
    QVERIFY(m_display->displayOn());
    QCOMPARE(m_mce->nextPending(
                 FakeMceDisplayAdapter::Kind::DisplaySet), quint64(0));
    QVERIFY(m_display->m_nativeInactivityTimer.isActive());
}

void TestDisplayController::touchAfterPanelRequestDoesNotCancelBlank()
{
    delete m_display;
    m_mce->m_supportsInputPolicy = false;
    m_display = new DisplayController(
        m_mce, m_subsystems, nullptr, this);
    finishInitial(QStringLiteral("off"));
    m_display->requestDisplayState(true);
    finishDisplayReadback(QStringLiteral("on"));
    QTRY_COMPARE_WITH_TIMEOUT(m_runner->touchStarts, 1, 1000);

    m_display->m_nativeInactivityTimer.stop();
    m_display->onNativeInactivityTimeout();
    QTRY_COMPARE_WITH_TIMEOUT(m_runner->touchStops, 1, 1000);
    quint64 setId = 0;
    QTRY_VERIFY_WITH_TIMEOUT(
        (setId = m_mce->nextPending(
             FakeMceDisplayAdapter::Kind::DisplaySet)) != 0, 3000);

    // Touch is already off and the panel request is out: too late.
    m_display->noteUserInteraction();
    QCOMPARE(m_display->diagnostics()
                 .value(QStringLiteral("blank_cancels")).toInt(), 0);
    m_mce->finish(setId, true, QVariant());
    quint64 queryId = 0;
    QTRY_VERIFY_WITH_TIMEOUT(
        (queryId = m_mce->nextPending(
             FakeMceDisplayAdapter::Kind::DisplayQuery)) != 0, 1000);
    m_mce->finish(queryId, true, QStringLiteral("off"));
    QTRY_VERIFY_WITH_TIMEOUT(!m_display->displayOn(), 1000);
}

void TestDisplayController::touchContactTrackerFollowsSlotsAndOverflow()
{
    PhysicalWakeInput input{-1, true, false};
    const auto feed = [&input](int type, int code, int value) {
        input_event event{};
        event.type = type;
        event.code = code;
        event.value = value;
        return updateTouchContact(input, event);
    };

    // MT protocol B: one finger down in slot 0, then movement only.
    QVERIFY(!feed(EV_ABS, ABS_MT_TRACKING_ID, 7));
    QVERIFY(!feed(EV_ABS, ABS_MT_POSITION_X, 100));
    QVERIFY(feed(EV_SYN, SYN_REPORT, 0));
    QVERIFY(input.contactDown);
    QVERIFY(!feed(EV_ABS, ABS_MT_POSITION_X, 110));
    QVERIFY(!feed(EV_SYN, SYN_REPORT, 0));

    // A second finger arrives and the first lifts: still in contact.
    QVERIFY(!feed(EV_ABS, ABS_MT_SLOT, 1));
    QVERIFY(!feed(EV_ABS, ABS_MT_TRACKING_ID, 8));
    QVERIFY(!feed(EV_SYN, SYN_REPORT, 0));
    QVERIFY(!feed(EV_ABS, ABS_MT_SLOT, 0));
    QVERIFY(!feed(EV_ABS, ABS_MT_TRACKING_ID, -1));
    QVERIFY(!feed(EV_SYN, SYN_REPORT, 0));
    QVERIFY(input.contactDown);

    // The last finger lifts.
    QVERIFY(!feed(EV_ABS, ABS_MT_SLOT, 1));
    QVERIFY(!feed(EV_ABS, ABS_MT_TRACKING_ID, -1));
    QVERIFY(feed(EV_SYN, SYN_REPORT, 0));
    QVERIFY(!input.contactDown);

    // Single-touch devices report BTN_TOUCH.
    QVERIFY(!feed(EV_KEY, BTN_TOUCH, 1));
    QVERIFY(feed(EV_SYN, SYN_REPORT, 0));
    QVERIFY(!feed(EV_KEY, BTN_TOUCH, 0));
    QVERIFY(feed(EV_SYN, SYN_REPORT, 0));

    // A buffer overflow drops the partial frame and falls back to released,
    // so a lost lift can never pin the display on.
    QVERIFY(!feed(EV_ABS, ABS_MT_TRACKING_ID, 9));
    QVERIFY(feed(EV_SYN, SYN_REPORT, 0));
    QVERIFY(!feed(EV_SYN, SYN_DROPPED, 0));
    QVERIFY(!feed(EV_ABS, ABS_MT_TRACKING_ID, 10));
    QVERIFY(feed(EV_SYN, SYN_REPORT, 0));
    QVERIFY(!input.contactDown);
}

void TestDisplayController::expiredLeaseStopsTouchBeforeBlank()
{
    finishInitial();
    QSignalSpy finished(
        m_display, &DisplayController::operationFinished);
    const quint64 acquire =
        m_display->acquireInputLease(
            QStringLiteral("shell"), QStringLiteral("expiry"),
            1000);
    finishSetReadback(
        QStringLiteral("blank"), 3);
    QTRY_VERIFY_WITH_TIMEOUT(
        !resultFor(finished, acquire).isEmpty(), 1000);
    const QString leaseId =
        resultFor(finished, acquire)
            .value(QStringLiteral("lease_id")).toString();
    m_display->m_leases[leaseId].expiresAtMs =
        QDateTime::currentMSecsSinceEpoch() - 1;
    m_display->onLeaseExpiryTimer();
    QTRY_COMPARE_WITH_TIMEOUT(m_runner->touchStops, 1, 1000);
    finishSetReadback(
        QStringLiteral("blank"), 0);
    QTRY_COMPARE_WITH_TIMEOUT(
        m_display->state()
            .value(QStringLiteral("lease_count")).toInt(),
        0, 1000);
    const quint64 renew =
        m_display->renewInputLease(
            QStringLiteral("shell"), leaseId, 60000);
    QTRY_VERIFY_WITH_TIMEOUT(
        resultFor(finished, renew)
            .value(QStringLiteral("outcome")).toString() ==
                QLatin1String("rejected"),
        1000);
}

void TestDisplayController::mceOutageExpiresLeaseLogically()
{
    finishInitial();
    QSignalSpy finished(
        m_display, &DisplayController::operationFinished);
    const quint64 acquire =
        m_display->acquireInputLease(
            QStringLiteral("shell"), QStringLiteral("outage"),
            1000);
    finishSetReadback(
        QStringLiteral("blank"), 3);
    QTRY_VERIFY_WITH_TIMEOUT(
        !resultFor(finished, acquire).isEmpty(), 1000);
    const QString leaseId =
        resultFor(finished, acquire)
            .value(QStringLiteral("lease_id")).toString();
    m_mce->setAvailable(false);
    m_display->m_leases[leaseId].expiresAtMs =
        QDateTime::currentMSecsSinceEpoch() - 1;
    m_display->onLeaseExpiryTimer();
    QCOMPARE(m_display->state()
                 .value(QStringLiteral("lease_count")).toInt(), 0);
    QVERIFY(!m_display->m_leases.contains(leaseId));
}

void TestDisplayController::activeLeaseDriftIsRepaired()
{
    finishInitial();
    QSignalSpy finished(
        m_display, &DisplayController::operationFinished);
    const quint64 acquire =
        m_display->acquireInputLease(
            QStringLiteral("shell"), QStringLiteral("drift"),
            60000);
    finishSetReadback(
        QStringLiteral("blank"), 3);
    QTRY_VERIFY_WITH_TIMEOUT(
        !resultFor(finished, acquire).isEmpty(), 1000);

    emit m_mce->configChanged(
        QStringLiteral(
            "blank"),
        QVariant::fromValue(0));
    QTRY_VERIFY_WITH_TIMEOUT(
        m_display->state()
            .value(QStringLiteral("state_status")).toString() !=
                QLatin1String("applied"),
        1000);
    finishSetReadback(
        QStringLiteral("blank"), 3);
    QTRY_COMPARE_WITH_TIMEOUT(
        m_display->state()
            .value(QStringLiteral("state_status")).toString(),
        QStringLiteral("applied"), 1000);

    emit m_mce->displayStateChanged(QStringLiteral("off"));
    finishDisplayReadback(QStringLiteral("on"));
    QTRY_COMPARE_WITH_TIMEOUT(
        m_display->state()
            .value(QStringLiteral("state_status")).toString(),
        QStringLiteral("applied"), 1000);
    QVERIFY(m_display->displayOn());
    QCOMPARE(m_display->state()
                 .value(QStringLiteral("lease_count")).toInt(), 1);
}

void TestDisplayController::
unrelatedTransitionDoesNotBlockPhysicalTapOff()
{
    finishInitial();
    m_subsystems->m_states.remove(QStringLiteral("touch"));
    m_subsystems->m_transitioning = true;
    emit m_mce->configChanged(
        QStringLiteral(
            "tap"),
        QStringLiteral("unblank"));
    finishSetReadback(
        QStringLiteral("tap"), QString());
    QTRY_COMPARE_WITH_TIMEOUT(
        m_display->state()
            .value(QStringLiteral("state_status")).toString(),
        QStringLiteral("applied"), 1000);
    QVERIFY(!m_display->state()
                 .value(QStringLiteral("tap_enabled")).toBool());
    QCOMPARE(m_runner->touchStarts, 0);
    QCOMPARE(m_runner->touchStops, 0);
}

void TestDisplayController::
invalidMceSignalIsRetriedWithoutSynthesizingState()
{
    finishInitial();
    emit m_mce->displayStateChanged(
        QStringLiteral("invalid-display-state"));
    QCOMPARE(m_display->state()
                 .value(QStringLiteral("state_status")).toString(),
             QStringLiteral("fault"));
    quint64 probeId = 0;
    QTRY_VERIFY_WITH_TIMEOUT(
        (probeId = m_mce->nextPending(
             FakeMceDisplayAdapter::Kind::DisplayQuery)) != 0,
        1500);
    m_mce->finish(probeId, true, QStringLiteral("on"));
    QTRY_COMPARE_WITH_TIMEOUT(
        m_display->state()
            .value(QStringLiteral("state_status")).toString(),
        QStringLiteral("applied"), 1000);
    QCOMPARE(m_display->displayState(),
             QStringLiteral("on"));
}

void TestDisplayController::
displayOffRefreshesTouchSleepObservation()
{
    finishInitial();
    m_runner->touchSleepStatus = QStringLiteral("off");
    emit m_mce->displayStateChanged(QStringLiteral("off"));
    QTRY_COMPARE_WITH_TIMEOUT(
        m_display->state()
            .value(QStringLiteral("touch_diagnostics"))
            .toObject()
            .value(QStringLiteral("sleep_status")).toString(),
        QStringLiteral("off"), 1000);
}

void TestDisplayController::touchDiagnosticsOnlyRefreshEmitsOnce()
{
    finishInitial();
    QSignalSpy changed(
        m_subsystems,
        &SubsystemController::subsystemStateChanged);
    m_runner->touchSleepStatus = QStringLiteral("off");
    m_runner->touchGesture = QStringLiteral("0x02");
    m_subsystems->requestStateRefresh(QStringLiteral("touch"));
    QCOMPARE(changed.count(), 1);
    const SubsystemController::State state =
        m_subsystems->state(QStringLiteral("touch"));
    QCOMPARE(state.touchSleepStatus, QStringLiteral("off"));
    QCOMPARE(state.touchGesture, QStringLiteral("0x02"));
    QTRY_VERIFY_WITH_TIMEOUT(
        m_display->state()
            .value(QStringLiteral("touch_diagnostics"))
            .toObject()
            .value(QStringLiteral("sleep_status")).toString() ==
                QLatin1String("off"),
        1000);

    m_subsystems->requestStateRefresh(QStringLiteral("touch"));
    QCOMPARE(changed.count(), 1);
}

void TestDisplayController::retryableTouchStartFailureIsNotApplied()
{
    finishInitial();
    QSignalSpy finished(
        m_display, &DisplayController::operationFinished);
    m_runner->failStart = true;
    const quint64 operation =
        m_display->acquireInputLease(
            QStringLiteral("shell"), QStringLiteral("settings"),
            60000);
    finishSetReadback(
        QStringLiteral("blank"), 3);
    QTRY_COMPARE_WITH_TIMEOUT(
        m_display->state()
            .value(QStringLiteral("state_status")).toString(),
        QStringLiteral("fault"), 1000);
    m_display->onOperationTimeout();
    QTRY_VERIFY_WITH_TIMEOUT(
        !resultFor(finished, operation).isEmpty(), 1000);
    QCOMPARE(resultFor(finished, operation)
                 .value(QStringLiteral("outcome")).toString(),
             QStringLiteral("unknown"));
    QVERIFY(resultFor(finished, operation)
                .value(QStringLiteral("retryable")).toBool());
}

void TestDisplayController::retryableTouchStopFailureKeepsLease()
{
    finishInitial();
    QSignalSpy finished(
        m_display, &DisplayController::operationFinished);
    const quint64 acquire =
        m_display->acquireInputLease(
            QStringLiteral("shell"), QStringLiteral("settings"),
            60000);
    finishSetReadback(
        QStringLiteral("blank"), 3);
    QTRY_VERIFY_WITH_TIMEOUT(
        !resultFor(finished, acquire).isEmpty(), 1000);
    const QString leaseId =
        resultFor(finished, acquire)
            .value(QStringLiteral("lease_id")).toString();
    m_runner->failStop = true;
    const quint64 release =
        m_display->releaseInputLease(
            QStringLiteral("shell"), leaseId);
    QTRY_COMPARE_WITH_TIMEOUT(
        m_display->state()
            .value(QStringLiteral("state_status")).toString(),
        QStringLiteral("fault"), 1000);
    QCOMPARE(m_display->state()
                 .value(QStringLiteral("lease_count")).toInt(), 1);
    m_display->onOperationTimeout();
    QTRY_VERIFY_WITH_TIMEOUT(
        !resultFor(finished, release).isEmpty(), 1000);
    QCOMPARE(resultFor(finished, release)
                 .value(QStringLiteral("outcome")).toString(),
             QStringLiteral("unknown"));
}

void TestDisplayController::releasingLeaseWaitsForOnAfterUnexpectedBlank()
{
    finishInitial();
    QSignalSpy finished(m_display, &DisplayController::operationFinished);
    const auto owner = QStringLiteral("shell");
    const auto acquire = m_display->acquireInputLease(
        owner, QStringLiteral("settings"), 60000);
    finishSetReadback(QStringLiteral("blank"), 3);
    QTRY_VERIFY(!resultFor(finished, acquire).isEmpty());
    const auto leaseId = resultFor(finished, acquire)
        .value(QStringLiteral("lease_id")).toString();
    QVERIFY(!leaseId.isEmpty());

    const auto release = m_display->releaseInputLease(owner, leaseId);
    emit m_mce->displayStateChanged(QStringLiteral("off"));
    quint64 wake = 0;
    QTRY_VERIFY((wake = m_mce->nextPending(FakeMceDisplayAdapter::Kind::DisplaySet)) != 0);
    QCOMPARE(m_mce->request(wake).key, QStringLiteral("on"));
    QCOMPARE(m_runner->touchStops, 0);
    QVERIFY(resultFor(finished, release).isEmpty());

    finishDisplayReadback(QStringLiteral("on"));
    QTRY_COMPARE(m_runner->touchStops, 1);
    finishSetReadback(QStringLiteral("blank"), 0);
    QTRY_COMPARE(resultFor(finished, release)
                     .value(QStringLiteral("outcome")).toString(),
                 QStringLiteral("applied"));
    QCOMPARE(m_display->state().value(QStringLiteral("lease_count")).toInt(), 0);
    QCOMPARE(m_runner->touchStarts, 1);
}

void TestDisplayController::releasingLeaseAfterPhysicalOffKeepsDisplayDark()
{
    startNativeWithTouchActive();
    m_display->m_touchQuiesce = [](QString *) { return true; };
    QSignalSpy finished(m_display, &DisplayController::operationFinished);
    const auto owner = QStringLiteral("mce-compat::1.1:blank");
    const auto acquire = m_display->acquireInputLease(
        owner, QStringLiteral("blanking-pause"), 60000);
    QTRY_VERIFY_WITH_TIMEOUT(!resultFor(finished, acquire).isEmpty(), 1000);
    const auto leaseId = resultFor(finished, acquire)
        .value(QStringLiteral("lease_id")).toString();
    QVERIFY(!leaseId.isEmpty());

    QVERIFY(!m_display->handlePhysicalButtonInput(2000000, 2005000));
    // The release queues behind the key's blank, as the alarm snooze does.
    const auto release = m_display->releaseInputLease(owner, leaseId);
    finishBlank();
    m_runner->setTouchInactive();
    QTRY_VERIFY_WITH_TIMEOUT(
        !resultFor(finished, release).isEmpty(), 3000);
    QCOMPARE(resultFor(finished, release)
                 .value(QStringLiteral("outcome")).toString(),
             QStringLiteral("applied"));
    QCOMPARE(m_display->state()
                 .value(QStringLiteral("lease_count")).toInt(), 0);
    QCOMPARE(m_mce->nextPending(
                 FakeMceDisplayAdapter::Kind::DisplaySet,
                 QStringLiteral("on")),
             quint64(0));
    QVERIFY(!m_display->displayOn());
}

void TestDisplayController::
publicTimeoutReconcilesLateTouchActivation()
{
    finishInitial();
    QSignalSpy finished(
        m_display, &DisplayController::operationFinished);
    m_subsystems->m_intendedRequirements[
        QStringLiteral("display-input")] =
            QSet<QString>{QStringLiteral("touch")};
    m_subsystems->m_transitioning = true;
    const quint64 acquire =
        m_display->acquireInputLease(
            QStringLiteral("shell"), QStringLiteral("settings"),
            60000);
    finishSetReadback(
        QStringLiteral("blank"), 3);
    QTRY_VERIFY_WITH_TIMEOUT(
        m_display->m_currentOperationId == acquire &&
            m_display->m_operationTimer.isActive(),
        1000);
    m_display->m_operationTimer.start(10);
    QTRY_VERIFY_WITH_TIMEOUT(
        !resultFor(finished, acquire).isEmpty(), 1000);
    const QJsonObject result = resultFor(finished, acquire);
    QCOMPARE(result.value(QStringLiteral("outcome")).toString(),
             QStringLiteral("unknown"));
    QVERIFY(result.value(QStringLiteral("retryable")).toBool());
    QCOMPARE(m_display->state()
                 .value(QStringLiteral("lease_count")).toInt(), 0);

    m_runner->touchState = QStringLiteral("active");
    m_runner->touchReason = QStringLiteral("easy-wake-ready");
    m_runner->touchHardwareState = QStringLiteral("active");
    m_runner->touchHardwareReason =
        QStringLiteral("easy-wake-enabled");
    SubsystemController::State late;
    late.value = m_runner->touchState;
    late.reason = m_runner->touchReason;
    late.hardwareValue = m_runner->touchHardwareState;
    late.hardwareReason = m_runner->touchHardwareReason;
    late.verifiedAtMs = QDateTime::currentMSecsSinceEpoch();
    m_subsystems->m_states[QStringLiteral("touch")] = late;
    m_subsystems->m_intendedRequirements[
        QStringLiteral("display-input")] =
            QSet<QString>{QStringLiteral("touch")};
    m_subsystems->m_appliedRequirements[
        QStringLiteral("display-input")] =
            QSet<QString>{QStringLiteral("touch")};
    m_subsystems->m_transitioning = false;
    m_display->onSubsystemStateChanged(
        QStringLiteral("touch"), late.value, late.reason);
    QTRY_COMPARE_WITH_TIMEOUT(m_runner->touchStops, 1, 3000);
    QVERIFY(!m_subsystems->isActive(QStringLiteral("touch")));
    QCOMPARE(m_display->state()
                 .value(QStringLiteral("lease_count")).toInt(), 0);
}

void TestDisplayController::
queuedPublicOperationHonorsOwnDeadline()
{
    finishInitial();
    DisplayController::Operation blocked;
    blocked.type = DisplayController::OperationType::Policy;
    blocked.internal = true;
    blocked.policy.hasTilt = true;
    blocked.policy.tiltEnabled = false;
    const quint64 internal =
        m_display->enqueueOperation(blocked);
    QTRY_COMPARE_WITH_TIMEOUT(
        m_display->m_currentOperationId, internal, 1000);

    QSignalSpy finished(
        m_display, &DisplayController::operationFinished);
    const quint64 acquire =
        m_display->acquireInputLease(
            QStringLiteral("shell"), QStringLiteral("queued"),
            60000);
    QVERIFY(acquire != internal);
    m_display->onOperationDeadline(acquire);
    const QJsonObject result = resultFor(finished, acquire);
    QCOMPARE(result.value(QStringLiteral("outcome")).toString(),
             QStringLiteral("unknown"));
    QVERIFY(result.value(QStringLiteral("retryable")).toBool());
    QCOMPARE(m_display->state()
                 .value(QStringLiteral("lease_count")).toInt(), 0);
    QCOMPARE(m_display->m_currentOperationId, internal);
}

void TestDisplayController::aodLpmReadbackCompletesBlankRequest()
{
    finishInitial();
    QSignalSpy finished(
        m_display, &DisplayController::operationFinished);
    QJsonObject policy;
    policy[QStringLiteral("aod_enabled")] = true;
    const quint64 policyOperation =
        m_display->setPolicy(policy);
    finishSetReadback(
        QStringLiteral("aod"), true);
    QTRY_VERIFY_WITH_TIMEOUT(
        resultFor(finished, policyOperation)
            .value(QStringLiteral("outcome")).toString() ==
                QLatin1String("applied"),
        1000);

    const quint64 displayOperation =
        m_display->requestDisplayState(false);
    finishDisplayReadback(QStringLiteral("lpm"));
    QTRY_VERIFY_WITH_TIMEOUT(
        resultFor(finished, displayOperation)
            .value(QStringLiteral("outcome")).toString() ==
                QLatin1String("applied"),
        1000);
    QCOMPARE(m_display->displayState(),
             QStringLiteral("lpm"));
}

void TestDisplayController::
batteryOnlyChangesPublishNewDisplayState()
{
    delete m_display;
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    BatteryMonitor battery(dir.path());
    m_display = new DisplayController(
        m_mce, m_subsystems, &battery, this);
    finishInitial();
    QSignalSpy changed(
        m_display, &DisplayController::stateChanged);
    const qint64 initialGeneration =
        m_display->state()
            .value(QStringLiteral("generation")).toInt();
    battery.m_level = 42;
    battery.m_charging = false;
    emit battery.levelChanged(42);
    QCOMPARE(changed.count(), 1);
    QCOMPARE(m_display->state()
                 .value(QStringLiteral("battery_level")).toInt(), 42);

    battery.m_chargerConnected = true;
    emit battery.chargerConnectedChanged(true);
    QCOMPARE(changed.count(), 2);
    QVERIFY(m_display->state()
                .value(QStringLiteral("charger_connected")).toBool());
    QVERIFY(m_display->state()
                .value(QStringLiteral("generation")).toInt() >
                    initialGeneration);
    delete m_display;
    m_display = nullptr;
}

void TestDisplayController::mceIsOwnedOnlyByDisplayAdapter()
{
    for (const QString &path : QStringList{
             QStringLiteral(CMAKE_SOURCE_DIR "/src/main.cpp"),
             QStringLiteral(
                 CMAKE_SOURCE_DIR "/src/systemcontroller.cpp"),
             QStringLiteral(
                 CMAKE_SOURCE_DIR "/src/systemcontroller.h")}) {
        QFile source(path);
        QVERIFY(source.open(QIODevice::ReadOnly));
        const QString contents =
            QString::fromUtf8(source.readAll());
        QVERIFY(!contents.contains(
            QStringLiteral("com.nokia.mce")));
        QVERIFY(!contents.contains(
            QStringLiteral("display_status_ind")));
        QVERIFY(!contents.contains(
            QStringLiteral("use_low_power_mode")));
        QVERIFY(!contents.contains(
            QStringLiteral("wrist_sensor_enabled")));
        QVERIFY(!contents.contains(
            QStringLiteral("actions_gesture4")));
    }
    QFile adapter(QStringLiteral(
        CMAKE_SOURCE_DIR "/src/mcedisplayadapter.cpp"));
    QVERIFY(adapter.open(QIODevice::ReadOnly));
    const QString adapterSource =
        QString::fromUtf8(adapter.readAll());
    QVERIFY(adapterSource.contains(
        QStringLiteral("com.nokia.mce")));
    QVERIFY(adapterSource.contains(
        QStringLiteral("get_display_status")));
    QFile controller(QStringLiteral(
        CMAKE_SOURCE_DIR "/src/displaycontroller.cpp"));
    QVERIFY(controller.open(QIODevice::ReadOnly));
    const QString controllerSource =
        QString::fromUtf8(controller.readAll());
    QVERIFY(controllerSource.contains(
        QStringLiteral("kOperationTimeoutMs = 4000")));
}

void TestDisplayController::displayTransportPreservesCallerOwnership()
{
    const QString service = QStringLiteral(
        "local.BolidePowerd.DisplayTransport");
    const QString path = QStringLiteral("/org/bolideos/powerd");
    QDBusConnection server = QDBusConnection::connectToBus(
        QDBusConnection::SessionBus,
        QStringLiteral("display-transport-server"));
    QDBusConnection first = QDBusConnection::connectToBus(
        QDBusConnection::SessionBus,
        QStringLiteral("display-transport-first"));
    QDBusConnection second = QDBusConnection::connectToBus(
        QDBusConnection::SessionBus,
        QStringLiteral("display-transport-second"));
    if (!server.isConnected() || !first.isConnected() ||
        !second.isConnected())
        QSKIP("dbus-run-session is required for the transport test");

    QTemporaryDir profileDir;
    QVERIFY(profileDir.isValid());
    ProfileManager profiles(profileDir.path());
    DBusInterface api(
        &profiles, nullptr, nullptr, nullptr, nullptr,
        nullptr, nullptr, nullptr, m_display);
    QVERIFY(server.registerObject(
        path, &profiles, QDBusConnection::ExportAdaptors));
    QVERIFY(server.registerService(service));

    finishInitial();
    const QJsonObject direct =
        QJsonDocument::fromJson(
            api.RequestDisplayState(true).toUtf8()).object();
    QCOMPARE(direct.value(QStringLiteral("outcome")).toString(),
             QStringLiteral("unknown"));
    QCOMPARE(direct.value(QStringLiteral("error")).toString(),
             QStringLiteral("display operation pending"));
    QVERIFY(direct.value(QStringLiteral("operation_id")).toDouble() > 0);
    QTRY_COMPARE_WITH_TIMEOUT(
        m_display->state()
            .value(QStringLiteral("display")).toObject()
            .value(QStringLiteral("serialization_state")).toString(),
        QStringLiteral("idle"), 1000);

    auto call = [&service, &path](
        QDBusConnection &connection, const QString &method,
        const QVariantList &arguments = QVariantList()) {
        QDBusMessage request = QDBusMessage::createMethodCall(
            service, path, QStringLiteral(POWERD_INTERFACE), method);
        request.setArguments(arguments);
        return QDBusPendingReply<QString>(
            connection.asyncCall(request, 3000));
    };

    QDBusPendingReply<QString> acquire = call(
        first, QStringLiteral("AcquireDisplayInputLease"),
        QVariantList{QStringLiteral("settings"), 60000});
    quint64 blankSet = 0;
    QTRY_VERIFY_WITH_TIMEOUT(
        (blankSet = m_mce->nextPending(
             FakeMceDisplayAdapter::Kind::ConfigSet)) != 0,
        1000);
    QVERIFY(!acquire.isFinished());
    QCOMPARE(m_mce->request(blankSet).key, QStringLiteral("blank"));
    finishSetReadback(QStringLiteral("blank"), 3);
    QTRY_VERIFY_WITH_TIMEOUT(acquire.isFinished(), 1000);
    QVERIFY2(!acquire.isError(), qPrintable(acquire.error().message()));
    const QJsonObject acquired =
        QJsonDocument::fromJson(acquire.value().toUtf8()).object();
    QCOMPARE(acquired.value(QStringLiteral("outcome")).toString(),
             QStringLiteral("applied"));
    const QString leaseId =
        acquired.value(QStringLiteral("lease_id")).toString();
    QVERIFY(!leaseId.isEmpty());
    const QJsonArray leases =
        m_display->state().value(QStringLiteral("leases")).toArray();
    QCOMPARE(leases.size(), 1);
    QCOMPARE(leases.at(0).toObject()
                 .value(QStringLiteral("owner")).toString(),
             first.baseService());

    QDBusPendingReply<QString> otherRelease = call(
        second, QStringLiteral("ReleaseDisplayInputLease"),
        QVariantList{leaseId});
    QTRY_VERIFY_WITH_TIMEOUT(otherRelease.isFinished(), 1000);
    QVERIFY2(!otherRelease.isError(),
             qPrintable(otherRelease.error().message()));
    const QJsonObject rejected =
        QJsonDocument::fromJson(otherRelease.value().toUtf8()).object();
    QCOMPARE(rejected.value(QStringLiteral("outcome")).toString(),
             QStringLiteral("rejected"));
    QCOMPARE(rejected.value(QStringLiteral("error")).toString(),
             QStringLiteral("display lease owner mismatch"));
    QCOMPARE(m_display->state()
                 .value(QStringLiteral("lease_count")).toInt(), 1);

    QDBusPendingReply<QString> ownerRelease = call(
        first, QStringLiteral("ReleaseDisplayInputLease"),
        QVariantList{leaseId});
    finishSetReadback(QStringLiteral("blank"), 0);
    QTRY_VERIFY_WITH_TIMEOUT(ownerRelease.isFinished(), 1000);
    QVERIFY2(!ownerRelease.isError(),
             qPrintable(ownerRelease.error().message()));
    const QJsonObject released =
        QJsonDocument::fromJson(ownerRelease.value().toUtf8()).object();
    QCOMPARE(released.value(QStringLiteral("outcome")).toString(),
             QStringLiteral("applied"));
    QCOMPARE(m_display->state()
                 .value(QStringLiteral("lease_count")).toInt(), 0);

    QVERIFY(server.unregisterService(service));
    server.unregisterObject(path);
    QDBusConnection::disconnectFromBus(first.name());
    QDBusConnection::disconnectFromBus(second.name());
    QDBusConnection::disconnectFromBus(server.name());
}

QTEST_MAIN(TestDisplayController)

#include "tst_displaycontroller.moc"
