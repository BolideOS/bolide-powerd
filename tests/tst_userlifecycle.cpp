#include <QtTest/QtTest>
#include <QDir>
#include <QFile>
#include <QTemporaryDir>

#include "userlifecyclecontroller.h"

class TestUserLifecycle : public QObject
{
    Q_OBJECT

private slots:
    void testServiceDoesNotActivateLegacyMce();
    void testAtomicRequestAndLeaseSchema();
    void testBackgroundCompatPreservesDisplay();
    void testRenewalSkipsIdleAndPreservesExpiryAndRecovery();
    void testStateWatcherHandlesExternalLeaseChanges();
    void testUnknownOrMalformedLeaseVetoesWeekIdle();
    void testWeekIdleBlockedByActiveDemand();
    void testRejectedWeekRequestFallsBackToCompat();
    void testCommittedWeekTimedUnregisterDoesNotOscillate();
    void testPreStopTimedLossUsesPublishedMarker();
    void testPreStopDisplayOnIsReassertedWithoutUiDemand();
    void testPhysicalWakeRestoresCommittedWeek();
    void testNativePhysicalWakePreservesDisplayAcrossOff();
    void testPhysicalWakeCompletesStartupWithoutMce();
    void testWarmupDisplayReboundDoesNotCreateUiDemand();
    void testUnchangedDemandDoesNotRequeueWork();
    void testNonAlarmLeaseActiveAndDemandsChanged();
    void testMissingPreStopTimedLossCancelsAlarm();
    void testCompatTimedUnregisterRemainsActiveVeto();
    void testStopLockCancelsActiveDemandExactGeneration();
    void testStaleAndMalformedStopLocksDoNotCancel();
    void testStopInProgressBlocksWeekRequest();
    void testCommittedWeekStartupWaitsForMce();
    void testCommittedWeekBootGenerationAndExpiry();
    void testMceMissingOwnerRetriesThenOff();
    void testMceMissingOwnerTimeoutFailsSafe();
    void testCommittedWeekDisplayOnFailsSafe();
    void testMissingCommittedEvidenceFailsSafe();
    void testInvalidCommittedEvidenceFailsSafe();

private:
    void startWithMce(
        UserLifecycleController &controller,
        const QString &displayState = QStringLiteral("off"));
};

static QString readFile(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return QString();
    return QString::fromUtf8(file.readAll());
}

static void writeStatus(
    const QString &dir, const QString &name, const QString &value)
{
    QFile file(QDir(dir).filePath(name));
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    file.write(value.toUtf8());
}

static void writeText(const QString &path, const QString &contents)
{
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    file.write(contents.toUtf8());
}

static QString durableAlarmGenerationPath(const QString &dir)
{
    QDir().mkpath(QDir(dir).filePath(QStringLiteral("var")));
    return QDir(dir).filePath(
        QStringLiteral("var/alarm.generation"));
}

static void writeTimedExpectation(
    const QString &dir, const QString &generation,
    const QString &phase, const QString &applied,
    const QString &alarmGeneration)
{
    writeText(QDir(dir).filePath(
                  QStringLiteral("timed-loss.expected")),
              QStringLiteral(
                  "version=1\ngeneration=%1\nmode=week\n"
                  "phase=%2\napplied=%3\nalarm_generation=%4\n")
                  .arg(generation, phase, applied, alarmGeneration));
}

static void writeDurableAlarmGeneration(
    const QString &dir, const QString &generation)
{
    writeText(durableAlarmGenerationPath(dir),
              generation + QLatin1Char('\n'));
}

void TestUserLifecycle::startWithMce(
    UserLifecycleController &controller, const QString &displayState)
{
    controller.start();
    controller.finishStartupReconstruction(displayState, true);
}

void TestUserLifecycle::testServiceDoesNotActivateLegacyMce()
{
    const QString unit = readFile(
        QStringLiteral(CMAKE_SOURCE_DIR "/data/bolide-powerd.service"));
    QVERIFY(!unit.isEmpty());
    QVERIFY(!unit.contains(QStringLiteral("mce.service")));
    QVERIFY(unit.split(QLatin1Char('\n')).contains(
        QStringLiteral("After=dbus.service")));
}

void TestUserLifecycle::testAtomicRequestAndLeaseSchema()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    UserLifecycleController controller(dir.path());
    controller.setActiveProfile(QStringLiteral("week"));
    controller.setDisplayState(QStringLiteral("off"));
    controller.setAlarmPresent(false);
    startWithMce(controller);
    controller.evaluateNow();

    const QString request =
        readFile(QDir(dir.path()).filePath(
            QStringLiteral("transaction.request")));
    QVERIFY(request.contains(QStringLiteral("version=1")));
    QVERIFY(request.contains(QStringLiteral("operation=week-idle")));
    QVERIFY(request.contains(QStringLiteral("profile=week")));
    QVERIFY(request.contains(QStringLiteral("display=off")));
    for (const QString &kind : {
            QStringLiteral("ui"), QStringLiteral("workout"),
            QStringLiteral("sync"), QStringLiteral("audio"),
            QStringLiteral("alarm"), QStringLiteral("communication"),
            QStringLiteral("settings"), QStringLiteral("pairing")}) {
        QVERIFY(request.contains(kind + QStringLiteral("=idle")));
        const QString lease = readFile(
            QDir(dir.path() + QStringLiteral("/leases"))
                .filePath(QStringLiteral("bolide-powerd-") +
                          kind + QStringLiteral(".lease")));
        QVERIFY(lease.contains(QStringLiteral("version=1")));
        QVERIFY(lease.contains(QStringLiteral("owner=bolide-powerd")));
        QVERIFY(lease.contains(QStringLiteral("kind=") + kind));
        QVERIFY(lease.contains(QStringLiteral("active=0")));
        QVERIFY(lease.contains(QStringLiteral("expires_unix=")));
    }

    QVERIFY(!QFile::exists(
        QDir(dir.path()).filePath(
            QStringLiteral(".transaction.request"))));
}

void TestUserLifecycle::testBackgroundCompatPreservesDisplay()
{
    for (const QString &kind : {
             QStringLiteral("sync"), QStringLiteral("alarm"), QStringLiteral("ui")}) {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        UserLifecycleController controller(dir.path());
        controller.setActiveProfile(QStringLiteral("week"));
        controller.setDisplayState(QStringLiteral("off"));
        controller.setAlarmPresent(false);
        startWithMce(controller);
        writeStatus(dir.path(), QStringLiteral("mode"), QStringLiteral("week"));
        writeStatus(dir.path(), QStringLiteral("applied"), QStringLiteral("off"));
        controller.setDemand(kind, true);
        controller.evaluateNow();
        const QString request = readFile(dir.filePath(QStringLiteral("transaction.request")));
        QVERIFY(request.contains(QStringLiteral("operation=compat\n")));
        QVERIFY(request.contains(kind == QLatin1String("ui")
            ? QStringLiteral("display=on\n") : QStringLiteral("display=preserve\n")));
    }
}

