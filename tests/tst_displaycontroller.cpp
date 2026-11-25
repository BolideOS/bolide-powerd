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
#include "batterymonitor.h"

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
        if (program != QLatin1String("/bin/systemctl"))
            return result;
        const QString action =
            arguments.contains(QStringLiteral("start"))
                ? QStringLiteral("start")
                : arguments.contains(QStringLiteral("stop"))
                    ? QStringLiteral("stop")
                    : arguments.value(0);
        const QString last = arguments.last();
        if (action == QLatin1String("is-active")) {
            result.success =
                last.contains(QStringLiteral("@touch.service")) &&
                touchState == QLatin1String("active");
            return result;
        }
        if (!last.contains(QStringLiteral("@touch.service")))
            return result;
        if (action == QLatin1String("start")) {
            ++touchStarts;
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
            touchState = QStringLiteral("active");
            touchReason = QStringLiteral("easy-wake-ready");
            touchHardwareState = QStringLiteral("active");
            touchHardwareReason =
                QStringLiteral("easy-wake-enabled");
        } else if (action == QLatin1String("stop")) {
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
            setTouchInactive();
        }
        return result;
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
    bool failStop = false;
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
    void publicTimeoutReconcilesLateTouchActivation();
    void queuedPublicOperationHonorsOwnDeadline();
    void aodLpmReadbackCompletesBlankRequest();
    void batteryOnlyChangesPublishNewDisplayState();
    void mceIsOwnedOnlyByDisplayAdapter();
    void displayTransportPreservesCallerOwnership();

private:
    void finishInitial(const QString &displayState =
                       QStringLiteral("on"));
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
