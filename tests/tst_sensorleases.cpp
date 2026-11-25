#include <QtTest/QtTest>

#include "fakesensorcontroller.h"
#include "sensorleasemanager.h"

class TestSensorLeases : public QObject
{
    Q_OBJECT

private slots:
    void testMinimumIntervalAndRelease();
    void testLeaseExpiry();
    void testFailedReleaseRetriesUntilVerified();
    void testFailedApplyRemainsPending();
    void testDiagnosticsDistinguishLeaseFromLostBackendSession();
    void testBackendRecoveryDoesNotReviveExpiredLease();
    void testCallerOwnership();
    void testLeaseTtlIsBounded();
    void testStepCounterDoesNotAcquireRawMotion();
    void testUnsupportedSensorFault();
};

void TestSensorLeases::testMinimumIntervalAndRelease()
{
    FakeSensorController controller;
    controller.available << QStringLiteral("heart_rate");
    SensorLeaseManager leases(&controller);

    const QString first = leases.acquireLease(
        QStringLiteral("client-a"), QStringLiteral("ui"),
        QStringLiteral("heart_rate"), 1000, 1000);
    const QString second = leases.acquireLease(
        QStringLiteral("client-b"), QStringLiteral("workout"),
        QStringLiteral("heart_rate"), 5000, 1000);
    QVERIFY(!first.isEmpty());
    QVERIFY(!second.isEmpty());
    QCOMPARE(leases.effectiveInterval(QStringLiteral("heart_rate")), 1000);
    QCOMPARE(controller.appliedIntervalMs(QStringLiteral("heart_rate")), 1000);

    QVERIFY(leases.releaseLease(first, QStringLiteral("client-a")));
    QCOMPARE(leases.effectiveInterval(QStringLiteral("heart_rate")), 5000);
    QCOMPARE(controller.appliedIntervalMs(QStringLiteral("heart_rate")), 5000);
    QVERIFY(leases.releaseLease(second, QStringLiteral("client-b")));
    QCOMPARE(controller.appliedIntervalMs(QStringLiteral("heart_rate")), 0);
}

void TestSensorLeases::testLeaseExpiry()
{
    FakeSensorController controller;
    controller.available << QStringLiteral("heart_rate");
    SensorLeaseManager leases(&controller);

    const QString id = leases.acquireLease(
        QStringLiteral("client"), QStringLiteral("crash-test"),
        QStringLiteral("heart_rate"), 1000, 100);
    QVERIFY(!id.isEmpty());
    QSignalSpy expired(&leases, &SensorLeaseManager::leaseExpired);
    QTRY_COMPARE_WITH_TIMEOUT(leases.leaseCount(QStringLiteral("heart_rate")),
                              0, 500);
    QCOMPARE(controller.appliedIntervalMs(QStringLiteral("heart_rate")), 0);
    QVERIFY(expired.count() >= 1);
}

void TestSensorLeases::testFailedReleaseRetriesUntilVerified()
{
    FakeSensorController controller;
    controller.available << QStringLiteral("heart_rate");
    SensorLeaseManager leases(&controller);

    const QString id = leases.acquireLease(
        QStringLiteral("client"), QStringLiteral("release-test"),
        QStringLiteral("heart_rate"), 1000, 1000);
    QVERIFY(!id.isEmpty());
    controller.failNextIntervalApply = true;
    QVERIFY(!leases.releaseLease(id, QStringLiteral("client")));

    const QJsonObject failed = leases.diagnostics();
    QCOMPARE(failed.value(QStringLiteral("applied")).toObject()
                 .value(QStringLiteral("heart_rate")).toObject()
                 .value(QStringLiteral("state_verified")).toBool(), false);
    QVERIFY(!failed.value(QStringLiteral("pending_sensor_states"))
                 .toArray().isEmpty());
    QCOMPARE(controller.appliedIntervalMs(QStringLiteral("heart_rate")), 1000);

    leases.retryPendingSensorStates();
    const QJsonObject restored = leases.diagnostics();
    QVERIFY(restored.value(QStringLiteral("pending_sensor_states"))
                .toArray().isEmpty());
    QCOMPARE(controller.appliedIntervalMs(QStringLiteral("heart_rate")), 0);
}

void TestSensorLeases::testFailedApplyRemainsPending()
{
    FakeSensorController controller;
    controller.available << QStringLiteral("heart_rate");
    SensorLeaseManager leases(&controller);
    controller.failNextIntervalApply = true;

    const QString id = leases.acquireLease(
        QStringLiteral("client"), QStringLiteral("apply-test"),
        QStringLiteral("heart_rate"), 1000, 1000);
    QVERIFY(!id.isEmpty());
    QCOMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 1);
    QVERIFY(!leases.diagnostics()
                 .value(QStringLiteral("pending_sensor_states"))
                 .toArray().isEmpty());

    leases.retryPendingSensorStates();
    QVERIFY(leases.diagnostics()
                .value(QStringLiteral("pending_sensor_states"))
                .toArray().isEmpty());
    QVERIFY(leases.releaseLease(id, QStringLiteral("client")));
}