void TestUserLifecycle::testRenewalSkipsIdleAndPreservesExpiryAndRecovery()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    UserLifecycleController controller(dir.path());
    controller.setActiveProfile(QStringLiteral("week"));
    controller.setDisplayState(QStringLiteral("off"));
    controller.setAlarmPresent(false);
    startWithMce(controller);
    const QDir leases(dir.filePath(QStringLiteral("leases")));
    const QString audio = leases.filePath(QStringLiteral("bolide-powerd-audio.lease"));
    const QString sync = leases.filePath(QStringLiteral("bolide-powerd-sync.lease"));
    const QString oldAudio = readFile(audio).section(QStringLiteral("expires_unix="), 0, 0)
        + QStringLiteral("expires_unix=1\n");
    QVERIFY(readFile(audio).contains(QStringLiteral("active=0")));
    writeText(audio, oldAudio);
    QVERIFY(!controller.m_leaseTimer.isActive());

    controller.setDemand(QStringLiteral("sync"), true, 60);
    QVERIFY(controller.m_leaseTimer.isActive());
    const QString staleSync = readFile(sync).section(QStringLiteral("expires_unix="), 0, 0)
        + QStringLiteral("expires_unix=1\n");
    writeText(sync, staleSync);
    controller.renewLeases();
    QCOMPARE(readFile(audio), oldAudio);
    QVERIFY(readFile(sync) != staleSync);
    QVERIFY(readFile(sync).contains(QStringLiteral("active=1")));

    QVERIFY(QFile::remove(sync));
    QVERIFY(QDir().mkdir(sync));
    controller.m_demandExpiryMs[QStringLiteral("sync")] =
        QDateTime::currentMSecsSinceEpoch() - 1;
    controller.renewLeases();
    QVERIFY(!controller.m_leaseStorageReady);
    QVERIFY(controller.m_leaseTimer.isActive());
    QVERIFY(QDir().rmdir(sync));
    controller.renewLeases();
    QVERIFY(controller.m_leaseStorageReady);
    QVERIFY(readFile(sync).contains(QStringLiteral("active=0")));
    QVERIFY(!controller.m_leaseTimer.isActive());
}

void TestUserLifecycle::testStateWatcherHandlesExternalLeaseChanges()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    UserLifecycleController controller(dir.path());
    controller.setActiveProfile(QStringLiteral("week"));
    controller.setDisplayState(QStringLiteral("off"));
    controller.setAlarmPresent(false);
    startWithMce(controller);
    QTRY_VERIFY(!controller.m_timedQueryPending);
    controller.setAlarmPresent(false);
    controller.m_lastWeekEvaluationMs = 0;
    controller.evaluateNow();
    QTRY_VERIFY(controller.m_stateWatcher.directories()
                    .contains(dir.path()));
    QTRY_VERIFY(controller.m_stateWatcher.directories()
                    .contains(dir.filePath(QStringLiteral("leases"))));
    QVERIFY(controller.internalWeekIdleSafe());
    writeStatus(dir.path(), QStringLiteral("mode"),
                QStringLiteral("week"));
    writeStatus(dir.path(), QStringLiteral("applied"),
                QStringLiteral("off"));
    controller.evaluateNow();
    QVERIFY(!controller.m_policyRetryTimer.isActive());
    QVERIFY(!controller.m_leaseTimer.isActive());
    const QString externalLease =
        dir.filePath(QStringLiteral("leases/external-workout.lease"));
    writeText(
        externalLease,
        QStringLiteral(
            "version=1\nowner=external-test\nkind=workout\n"
            "active=1\nexpires_unix=4102444800\n"));

    QTRY_VERIFY(
        readFile(dir.filePath(QStringLiteral("transaction.request")))
            .contains(QStringLiteral("operation=compat")));

    writeStatus(dir.path(), QStringLiteral("mode"),
                QStringLiteral("compat"));
    writeStatus(dir.path(), QStringLiteral("applied"),
                QStringLiteral("on"));
    controller.m_lastWeekEvaluationMs = 0;
    QSignalSpy leaseChanges(
        &controller.m_stateWatcher,
        &QFileSystemWatcher::directoryChanged);
    QVERIFY(QFile::remove(externalLease));
    QTRY_VERIFY(!leaseChanges.isEmpty());
    QVERIFY(!controller.m_systemWakePending.load());
    QVERIFY(controller.m_leaseStorageReady);
    QCOMPARE(controller.m_activeProfileId, QStringLiteral("week"));
    QVERIFY(controller.m_displayKnown);
    QVERIFY(!controller.m_displayOn);
    QVERIFY(controller.m_alarmKnown);
    QVERIFY(!QFile::exists(controller.m_stopLockPath));
    QVERIFY(!QFile::exists(controller.m_stopInProgressPath));
    QVERIFY(!controller.m_demands.values().contains(true));
    QVERIFY(controller.internalWeekIdleSafe());
    QCOMPARE(controller.statusValue(QStringLiteral("mode")),
             QStringLiteral("compat"));
    QTRY_VERIFY(
        readFile(dir.filePath(QStringLiteral("transaction.request")))
            .contains(QStringLiteral("operation=week-idle")));
    QVERIFY(!controller.m_leaseTimer.isActive());
}

void TestUserLifecycle::testNonAlarmLeaseActiveAndDemandsChanged()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    UserLifecycleController controller(dir.path());
    controller.setActiveProfile(QStringLiteral("week"));
    controller.setDisplayState(QStringLiteral("off"));
    controller.setAlarmPresent(false);
    startWithMce(controller);
    QSignalSpy changed(&controller, &UserLifecycleController::demandsChanged);
    QVERIFY(!controller.nonAlarmLeaseActive());

    // A user alarm is planned around, not a reason to stay awake.
    controller.setDemand(QStringLiteral("alarm"), true);
    QCOMPARE(changed.count(), 1);
    QVERIFY(!controller.nonAlarmLeaseActive());

    controller.setDemand(QStringLiteral("sync"), true);
    QCOMPARE(changed.count(), 2);
    QVERIFY(controller.nonAlarmLeaseActive());
    controller.setDemand(QStringLiteral("sync"), true);
    QCOMPARE(changed.count(), 2);
    controller.setDemand(QStringLiteral("sync"), false);
    QCOMPARE(changed.count(), 3);
    QVERIFY(!controller.nonAlarmLeaseActive());

    // BAND ignores the demands its own settings screen raises.
    controller.setDemand(QStringLiteral("settings"), true, 30);
    QVERIFY(controller.nonAlarmLeaseActive());
    QVERIFY(!controller.nonAlarmLeaseActive(
        {QStringLiteral("ui"), QStringLiteral("settings")}));
    QVERIFY(controller.nonAlarmLeaseActive({QStringLiteral("ui")}));
    controller.setDemand(QStringLiteral("settings"), false);

    // Leases that other processes write.
    const QString leaseDir = dir.path() + QStringLiteral("/leases");
    const QString path = leaseDir + QStringLiteral("/external.lease");
    const QString body = QStringLiteral(
        "version=1\nowner=external\nkind=%1\nactive=%2\n"
        "expires_unix=%3\n");
    writeText(path, body.arg(QStringLiteral("workout"), QStringLiteral("1"),
                             QStringLiteral("4102444800")));
    QVERIFY(controller.nonAlarmLeaseActive());
    writeText(path, body.arg(QStringLiteral("workout"), QStringLiteral("0"),
                             QStringLiteral("4102444800")));
    QVERIFY(!controller.nonAlarmLeaseActive());
    writeText(path, body.arg(QStringLiteral("workout"), QStringLiteral("1"),
                             QStringLiteral("1000")));
    QVERIFY(!controller.nonAlarmLeaseActive());
    writeText(path, body.arg(QStringLiteral("alarm"), QStringLiteral("1"),
                             QStringLiteral("4102444800")));
    QVERIFY(!controller.nonAlarmLeaseActive());
    // Unreadable or unknown counts as held.
    writeText(path, QStringLiteral("garbage\n"));
    QVERIFY(controller.nonAlarmLeaseActive());
    writeText(path, body.arg(QStringLiteral("unknown"), QStringLiteral("1"),
                             QStringLiteral("4102444800")));
    QVERIFY(controller.nonAlarmLeaseActive());
    QVERIFY(QFile::remove(path));
    QVERIFY(!controller.nonAlarmLeaseActive());

    // Another process touching the lease directory is announced.
    changed.clear();
    writeText(path, body.arg(QStringLiteral("sync"), QStringLiteral("1"),
                             QStringLiteral("4102444800")));
    QTRY_VERIFY_WITH_TIMEOUT(changed.count() >= 1, 3000);
}

void TestUserLifecycle::testUnchangedDemandDoesNotRequeueWork()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    UserLifecycleController controller(dir.path());
    controller.setActiveProfile(QStringLiteral("week"));
    controller.setDisplayState(QStringLiteral("off"));
    controller.setAlarmPresent(false);
    startWithMce(controller);
    const QString lease = QDir(dir.path() + QStringLiteral("/leases"))
                                 .filePath(QStringLiteral(
                                     "bolide-powerd-settings.lease"));
    QVERIFY(QFile::remove(lease));

    controller.setDemand(QStringLiteral("settings"), false);
    QCoreApplication::processEvents();
    QVERIFY(!QFile::exists(lease));
}

void TestUserLifecycle::testUnknownOrMalformedLeaseVetoesWeekIdle()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QDir().mkpath(dir.path() + QStringLiteral("/leases"));
    QFile lease(QDir(dir.path() + QStringLiteral("/leases"))
                    .filePath(QStringLiteral("unknown.lease")));
    QVERIFY(lease.open(QIODevice::WriteOnly));
    lease.write(
        "version=1\nowner=external\nkind=unknown\nactive=1\n"
        "expires_unix=4102444800\n");
    lease.close();

    UserLifecycleController controller(dir.path());
    controller.setActiveProfile(QStringLiteral("week"));
    controller.setDisplayState(QStringLiteral("off"));
    controller.setAlarmPresent(false);
    startWithMce(controller);
    controller.evaluateNow();
    const QString request =
        readFile(QDir(dir.path()).filePath(
            QStringLiteral("transaction.request")));
    QVERIFY(!request.contains(QStringLiteral("operation=week-idle")));
    QVERIFY(controller.diagnostics()
                .value(QStringLiteral("lease_veto")).toString()
                .contains(QStringLiteral("invalid")));
}

void TestUserLifecycle::testWeekIdleBlockedByActiveDemand()
{
    const QStringList kinds = {
        QStringLiteral("ui"), QStringLiteral("workout"),
        QStringLiteral("sync"), QStringLiteral("audio"),
        QStringLiteral("alarm")
    };
    for (const QString &kind : kinds) {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        UserLifecycleController controller(dir.path());
        controller.setActiveProfile(QStringLiteral("week"));
        controller.setDisplayState(QStringLiteral("off"));
        controller.setAlarmPresent(false);
        startWithMce(controller);
        controller.setDemand(kind, true);
        controller.evaluateNow();
        const QString request =
            readFile(QDir(dir.path()).filePath(
                QStringLiteral("transaction.request")));
        QVERIFY(!request.contains(QStringLiteral("operation=week-idle")));
    }
}

void TestUserLifecycle::testRejectedWeekRequestFallsBackToCompat()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    UserLifecycleController controller(dir.path());
    controller.setActiveProfile(QStringLiteral("week"));
    controller.setDisplayState(QStringLiteral("off"));
    controller.setAlarmPresent(false);
    startWithMce(controller);
    controller.evaluateNow();
    QVERIFY(readFile(QDir(dir.path()).filePath(
        QStringLiteral("transaction.request")))
        .contains(QStringLiteral("operation=week-idle")));

    writeStatus(dir.path(), QStringLiteral("mode"),
                QStringLiteral("compat"));
    writeStatus(dir.path(), QStringLiteral("applied"),
                QStringLiteral("on"));
    writeStatus(dir.path(), QStringLiteral("reason"),
                QStringLiteral("week request rejected: alarm:external"));
    controller.evaluateNow();
    const QString fallback =
        readFile(QDir(dir.path()).filePath(
            QStringLiteral("transaction.request")));
    QVERIFY(fallback.contains(QStringLiteral("operation=compat")));
    QVERIFY(fallback.contains(QStringLiteral("profile=compat")));
}

void TestUserLifecycle::testCommittedWeekTimedUnregisterDoesNotOscillate()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    UserLifecycleController controller(dir.path());
    controller.setActiveProfile(QStringLiteral("week"));
    controller.setDisplayState(QStringLiteral("off"));
    controller.setAlarmPresent(false);
    startWithMce(controller);
    controller.evaluateNow();
    writeStatus(dir.path(), QStringLiteral("mode"),
                QStringLiteral("week"));
    writeStatus(dir.path(), QStringLiteral("applied"),
                QStringLiteral("off"));
    writeStatus(dir.path(), QStringLiteral("reason"),
                QStringLiteral("week-idle-applied"));
    controller.evaluateNow();
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    const QString generation = QStringLiteral("%1-%2-321")
        .arg(now).arg(now + 60);
    writeText(QDir(dir.path()).filePath(QStringLiteral("stop.lock")),
              QStringLiteral(
                  "version=1\ngeneration=%1\nmode=week\n"
                  "phase=stopping\nupdated_unix=%2\n").arg(
                      generation, QString::number(now)));
    controller.evaluateNow();
    QFile::remove(QDir(dir.path()).filePath(QStringLiteral("stop.lock")));
    const QString alarmGeneration = controller.m_alarmGeneration;
    writeTimedExpectation(
        dir.path(), generation, QStringLiteral("committed"),
        QStringLiteral("off"), alarmGeneration);
    controller.evaluateNow();
    QVERIFY(controller.diagnostics()
                .value(QStringLiteral("timed_loss_expected")).toBool());

    QVERIFY(QMetaObject::invokeMethod(
        &controller, "onTimedServiceUnregistered",
        Qt::DirectConnection,
        Q_ARG(QString, QStringLiteral("com.nokia.time"))));
    controller.evaluateNow();
    const QJsonObject state = controller.diagnostics();
    QVERIFY(state.value(
        QStringLiteral("alarm_state_preserved_for_week")).toBool());
    QVERIFY(!state.value(QStringLiteral("demands")).toObject()
                 .value(QStringLiteral("alarm")).toBool());
    QVERIFY(state.value(QStringLiteral("timed_loss_expected")).toBool());
    QVERIFY(state.value(QStringLiteral("week_safe")).toBool());
    QVERIFY(state.value(QStringLiteral("leases_clear")).toBool());
    const QString request =
        readFile(QDir(dir.path()).filePath(
            QStringLiteral("transaction.request")));
    QVERIFY(!request.contains(QStringLiteral("operation=compat")));
    QCOMPARE(state.value(
        QStringLiteral("last_request_operation")).toString(),
        QStringLiteral("week-idle"));
    QVERIFY(!state.value(
        QStringLiteral("oscillation_guard")).toString().isEmpty());
    QCOMPARE(readFile(QDir(dir.path()).filePath(
                 QStringLiteral("alarm.generation"))),
             alarmGeneration + QLatin1Char('\n'));
    QCOMPARE(readFile(durableAlarmGenerationPath(dir.path())),
             alarmGeneration + QLatin1Char('\n'));
}