void TestSensorLeases::testDiagnosticsDistinguishLeaseFromLostBackendSession()
{
    const auto sensor = QStringLiteral("step_count");
    FakeSensorController controller;
    controller.available << sensor;
    SensorLeaseManager leases(&controller);
    const QString id = leases.acquireLease(
        QStringLiteral("health"), QStringLiteral("daily-steps"), sensor, 300000, 600000);
    QVERIFY(!id.isEmpty());
    const auto appliedState = [&leases, &sensor]() {
        return leases.diagnostics().value(QStringLiteral("applied")).toObject()
            .value(sensor).toObject();
    };
    QVERIFY(appliedState().value(QStringLiteral("state_verified")).toBool());

    controller.appliedIntervals.remove(sensor);
    const QJsonObject state = appliedState();
    QCOMPARE(state.value(QStringLiteral("lease_count")).toInt(), 1);
    QCOMPARE(state.value(QStringLiteral("applied_interval_ms")).toInt(), 0);
    QVERIFY(!state.value(QStringLiteral("state_verified")).toBool());
}

void TestSensorLeases::testBackendRecoveryDoesNotReviveExpiredLease()
{
    FakeSensorController controller;
    controller.available << QStringLiteral("heart_rate");
    SensorLeaseManager leases(&controller);

    const QString expiredId = leases.acquireLease(
        QStringLiteral("old-client"), QStringLiteral("crashed"),
        QStringLiteral("heart_rate"), 1000, 60000);
    QVERIFY(!expiredId.isEmpty());
    leases.m_leases[expiredId].expiresAtMs =
        QDateTime::currentMSecsSinceEpoch() - 1;

    QSignalSpy expired(&leases, &SensorLeaseManager::leaseExpired);
    controller.notifyBackendChanged();
    QVERIFY(!leases.hasLease(expiredId));
    QCOMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 0);
    QCOMPARE(controller.appliedIntervalMs(QStringLiteral("heart_rate")), 0);
    QCOMPARE(expired.count(), 1);

    const QString validId = leases.acquireLease(
        QStringLiteral("new-client"), QStringLiteral("current"),
        QStringLiteral("heart_rate"), 2500, 60000);
    QVERIFY(!validId.isEmpty());
    QCOMPARE(controller.appliedIntervalMs(QStringLiteral("heart_rate")), 2500);
    QVERIFY(leases.releaseLease(validId, QStringLiteral("new-client")));
}

void TestSensorLeases::testCallerOwnership()
{
    FakeSensorController controller;
    controller.available << QStringLiteral("heart_rate");
    SensorLeaseManager leases(&controller);

    const QString id = leases.acquireLease(
        QStringLiteral("owner"), QStringLiteral("test"),
        QStringLiteral("heart_rate"), 1000, 1000);
    QVERIFY(!id.isEmpty());
    QVERIFY(!leases.releaseLease(id, QStringLiteral("other-caller")));
    QVERIFY(leases.hasLease(id));
    QVERIFY(leases.releaseLease(id, QStringLiteral("owner")));
}

void TestSensorLeases::testLeaseTtlIsBounded()
{
    FakeSensorController controller;
    controller.available << QStringLiteral("heart_rate");
    SensorLeaseManager leases(&controller);

    QVERIFY(leases.acquireLease(
        QStringLiteral("client"), QStringLiteral("never-expire"),
        QStringLiteral("heart_rate"), 1000,
        25 * 60 * 60 * 1000).isEmpty());
}

void TestSensorLeases::testStepCounterDoesNotAcquireRawMotion()
{
    FakeSensorController controller;
    controller.available << QStringLiteral("step_count");
    SensorLeaseManager leases(&controller);

    SensorConfig profile;
    profile.accelerometer = SensorMode::Off;
    profile.gyroscope = SensorMode::Off;
    QVERIFY(leases.applyProfileConfig(profile));

    const QString id = leases.acquireLease(
        QStringLiteral("powerd-health"), QStringLiteral("daily-steps"),
        QStringLiteral("step_count"), 5 * 60 * 1000, 10 * 60 * 1000);
    QVERIFY(!id.isEmpty());
    QCOMPARE(controller.appliedIntervalMs(QStringLiteral("step_count")),
             5 * 60 * 1000);
    QCOMPARE(controller.appliedIntervalMs(QStringLiteral("accelerometer")), 0);
    QCOMPARE(controller.appliedIntervalMs(QStringLiteral("gyroscope")), 0);
    for (const auto &request : controller.intervalRequests) {
        QVERIFY(request.first != QLatin1String("accelerometer"));
        QVERIFY(request.first != QLatin1String("gyroscope"));
    }
}

void TestSensorLeases::testUnsupportedSensorFault()
{
    FakeSensorController controller;
    controller.available << QStringLiteral("step_count");
    SensorLeaseManager leases(&controller);

    const QString id = leases.acquireLease(
        QStringLiteral("client"), QStringLiteral("health"),
        QStringLiteral("heart_rate"), 1000, 1000);
    QVERIFY(id.isEmpty());
    QCOMPARE(leases.leaseCount(QStringLiteral("heart_rate")), 0);
    const QJsonObject diagnostics = leases.diagnostics();
    QVERIFY(!diagnostics.value(QStringLiteral("audit")).toArray().isEmpty());
}

QTEST_MAIN(TestSensorLeases)
#include "tst_sensorleases.moc"