void TestUserLifecycle::testPreStopTimedLossUsesPublishedMarker()
{
    for (const QString &phase : {
            QStringLiteral("checking"), QStringLiteral("stopping")}) {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        UserLifecycleController controller(dir.path());
        controller.setActiveProfile(QStringLiteral("week"));
        controller.setDisplayState(QStringLiteral("off"));
        controller.setAlarmPresent(false);
        startWithMce(controller);
        const qint64 now = QDateTime::currentSecsSinceEpoch();
        const QString generation =
            QStringLiteral("%1-%2-321").arg(now).arg(now + 60);
        writeText(QDir(dir.path()).filePath(QStringLiteral("stop.lock")),
                  QStringLiteral(
                      "version=1\ngeneration=%1\nmode=week\n"
                      "phase=%2\nupdated_unix=%3\n")
                      .arg(generation, phase, QString::number(now)));
        writeTimedExpectation(
            dir.path(), generation, QStringLiteral("stopping"),
            QStringLiteral("stopping"),
            controller.m_alarmGeneration);

        QVERIFY(QMetaObject::invokeMethod(
            &controller, "onTimedServiceUnregistered",
            Qt::DirectConnection,
            Q_ARG(QString, QStringLiteral("com.nokia.time"))));
        const QJsonObject state = controller.diagnostics();
        QVERIFY(state.value(
            QStringLiteral("pre_stop_timed_loss_expected")).toBool());
        QVERIFY(state.value(
            QStringLiteral("alarm_state_preserved_for_week")).toBool());
        QVERIFY(!state.value(QStringLiteral("demands")).toObject()
                     .value(QStringLiteral("alarm")).toBool());
        QVERIFY(!QFile::exists(
            QDir(dir.path()).filePath(QStringLiteral("stop.cancel"))));
        QVERIFY(readFile(
            QDir(dir.path() + QStringLiteral("/leases"))
                .filePath(QStringLiteral("bolide-powerd-alarm.lease")))
                .contains(QStringLiteral("active=0")));
        QCOMPARE(state.value(
            QStringLiteral("oscillation_guard")).toString(),
            QStringLiteral(
                "confirmed-pre-stop-timed-disappearance"));
    }
}

void TestUserLifecycle::testPreStopDisplayOnIsReassertedWithoutUiDemand()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    UserLifecycleController controller(dir.path());
    controller.setActiveProfile(QStringLiteral("week"));
    controller.setDisplayState(QStringLiteral("off"));
    controller.setAlarmPresent(false);
    startWithMce(controller);
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    const QString generation =
        QStringLiteral("%1-%2-321").arg(now).arg(now + 60);
    writeText(QDir(dir.path()).filePath(QStringLiteral("stop.lock")),
              QStringLiteral(
                  "version=1\ngeneration=%1\nmode=week\n"
                  "phase=checking\nupdated_unix=%2\n")
                  .arg(generation, QString::number(now)));
    writeTimedExpectation(
        dir.path(), generation, QStringLiteral("stopping"),
        QStringLiteral("stopping"), controller.m_alarmGeneration);

    QVERIFY(QMetaObject::invokeMethod(
        &controller, "onTimedServiceUnregistered",
        Qt::DirectConnection,
        Q_ARG(QString, QStringLiteral("com.nokia.time"))));
    controller.setDisplayState(QStringLiteral("on"));
    QJsonObject state = controller.diagnostics();
    QVERIFY(controller.reassertDisplayOffForWeekStop());
    QVERIFY(!state.value(QStringLiteral("display_on")).toBool());
    QVERIFY(!state.value(QStringLiteral("demands")).toObject()
                 .value(QStringLiteral("ui")).toBool());
    QVERIFY(!QFile::exists(
        QDir(dir.path()).filePath(QStringLiteral("stop.cancel"))));
    QVERIFY(state.value(
        QStringLiteral("pre_stop_timed_loss_expected")).toBool());

    controller.setDisplayInputDemand(true);
    QVERIFY(!controller.reassertDisplayOffForWeekStop());
    controller.setDisplayState(QStringLiteral("on"));
    state = controller.diagnostics();
    QVERIFY(state.value(QStringLiteral("display_on")).toBool());
    QVERIFY(state.value(QStringLiteral("demands")).toObject()
                .value(QStringLiteral("ui")).toBool());
    controller.setDisplayState(QStringLiteral("off"));
    QVERIFY(controller.diagnostics().value(QStringLiteral("demands")).toObject()
                .value(QStringLiteral("ui")).toBool());
    controller.setDisplayInputDemand(false);
    QVERIFY(!controller.diagnostics().value(QStringLiteral("demands")).toObject()
                 .value(QStringLiteral("ui")).toBool());

    QFile::remove(QDir(dir.path()).filePath(QStringLiteral("stop.lock")));
    QFile::remove(
        QDir(dir.path()).filePath(QStringLiteral("timed-loss.expected")));
    controller.setDisplayState(QStringLiteral("on"));
    state = controller.diagnostics();
    QVERIFY(state.value(QStringLiteral("display_on")).toBool());
    QVERIFY(state.value(QStringLiteral("demands")).toObject()
                .value(QStringLiteral("ui")).toBool());
}

void TestUserLifecycle::testPhysicalWakeRestoresCommittedWeek()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    UserLifecycleController controller(dir.path());
    controller.setActiveProfile(QStringLiteral("week"));
    controller.setDisplayState(QStringLiteral("off"));
    controller.setAlarmPresent(false);
    startWithMce(controller);
    controller.evaluateNow();
    writeStatus(dir.path(), QStringLiteral("mode"), QStringLiteral("week"));
    writeStatus(dir.path(), QStringLiteral("applied"), QStringLiteral("off"));
    writeStatus(dir.path(), QStringLiteral("reason"),
                QStringLiteral("week-idle-applied"));
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    const QString generation =
        QStringLiteral("%1-%2-987").arg(now).arg(now + 60);
    writeTimedExpectation(
        dir.path(), generation, QStringLiteral("committed"),
        QStringLiteral("off"), controller.m_alarmGeneration);
    QFile::remove(QDir(dir.path()).filePath(
        QStringLiteral("transaction.request")));

    controller.setDisplayState(QStringLiteral("on"));
    QJsonObject state = controller.diagnostics();
    QVERIFY(!state.value(QStringLiteral("display_on")).toBool());
    QVERIFY(readFile(QDir(dir.path()).filePath(
        QStringLiteral("transaction.request"))).isEmpty());

    controller.notePhysicalWakeInput();
    controller.setDisplayState(QStringLiteral("on"));
    QVERIFY(!controller.reassertDisplayOffForWeekStop());
    QVERIFY(controller.diagnostics().value(
        QStringLiteral("display_on")).toBool());
    QVERIFY(controller.diagnostics().value(
        QStringLiteral("demands")).toObject().value(
        QStringLiteral("ui")).toBool());

    controller.handleSystemWake();
    state = controller.diagnostics();
    QVERIFY(state.value(QStringLiteral("display_on")).toBool());
    QVERIFY(state.value(QStringLiteral("demands")).toObject()
                .value(QStringLiteral("ui")).toBool());
    const QString request =
        readFile(QDir(dir.path()).filePath(
            QStringLiteral("transaction.request")));
    QVERIFY(request.contains(QStringLiteral("operation=compat")));
    QVERIFY(request.contains(QStringLiteral("profile=compat")));
    QVERIFY(request.contains(QStringLiteral("display=on\n")));
}

void TestUserLifecycle::testPhysicalWakeCompletesStartupWithoutMce()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    UserLifecycleController controller(dir.path());
    controller.setActiveProfile(QStringLiteral("week"));
    controller.start();
    QVERIFY(controller.diagnostics().value(
        QStringLiteral("startup_reconstruction_pending")).toBool());

    controller.handleSystemWake();
    const QJsonObject state = controller.diagnostics();
    QVERIFY(!state.value(
        QStringLiteral("startup_reconstruction_pending")).toBool());
    QVERIFY(state.value(QStringLiteral("display_known")).toBool());
    QVERIFY(state.value(QStringLiteral("display_on")).toBool());
    QVERIFY(state.value(QStringLiteral("demands")).toObject()
                .value(QStringLiteral("ui")).toBool());
    QVERIFY(readFile(QDir(dir.path()).filePath(
        QStringLiteral("transaction.request")))
            .contains(QStringLiteral("operation=compat")));
}

void TestUserLifecycle::testNativePhysicalWakePreservesDisplayAcrossOff()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    UserLifecycleController controller(dir.path());
    controller.setActiveProfile(QStringLiteral("week"));
    controller.setDisplayState(QStringLiteral("off"));
    controller.setAlarmPresent(false);
    startWithMce(controller);
    writeStatus(dir.path(), QStringLiteral("mode"), QStringLiteral("week"));
    writeStatus(dir.path(), QStringLiteral("applied"), QStringLiteral("off"));
    const QString path = QDir(dir.path()).filePath(
        QStringLiteral("transaction.request"));

    controller.handleSystemWake(true);
    QVERIFY(readFile(path).contains(QStringLiteral("display=preserve\n")));
    controller.setDisplayState(QStringLiteral("off"));
    controller.m_lastRequestMs = 0;
    controller.evaluateNow();
    QVERIFY(readFile(path).contains(QStringLiteral("display=preserve\n")));

    writeStatus(dir.path(), QStringLiteral("mode"), QStringLiteral("compat"));
    writeStatus(dir.path(), QStringLiteral("applied"), QStringLiteral("on"));
    controller.m_lastWeekEvaluationMs = 0;
    controller.evaluateNow();
    QVERIFY(readFile(path).contains(QStringLiteral("operation=week-idle\n")));
    writeStatus(dir.path(), QStringLiteral("mode"), QStringLiteral("week"));
    writeStatus(dir.path(), QStringLiteral("applied"), QStringLiteral("off"));
    controller.handleSystemWake();
    controller.m_lastRequestMs = 0;
    controller.evaluateNow();
    QVERIFY(readFile(path).contains(QStringLiteral("display=on\n")));
}

void TestUserLifecycle::testWarmupDisplayReboundDoesNotCreateUiDemand()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    UserLifecycleController controller(dir.path());
    controller.setActiveProfile(QStringLiteral("week"));
    controller.setDisplayState(QStringLiteral("off"));
    controller.setAlarmPresent(false);
    startWithMce(controller);
    const QString requestPath = QDir(dir.path()).filePath(
        QStringLiteral("transaction.request"));
    const QString startupRequest = readFile(requestPath);
    writeText(QDir(dir.path()).filePath(QStringLiteral("warmup.lock")),
              QStringLiteral("version=1\nphase=warming\n"));

    controller.setDisplayState(QStringLiteral("on"));
    QJsonObject state = controller.diagnostics();
    QVERIFY(state.value(QStringLiteral("warmup_pending")).toBool());
    QVERIFY(!state.value(QStringLiteral("display_on")).toBool());
    QVERIFY(!state.value(QStringLiteral("demands")).toObject()
                 .value(QStringLiteral("ui")).toBool());
    QCOMPARE(readFile(requestPath), startupRequest);

    controller.handleSystemWake();
    state = controller.diagnostics();
    QVERIFY(state.value(QStringLiteral("display_on")).toBool());
    QVERIFY(state.value(QStringLiteral("demands")).toObject()
                .value(QStringLiteral("ui")).toBool());
    QVERIFY(readFile(requestPath).contains(QStringLiteral("operation=compat")));
}

void TestUserLifecycle::testMissingPreStopTimedLossCancelsAlarm()
{
    for (const QString &failure : {
            QStringLiteral("missing"), QStringLiteral("generation"),
            QStringLiteral("phase"), QStringLiteral("alarm")}) {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        UserLifecycleController controller(dir.path());
        controller.setActiveProfile(QStringLiteral("week"));
        controller.setDisplayState(QStringLiteral("off"));
        controller.setAlarmPresent(false);
        startWithMce(controller);
        const qint64 now = QDateTime::currentSecsSinceEpoch();
        const QString generation =
            QStringLiteral("%1-%2-654").arg(now).arg(now + 60);
        writeText(QDir(dir.path()).filePath(QStringLiteral("stop.lock")),
                  QStringLiteral(
                      "version=1\ngeneration=%1\nmode=week\n"
                      "phase=stopping\nupdated_unix=%2\n")
                      .arg(generation, QString::number(now)));
        if (failure != QLatin1String("missing")) {
            QString markerGeneration = generation;
            QString markerPhase = QStringLiteral("stopping");
            QString markerAlarmGeneration =
                controller.m_alarmGeneration;
            if (failure == QLatin1String("generation"))
                markerGeneration = QStringLiteral("%1-%2-999")
                    .arg(now - 120).arg(now - 60);
            else if (failure == QLatin1String("phase"))
                markerPhase = QStringLiteral("checking");
            else
                markerAlarmGeneration =
                    QStringLiteral("alarm-mismatch");
            writeTimedExpectation(
                dir.path(), markerGeneration, markerPhase,
                QStringLiteral("stopping"), markerAlarmGeneration);
        }

        QVERIFY(QMetaObject::invokeMethod(
            &controller, "onTimedServiceUnregistered",
            Qt::DirectConnection,
            Q_ARG(QString, QStringLiteral("com.nokia.time"))));
        const QJsonObject state = controller.diagnostics();
        QVERIFY(!state.value(
            QStringLiteral("pre_stop_timed_loss_expected")).toBool());
        QVERIFY(state.value(QStringLiteral("demands")).toObject()
                    .value(QStringLiteral("alarm")).toBool());
        const QString cancel = readFile(
            QDir(dir.path()).filePath(QStringLiteral("stop.cancel")));
        QVERIFY(cancel.contains(
            QStringLiteral("generation=") + generation));
        QVERIFY(cancel.contains(QStringLiteral("alarm-demand")));
    }
}

void TestUserLifecycle::testCompatTimedUnregisterRemainsActiveVeto()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    UserLifecycleController controller(dir.path());
    controller.setActiveProfile(QStringLiteral("week"));
    controller.setDisplayState(QStringLiteral("off"));
    controller.setAlarmPresent(false);
    startWithMce(controller);
    QVERIFY(QMetaObject::invokeMethod(
        &controller, "onTimedServiceUnregistered",
        Qt::DirectConnection,
        Q_ARG(QString, QStringLiteral("com.nokia.time"))));
    controller.evaluateNow();
    const QJsonObject state = controller.diagnostics();
    QVERIFY(state.value(QStringLiteral("demands")).toObject()
                .value(QStringLiteral("alarm")).toBool());
    QVERIFY(!state.value(
        QStringLiteral("alarm_state_preserved_for_week")).toBool());
    const QString request =
        readFile(QDir(dir.path()).filePath(
            QStringLiteral("transaction.request")));
    QVERIFY(!request.contains(QStringLiteral("operation=week-idle")));
}

void TestUserLifecycle::testStopLockCancelsActiveDemandExactGeneration()
{
    for (const QString &phase : {
            QStringLiteral("checking"), QStringLiteral("stopping")}) {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        UserLifecycleController controller(dir.path());
        controller.setActiveProfile(QStringLiteral("week"));
        controller.setDisplayState(QStringLiteral("off"));
        controller.setAlarmPresent(false);
        startWithMce(controller);
        controller.evaluateNow();
        const qint64 now = QDateTime::currentSecsSinceEpoch();
        const QString generation =
            QStringLiteral("%1-%2-321").arg(now).arg(now + 60);
        writeText(QDir(dir.path()).filePath(QStringLiteral("stop.lock")),
                  QStringLiteral(
                      "version=1\ngeneration=%1\nmode=week\n"
                      "phase=%2\nupdated_unix=%3\n")
                      .arg(generation, phase, QString::number(now)));

        controller.setDemand(QStringLiteral("ui"), true);
        controller.evaluateNow();
        const QString cancel =
            readFile(QDir(dir.path()).filePath(
                QStringLiteral("stop.cancel")));
        QVERIFY(cancel.contains(QStringLiteral("version=1")));
        QVERIFY(cancel.contains(
            QStringLiteral("generation=") + generation));
        QVERIFY(cancel.contains(QStringLiteral("reason=ui-demand")));
        QVERIFY(readFile(QDir(dir.path() +
            QStringLiteral("/leases"))
                .filePath(QStringLiteral("bolide-powerd-ui.lease")))
            .contains(QStringLiteral("active=1")));
        const QJsonObject state = controller.diagnostics();
        QVERIFY(state.value(
            QStringLiteral("stop_lock_present")).toBool());
        QCOMPARE(state.value(
            QStringLiteral("stop_lock_generation")).toString(),
            generation);
        QCOMPARE(state.value(
            QStringLiteral("stop_lock_phase")).toString(), phase);
        QCOMPARE(state.value(
            QStringLiteral("stop_cancel_generation")).toString(),
            generation);
        QVERIFY(state.value(
            QStringLiteral("stop_cancel_ms")).toDouble() > 0);
    }
}

void TestUserLifecycle::testStaleAndMalformedStopLocksDoNotCancel()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    UserLifecycleController controller(dir.path());
    controller.setActiveProfile(QStringLiteral("week"));
    controller.setDisplayState(QStringLiteral("off"));
    controller.setAlarmPresent(false);
    startWithMce(controller);
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    writeText(QDir(dir.path()).filePath(QStringLiteral("stop.lock")),
              QStringLiteral(
                  "version=1\ngeneration=%1-%2-321\nmode=week\n"
                  "phase=stopping\nupdated_unix=%3\n")
                  .arg(now - 120).arg(now - 60).arg(now - 90));
    controller.setDemand(QStringLiteral("workout"), true);
    controller.evaluateNow();
    QVERIFY(!QFile::exists(
        QDir(dir.path()).filePath(QStringLiteral("stop.cancel"))));
    QCOMPARE(controller.diagnostics()
                 .value(QStringLiteral("stop_decision")).toString(),
             QStringLiteral("stale-lock-veto"));

    writeText(QDir(dir.path()).filePath(QStringLiteral("stop.lock")),
              QStringLiteral("version=1\ngeneration=broken\n"));
    controller.evaluateNow();
    QVERIFY(!QFile::exists(
        QDir(dir.path()).filePath(QStringLiteral("stop.cancel"))));
    QVERIFY(!controller.diagnostics()
                 .value(QStringLiteral("week_safe")).toBool());
    QCOMPARE(controller.diagnostics()
                 .value(QStringLiteral("stop_decision")).toString(),
             QStringLiteral("malformed-lock-veto"));
}

void TestUserLifecycle::testStopInProgressBlocksWeekRequest()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QDir().mkpath(dir.path() + QStringLiteral("/var"));
    writeText(QDir(dir.path() + QStringLiteral("/var"))
                  .filePath(QStringLiteral("stop-in-progress")),
              QStringLiteral(
                  "version=1\ngeneration=1700000000-1700000060-321\n"
                  "mode=week\nphase=stopping\nupdated_unix=1700000000\n"));

    UserLifecycleController controller(dir.path());
    controller.setActiveProfile(QStringLiteral("week"));
    controller.setDisplayState(QStringLiteral("off"));
    controller.setAlarmPresent(false);
    startWithMce(controller);
    controller.evaluateNow();
    const QString request =
        readFile(QDir(dir.path()).filePath(
            QStringLiteral("transaction.request")));
    QVERIFY(!request.contains(QStringLiteral("operation=week-idle")));
    QVERIFY(controller.diagnostics()
                .value(QStringLiteral("stop_in_progress")).toBool());
}

void TestUserLifecycle::testCommittedWeekStartupWaitsForMce()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    writeStatus(dir.path(), QStringLiteral("mode"), QStringLiteral("week"));
    writeStatus(dir.path(), QStringLiteral("applied"), QStringLiteral("off"));
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    const QString generation =
        QStringLiteral("%1-%2-321").arg(now - 90).arg(now + 30);
    const QString alarmGeneration =
        QStringLiteral("alarm-generation-42");
    writeTimedExpectation(
        dir.path(), generation, QStringLiteral("committed"),
        QStringLiteral("off"), alarmGeneration);
    writeDurableAlarmGeneration(dir.path(), alarmGeneration);

    UserLifecycleController controller(dir.path());
    controller.setActiveProfile(QStringLiteral("week"));
    controller.start();
    QVERIFY(controller.m_startupReconstructionPending);
    controller.setDemand(QStringLiteral("ui"), true);
    controller.evaluateNow();
    QVERIFY(!QFile::exists(
        QDir(dir.path() + QStringLiteral("/leases"))
            .filePath(QStringLiteral("bolide-powerd-ui.lease"))));
    QVERIFY(!QFile::exists(
        QDir(dir.path()).filePath(QStringLiteral("stop.cancel"))));
    QVERIFY(!QFile::exists(
        QDir(dir.path()).filePath(
            QStringLiteral("transaction.request"))));
    QVERIFY(!QFile::exists(
        QDir(dir.path()).filePath(
            QStringLiteral("alarm.generation"))));

    controller.finishStartupReconstruction(QStringLiteral("off"), true);
    const QJsonObject state = controller.diagnostics();
    QCOMPARE(state.value(
        QStringLiteral("expected_timed_loss_generation")).toString(),
        generation);
    QCOMPARE(state.value(
        QStringLiteral("alarm_generation")).toString(),
        alarmGeneration);
    QVERIFY(!state.value(
        QStringLiteral("display_on")).toBool());
    QVERIFY(state.value(
        QStringLiteral("alarm_state_preserved_for_week")).toBool());
    QVERIFY(readFile(QDir(dir.path() + QStringLiteral("/leases"))
        .filePath(QStringLiteral("bolide-powerd-alarm.lease")))
        .contains(QStringLiteral("active=0")));
    QCOMPARE(readFile(QDir(dir.path()).filePath(
        QStringLiteral("alarm.generation"))),
        alarmGeneration + QLatin1Char('\n'));
}

void TestUserLifecycle::testCommittedWeekBootGenerationAndExpiry()
{
    QTemporaryDir bootDir;
    QVERIFY(bootDir.isValid());
    writeStatus(bootDir.path(), QStringLiteral("mode"),
                QStringLiteral("week"));
    writeStatus(bootDir.path(), QStringLiteral("applied"),
                QStringLiteral("off"));
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    const QString bootAlarmGeneration =
        QStringLiteral("alarm-boot");
    writeTimedExpectation(
        bootDir.path(),
        QStringLiteral("boot-%1").arg(now - 300),
        QStringLiteral("boot"),
        QStringLiteral("off"), bootAlarmGeneration);
    writeDurableAlarmGeneration(
        bootDir.path(), bootAlarmGeneration);
    UserLifecycleController bootController(bootDir.path());
    bootController.setActiveProfile(QStringLiteral("week"));
    bootController.start();
    QVERIFY(bootController.m_startupReconstructionPending);
    QVERIFY(!QFile::exists(
        QDir(bootDir.path()).filePath(
            QStringLiteral("alarm.generation"))));
    bootController.finishStartupReconstruction(
        QStringLiteral("off"), true);
    const QJsonObject bootState = bootController.diagnostics();
    QVERIFY(bootState.value(
        QStringLiteral("alarm_state_preserved_for_week")).toBool());
    QCOMPARE(bootState.value(
        QStringLiteral("last_request_operation")).toString(),
        QStringLiteral("week-idle"));
    QCOMPARE(readFile(QDir(bootDir.path()).filePath(
        QStringLiteral("alarm.generation"))),
        bootAlarmGeneration + QLatin1Char('\n'));

    QTemporaryDir expiredDir;
    QVERIFY(expiredDir.isValid());
    writeStatus(expiredDir.path(), QStringLiteral("mode"),
                QStringLiteral("week"));
    writeStatus(expiredDir.path(), QStringLiteral("applied"),
                QStringLiteral("off"));
    const QString oldAlarmGeneration =
        QStringLiteral("alarm-old");
    writeTimedExpectation(
        expiredDir.path(),
        QStringLiteral("%1-%2-321")
            .arg(now - 600).arg(now - 60),
        QStringLiteral("committed"),
        QStringLiteral("off"), oldAlarmGeneration);
    writeDurableAlarmGeneration(
        expiredDir.path(), oldAlarmGeneration);
    UserLifecycleController expiredController(expiredDir.path());
    expiredController.setActiveProfile(QStringLiteral("week"));
    expiredController.start();
    QVERIFY(expiredController.m_startupReconstructionPending);
    expiredController.finishStartupReconstruction(
        QStringLiteral("off"), true);
    const QJsonObject state = expiredController.diagnostics();
    QVERIFY(!state.value(QStringLiteral("demands")).toObject()
                 .value(QStringLiteral("alarm")).toBool());
    QVERIFY(state.value(
        QStringLiteral("alarm_state_preserved_for_week")).toBool());
    QVERIFY(state.value(
        QStringLiteral("timed_loss_expected")).toBool());
    QCOMPARE(state.value(
        QStringLiteral("last_request_operation")).toString(),
        QStringLiteral("week-idle"));
}

void TestUserLifecycle::testMceMissingOwnerRetriesThenOff()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    UserLifecycleController controller(dir.path());
    controller.setActiveProfile(QStringLiteral("week"));
    controller.start();
    QVERIFY(controller.m_startupReconstructionPending);
    controller.handleMceDisplayResult(
        QString(), false, true,
        QStringLiteral(
            "org.freedesktop.DBus.Error.ServiceUnknown"));
    QJsonObject state = controller.diagnostics();
    QVERIFY(state.value(
        QStringLiteral("startup_reconstruction_pending")).toBool());
    QVERIFY(state.value(
        QStringLiteral("mce_retry_scheduled")).toBool());
    QCOMPARE(state.value(
        QStringLiteral("mce_retry_count")).toInt(), 1);
    QVERIFY(!QFile::exists(
        QDir(dir.path() + QStringLiteral("/leases"))
            .filePath(QStringLiteral("bolide-powerd-alarm.lease"))));
    QVERIFY(!QFile::exists(
        QDir(dir.path()).filePath(
            QStringLiteral("transaction.request"))));

    controller.handleMceDisplayResult(
        QStringLiteral("off"), true, false, QString());
    state = controller.diagnostics();
    QVERIFY(!state.value(
        QStringLiteral("startup_reconstruction_pending")).toBool());
    QVERIFY(!state.value(
        QStringLiteral("mce_retry_scheduled")).toBool());
    QCOMPARE(state.value(
        QStringLiteral("mce_reconstruction_state")).toString(),
        QStringLiteral("display-off"));
    QVERIFY(!state.value(QStringLiteral("display_on")).toBool());
}

void TestUserLifecycle::testMceMissingOwnerTimeoutFailsSafe()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    UserLifecycleController controller(dir.path());
    controller.setActiveProfile(QStringLiteral("week"));
    controller.start();
    controller.m_mceQueryAttempts =
        UserLifecycleController::MCE_MAX_QUERY_ATTEMPTS;
    controller.handleMceDisplayResult(
        QString(), false, true,
        QStringLiteral(
            "org.freedesktop.DBus.Error.ServiceUnknown"));
    const QJsonObject state = controller.diagnostics();
    QVERIFY(!state.value(
        QStringLiteral("startup_reconstruction_pending")).toBool());
    QCOMPARE(state.value(
        QStringLiteral("mce_reconstruction_state")).toString(),
        QStringLiteral("mce-owner-unavailable-timeout"));
    QVERIFY(state.value(QStringLiteral("display_on")).toBool());
    QVERIFY(state.value(QStringLiteral("demands")).toObject()
                .value(QStringLiteral("ui")).toBool());
    QVERIFY(state.value(QStringLiteral("demands")).toObject()
                .value(QStringLiteral("alarm")).toBool());
    QVERIFY(readFile(
        QDir(dir.path() + QStringLiteral("/leases"))
            .filePath(QStringLiteral("bolide-powerd-ui.lease")))
        .contains(QStringLiteral("active=1")));
    QCOMPARE(state.value(
        QStringLiteral("last_request_operation")).toString(),
        QStringLiteral("compat"));
}

void TestUserLifecycle::testCommittedWeekDisplayOnFailsSafe()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    writeStatus(dir.path(), QStringLiteral("mode"), QStringLiteral("week"));
    writeStatus(dir.path(), QStringLiteral("applied"), QStringLiteral("off"));
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    const QString generation =
        QStringLiteral("%1-%2-456").arg(now - 30).arg(now + 30);
    const QString alarmGeneration =
        QStringLiteral("alarm-display-on");
    writeTimedExpectation(
        dir.path(), generation, QStringLiteral("committed"),
        QStringLiteral("off"), alarmGeneration);
    writeDurableAlarmGeneration(dir.path(), alarmGeneration);

    UserLifecycleController controller(dir.path());
    controller.setActiveProfile(QStringLiteral("week"));
    controller.start();
    QVERIFY(controller.m_startupReconstructionPending);
    controller.finishStartupReconstruction(QStringLiteral("on"), true);
    const QJsonObject state = controller.diagnostics();
    QVERIFY(state.value(QStringLiteral("display_on")).toBool());
    QVERIFY(state.value(QStringLiteral("demands")).toObject()
                .value(QStringLiteral("ui")).toBool());
    QVERIFY(state.value(QStringLiteral("demands")).toObject()
                .value(QStringLiteral("alarm")).toBool());
    QVERIFY(!state.value(
        QStringLiteral("alarm_state_preserved_for_week")).toBool());
    QCOMPARE(state.value(
        QStringLiteral("last_request_operation")).toString(),
        QStringLiteral("compat"));
}

void TestUserLifecycle::testMissingCommittedEvidenceFailsSafe()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    writeStatus(dir.path(), QStringLiteral("mode"),
                QStringLiteral("week"));
    writeStatus(dir.path(), QStringLiteral("applied"),
                QStringLiteral("off"));
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    writeTimedExpectation(
        dir.path(),
        QStringLiteral("boot-%1").arg(now),
        QStringLiteral("boot"),
        QStringLiteral("off"),
        QStringLiteral("alarm-without-durable"));
    UserLifecycleController controller(dir.path());
    controller.setActiveProfile(QStringLiteral("week"));
    controller.start();
    QVERIFY(controller.m_startupReconstructionPending);
    controller.finishStartupReconstruction(
        QStringLiteral("off"), true);
    const QJsonObject state = controller.diagnostics();
    QVERIFY(state.value(QStringLiteral("demands")).toObject()
                .value(QStringLiteral("alarm")).toBool());
    QVERIFY(!state.value(QStringLiteral("display_on")).toBool());
    QVERIFY(!state.value(
        QStringLiteral("timed_loss_expected")).toBool());
    QCOMPARE(state.value(
        QStringLiteral("last_request_operation")).toString(),
        QStringLiteral("compat"));
}

void TestUserLifecycle::testInvalidCommittedEvidenceFailsSafe()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    writeStatus(dir.path(), QStringLiteral("mode"), QStringLiteral("week"));
    writeStatus(dir.path(), QStringLiteral("applied"), QStringLiteral("off"));
    const QString invalidAlarmGeneration =
        QStringLiteral("alarm-invalid");
    writeTimedExpectation(
        dir.path(), QStringLiteral("broken"),
        QStringLiteral("committed"),
        QStringLiteral("off"), invalidAlarmGeneration);
    writeDurableAlarmGeneration(
        dir.path(), invalidAlarmGeneration);

    UserLifecycleController controller(dir.path());
    controller.setActiveProfile(QStringLiteral("week"));
    controller.start();
    QVERIFY(controller.m_startupReconstructionPending);
    controller.finishStartupReconstruction(
        QStringLiteral("off"), true);
    const QJsonObject state = controller.diagnostics();
    QVERIFY(state.value(QStringLiteral("demands")).toObject()
                .value(QStringLiteral("alarm")).toBool());
    QVERIFY(!state.value(
        QStringLiteral("timed_loss_expected")).toBool());

    QTemporaryDir mismatchDir;
    QVERIFY(mismatchDir.isValid());
    writeStatus(mismatchDir.path(), QStringLiteral("mode"),
                QStringLiteral("week"));
    writeStatus(mismatchDir.path(), QStringLiteral("applied"),
                QStringLiteral("off"));
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    const QString mismatchAlarmGeneration =
        QStringLiteral("alarm-mismatch");
    writeTimedExpectation(
        mismatchDir.path(),
        QStringLiteral("%1-%2-111")
            .arg(now - 30).arg(now + 30),
        QStringLiteral("committed"),
        QStringLiteral("off"), mismatchAlarmGeneration);
    writeDurableAlarmGeneration(
        mismatchDir.path(), mismatchAlarmGeneration);
    writeText(QDir(mismatchDir.path()).filePath(
                  QStringLiteral("stop.lock")),
              QStringLiteral(
                  "version=1\ngeneration=%1-%2-222\n"
                  "mode=week\nphase=checking\nupdated_unix=%3\n")
                  .arg(now - 30)
                  .arg(now + 30)
                  .arg(now));

    UserLifecycleController mismatchController(mismatchDir.path());
    mismatchController.setActiveProfile(QStringLiteral("week"));
    mismatchController.start();
    QVERIFY(mismatchController.m_startupReconstructionPending);
    mismatchController.finishStartupReconstruction(
        QStringLiteral("off"), true);
    QVERIFY(!mismatchController.diagnostics().value(
        QStringLiteral("timed_loss_expected")).toBool());

    QTemporaryDir alarmMismatchDir;
    QVERIFY(alarmMismatchDir.isValid());
    writeStatus(alarmMismatchDir.path(), QStringLiteral("mode"),
                QStringLiteral("week"));
    writeStatus(alarmMismatchDir.path(), QStringLiteral("applied"),
                QStringLiteral("off"));
    writeTimedExpectation(
        alarmMismatchDir.path(),
        QStringLiteral("boot-%1").arg(now),
        QStringLiteral("boot"),
        QStringLiteral("off"),
        QStringLiteral("alarm-marker"));
    writeDurableAlarmGeneration(
        alarmMismatchDir.path(),
        QStringLiteral("alarm-durable"));
    UserLifecycleController alarmMismatchController(
        alarmMismatchDir.path());
    alarmMismatchController.setActiveProfile(QStringLiteral("week"));
    alarmMismatchController.start();
    QVERIFY(alarmMismatchController.m_startupReconstructionPending);
    alarmMismatchController.finishStartupReconstruction(
        QStringLiteral("off"), true);
    const QJsonObject alarmMismatchState =
        alarmMismatchController.diagnostics();
    QVERIFY(!alarmMismatchState.value(
        QStringLiteral("alarm_state_preserved_for_week")).toBool());
    QVERIFY(alarmMismatchState.value(
        QStringLiteral("demands")).toObject()
            .value(QStringLiteral("alarm")).toBool());
    QCOMPARE(alarmMismatchState.value(
        QStringLiteral("last_request_operation")).toString(),
        QStringLiteral("compat"));

    QTemporaryDir disappearingDir;
    QVERIFY(disappearingDir.isValid());
    writeStatus(disappearingDir.path(), QStringLiteral("mode"),
                QStringLiteral("week"));
    writeStatus(disappearingDir.path(), QStringLiteral("applied"),
                QStringLiteral("off"));
    const QString disappearingAlarmGeneration =
        QStringLiteral("alarm-disappearing");
    writeTimedExpectation(
        disappearingDir.path(),
        QStringLiteral("%1-%2-333")
            .arg(now - 30).arg(now + 30),
        QStringLiteral("committed"),
        QStringLiteral("off"), disappearingAlarmGeneration);
    const QString alarmGenerationPath =
        durableAlarmGenerationPath(disappearingDir.path());
    writeDurableAlarmGeneration(
        disappearingDir.path(), disappearingAlarmGeneration);
    UserLifecycleController disappearingController(
        disappearingDir.path());
    disappearingController.setActiveProfile(QStringLiteral("week"));
    disappearingController.start();
    QVERIFY(disappearingController.m_startupReconstructionPending);
    QVERIFY(QFile::remove(alarmGenerationPath));
    disappearingController.finishStartupReconstruction(
        QStringLiteral("off"), true);
    const QJsonObject disappearingState =
        disappearingController.diagnostics();
    QVERIFY(!disappearingState.value(
        QStringLiteral("alarm_state_preserved_for_week")).toBool());
    QVERIFY(disappearingState.value(QStringLiteral("demands")).toObject()
                .value(QStringLiteral("alarm")).toBool());
    QCOMPARE(disappearingState.value(
        QStringLiteral("last_request_operation")).toString(),
        QStringLiteral("compat"));
}

QTEST_MAIN(TestUserLifecycle)
#include "tst_userlifecycle.moc"
