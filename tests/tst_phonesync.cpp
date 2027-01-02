// The phone sync's lifecycle in powerd, with a fake subsystem helper and a
// fake sync service.

#include "bluetoothactivity.h"
#include "buscaller.h"
#include "pairingwindow.h"
#include "phonesearch.h"
#include "phonesync.h"
#include "radioidlewatch.h"
#include "radiocontroller.h"
#include "subsystemcontroller.h"
#include "userlifecyclecontroller.h"

#include <QDBusConnectionInterface>
#include <QDBusVirtualObject>
#include <QJsonArray>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#include <future>

#include <memory>

namespace {

const QString kBluetooth = QStringLiteral("bluetooth");
const QString kSyncd = QStringLiteral(":1.5");

class FakeRunner : public SubsystemCommandRunner
{
public:
    Result run(const QString &, const QStringList &arguments, int) override
    {
        Result result;
        result.success = true;
        result.exitCode = 0;
        QString subsystem = arguments.value(arguments.size() - 1);
        subsystem.remove(QStringLiteral("bolide-subsystem@"));
        subsystem.remove(QStringLiteral(".service"));
        if (arguments.contains(QStringLiteral("start")) ||
            arguments.contains(QStringLiteral("restart"))) {
            if (subsystem != broken)
                active << subsystem;
        }
        if (arguments.contains(QStringLiteral("stop")))
            active.remove(subsystem);
        const bool on = active.contains(subsystem);
        const bool touch = subsystem == QLatin1String("touch");
        const QString state =
            on ? QStringLiteral("active") : QStringLiteral("inactive");
        const QString reason = !touch ? QStringLiteral("ready")
            : on ? QStringLiteral("easy-wake-ready")
                 : QStringLiteral("consumers-stopped-hardware-stopped");
        const QString hardwareReason = !touch ? reason
            : on ? QStringLiteral("easy-wake-enabled")
                 : QStringLiteral("stopped");
        result.output = QStringLiteral("%1 %2 %3\nhardware-%1 %2 %4")
                            .arg(subsystem, state, reason, hardwareReason);
        return result;
    }

    QSet<QString> active;
    QString broken;
};

} // namespace

class TestPhoneSync : public QObject
{
    Q_OBJECT

private slots:
    void init();
    void cleanup();

    void testScheduledSyncTurnsBluetoothOffAgain();
    void testBluetoothStaysOnForTheUser_data();
    void testBluetoothStaysOnForTheUser();
    void testAnotherOwnerKeepsBluetooth();
    void testAirplaneMode();
    void testSecondRequestJoins();
    void testBluetoothAloneNeedsAKnownPhone();
    void testSilentServiceIsStopped();
    void testBluetoothLostDuringSync();
    void testServiceDies_data();
    void testServiceDies();
    void testBluetoothDoesNotStart();
    void testOnlyTheServiceIsListenedTo();
    void testTermsSayWhoOpenedBluetooth();
    void testWifiSyncWindowIsLeftAlone();
    void testWakeLockLastsForTheSync();
    void testResultIsKept();
    void testInstantIdleCostsNothing();
    void testLeavingInstantReleasesBluetooth();
    void testHeadphonesOutlastInstant_data();
    void testHeadphonesOutlastInstant();
    void testPhonesLeftConnectedHoldNothing_data();
    void testPhonesLeftConnectedHoldNothing();
    void testUnclearActivityIsAskedAgain_data();
    void testUnclearActivityIsAskedAgain();
    void testInstantHoldsOnlyForTraffic();
    void testInstantYields_data();
    void testInstantYields();
    void testOffSlotOutlastsAirplaneMode();
    void testInstantGivesUpUntilTheWatchIsUsed();
    void testInstantMakesWayForPairing();
    void testPairingEndsAnotherSync();
    void testPairingAlwaysEnds_data();
    void testPairingAlwaysEnds();
    void testCanceledBeforeTheOldSyncEnded();
    void testInstantTellsOfHealthData();
    void testWhoIsCalling();
    void testPairingWindow();
    void testPairingWindowThatDoesNotClose();
    void testPairingWindowThatDoesNotOpen();
    void testEasyToFindOnlyWhileNeeded();
    void testSearchIntervals();
    void testInstantEndsAProfileWindow();
    void testScheduleInWeek_data();
    void testScheduleInWeek();

private:
    void create();
    void finish(const QString &result)
    {
        m_sync->finish(kSyncd, result, {QStringLiteral("link")});
        if (!m_sync->servedBy(kSyncd))
            endService();
    }
    void goLive();
    // The unit has ended, as systemctl reports it.
    void endService();
    bool value(const char *key) const
    {
        return m_sync->toJson().value(QLatin1String(key)).toBool();
    }
    bool bluetoothRequested() const;
    QString last() const;
    QString paused() const
    {
        return m_sync->toJson().value(QStringLiteral("paused")).toString();
    }
    QString written(const char *name) const;

    std::unique_ptr<QTemporaryDir> m_dir;
    FakeRunner m_runner;
    std::unique_ptr<SubsystemController> m_subsystems;
    std::unique_ptr<RadioController> m_radios;
    std::unique_ptr<PhoneSync> m_sync;
    QStringList m_service;
    int m_pairingsEnded = 0;
    // The limit of each, or -1 for rarely.
    QList<int> m_searches;
    bool m_fastPhone = false;
    int m_pairingSeconds = 0;
    std::function<void()> m_pairingFailed;
    bool m_slowToStop = false;
    int m_probes = 0;
    std::function<void()> m_serviceEnded;
    HelperProbe::Activity m_activity = HelperProbe::Activity::Idle;
    std::function<void()> m_answerProbe;
    bool m_holdProbe = false;
};

void TestPhoneSync::init()
{
    m_dir.reset(new QTemporaryDir);
    for (const char *name : {"wake_lock", "wake_unlock"}) {
        QFile file(m_dir->filePath(QLatin1String(name)));
        QVERIFY(file.open(QIODevice::WriteOnly));
    }
    m_runner.active.clear();
    m_runner.broken.clear();
    m_activity = HelperProbe::Activity::Idle;
    m_holdProbe = false;
    create();
}

void TestPhoneSync::cleanup()
{
    m_sync.reset();
    m_radios.reset();
    m_subsystems.reset();
}

void TestPhoneSync::create()
{
    cleanup();
    m_service.clear();
    m_pairingsEnded = 0;
    m_searches.clear();
    m_slowToStop = false;
    m_probes = 0;
    m_subsystems.reset(new SubsystemController(&m_runner));
    m_radios.reset(new RadioController(m_subsystems.get()));
    m_sync.reset(new PhoneSync(m_radios.get(), m_subsystems.get(),
                               m_dir->filePath("phone-sync.json")));
    m_sync->setService({
        [this](std::function<void()> ended) {
            m_service << QStringLiteral("start");
            m_serviceEnded = ended;
        },
        [this] {
            m_service << QStringLiteral("stop");
            if (!m_slowToStop)
                QTimer::singleShot(0, m_sync.get(), [this] { endService(); });
        },
        [this](int seconds, std::function<void()> failed) {
            m_pairingSeconds = seconds;
            m_pairingFailed = failed;
        },
        [this] { ++m_pairingsEnded; },
        [this](bool often, int limitMs) {
            m_searches << (often ? limitMs : -1);
        },
        [this](bool may) { m_fastPhone = may; }});
    m_sync->setProbe([this](std::function<void(HelperProbe::Activity)> report) {
        ++m_probes;
        m_answerProbe = [this, report] { report(m_activity); };
        if (!m_holdProbe)
            m_answerProbe();
    });
    m_sync->setWakeLockDirectory(m_dir->path());
}

bool TestPhoneSync::bluetoothRequested() const
{
    return m_subsystems->isActive(kBluetooth);
}

QString TestPhoneSync::last() const
{
    return m_sync->toJson().value(QStringLiteral("last_result")).toString();
}

QString TestPhoneSync::written(const char *name) const
{
    QFile file(m_dir->filePath(QLatin1String(name)));
    file.open(QIODevice::ReadOnly);
    return QString::fromLatin1(file.readAll());
}

void TestPhoneSync::testScheduledSyncTurnsBluetoothOffAgain()
{
    QSignalSpy finished(m_sync.get(), &PhoneSync::finished);
    QCOMPARE(m_sync->request(QStringLiteral("scheduled")),
             QStringLiteral("started"));
    QTRY_COMPARE(m_service, QStringList{QStringLiteral("start")});
    QCOMPARE(m_sync->begin(kSyncd)
                 .value(QStringLiteral("reason")).toString(),
             QStringLiteral("scheduled"));
    QVERIFY(m_sync->active());
    finish(QStringLiteral("synced"));
    QTRY_COMPARE(finished.count(), 1);
    QVERIFY(!m_radios->bleRequested());
    QTRY_VERIFY(!bluetoothRequested());
    QVERIFY(!m_sync->active());
    QCOMPARE(last(), QStringLiteral("synced"));
    // A late word changes nothing.
    finish(QStringLiteral("failed"));
    QCOMPARE(last(), QStringLiteral("synced"));
    QCOMPARE(m_service, QStringList{QStringLiteral("start")});
}

void TestPhoneSync::testBluetoothStaysOnForTheUser_data()
{
    QTest::addColumn<QString>("when");
    QTest::newRow("on before") << "before";
    QTest::newRow("switched on during") << "during";
    QTest::newRow("headphones connected") << "headphones";
}

void TestPhoneSync::testBluetoothStaysOnForTheUser()
{
    QFETCH(QString, when);
    const bool before = when == QLatin1String("before");
    if (before) {
        QVERIFY(m_radios->setBleState(true));
        QTRY_VERIFY(bluetoothRequested());
    }
    if (when == QLatin1String("headphones"))
        m_activity = HelperProbe::Activity::Active;
    QCOMPARE(m_sync->request(QStringLiteral("manual")),
             before ? QStringLiteral("already_on") : QStringLiteral("started"));
    QTRY_COMPARE(m_service.size(), 1);
    m_sync->begin(kSyncd);
    if (when == QLatin1String("during"))
        QVERIFY(m_radios->setBleState(true));
    finish(QStringLiteral("synced"));
    QTest::qWait(50);
    QVERIFY(!m_sync->active());
    QVERIFY(bluetoothRequested());
    // From now on it is the idle shutdown's.
    QVERIFY(m_radios->bleRequested());
}

void TestPhoneSync::testAnotherOwnerKeepsBluetooth()
{
    m_sync->request(QStringLiteral("scheduled"));
    QTRY_COMPARE(m_service.size(), 1);
    QVERIFY(m_subsystems->setRequirements(
        QStringLiteral("heart-rate-strap"), {kBluetooth},
        QStringLiteral("workout")));
    m_sync->begin(kSyncd);
    finish(QStringLiteral("synced"));
    QTest::qWait(50);
    QVERIFY(bluetoothRequested());
}

void TestPhoneSync::testAirplaneMode()
{
    QVERIFY(m_radios->setAirplaneMode(true));
    QCOMPARE(m_sync->request(QStringLiteral("scheduled")),
             QStringLiteral("airplane"));
    QVERIFY(!m_sync->active());
    QVERIFY(m_service.isEmpty());
}

void TestPhoneSync::testSecondRequestJoins()
{
    m_sync->request(QStringLiteral("scheduled"));
    QCOMPARE(m_sync->request(QStringLiteral("manual")),
             QStringLiteral("running"));
    QTRY_COMPARE(m_service.size(), 1);
}

void TestPhoneSync::testBluetoothAloneNeedsAKnownPhone()
{
    QVERIFY(m_radios->setBleState(true));
    QTRY_VERIFY(bluetoothRequested());
    QTest::qWait(20);
    QVERIFY(m_service.isEmpty());
    QVERIFY(m_radios->setBleState(false));
    QTRY_VERIFY(!bluetoothRequested());

    m_sync->request(QStringLiteral("manual"));
    QTRY_COMPARE(m_service.size(), 1);
    m_sync->begin(kSyncd);
    finish(QStringLiteral("synced"));
    QTRY_VERIFY(!bluetoothRequested());

    QVERIFY(m_radios->setBleState(true));
    QTRY_COMPARE(m_service.size(), 2);
    QCOMPARE(m_sync->begin(kSyncd)
                 .value(QStringLiteral("reason")).toString(),
             kBluetooth);
}

void TestPhoneSync::testSilentServiceIsStopped()
{
    PhoneSync::Timing timing;
    timing.beginMs = 50;
    m_sync->setTiming(timing);
    m_sync->request(QStringLiteral("scheduled"));
    QTRY_COMPARE(m_service, (QStringList{QStringLiteral("start"),
                                         QStringLiteral("stop")}));
    QCOMPARE(last(), QStringLiteral("failed"));
    QTRY_VERIFY(!bluetoothRequested());
}

void TestPhoneSync::testBluetoothLostDuringSync()
{
    m_sync->request(QStringLiteral("scheduled"));
    QTRY_COMPARE(m_service.size(), 1);
    m_sync->begin(kSyncd);
    QVERIFY(m_radios->setAirplaneMode(true));
    endService();
    QTRY_VERIFY(!m_sync->active());
    QCOMPARE(last(), QStringLiteral("failed"));
    QTRY_VERIFY(!bluetoothRequested());
}

void TestPhoneSync::testServiceDies_data()
{
    QTest::addColumn<bool>("begun");
    QTest::newRow("cannot start") << false;
    QTest::newRow("crashes") << true;
}

void TestPhoneSync::testServiceDies()
{
    QFETCH(bool, begun);
    m_sync->request(QStringLiteral("scheduled"));
    QTRY_COMPARE(m_service.size(), 1);
    if (begun)
        m_sync->begin(kSyncd);
    const auto earlier = m_serviceEnded;
    earlier();
    QCOMPARE(last(), QStringLiteral("failed"));
    QTRY_VERIFY(!bluetoothRequested());
    QVERIFY(!m_sync->active());
    // It is not started again until the next sync, which the old one's end
    // does not touch.
    QCOMPARE(m_service.size(), 1);
    m_sync->request(QStringLiteral("scheduled"));
    QTRY_COMPARE(m_service.size(), 2);
    earlier();
    QVERIFY(m_sync->active());
}

void TestPhoneSync::testBluetoothDoesNotStart()
{
    m_runner.broken = kBluetooth;
    m_sync->request(QStringLiteral("manual"));
    QTRY_COMPARE(last(), QStringLiteral("failed"));
    QVERIFY(!m_sync->active());
    QVERIFY(m_service.isEmpty());
    QVERIFY(!m_subsystems->isRequiredByOther(kBluetooth, {}));
}

void TestPhoneSync::testOnlyTheServiceIsListenedTo()
{
    const QString stranger = QStringLiteral(":1.9");
    QVERIFY(m_sync->begin(stranger).isEmpty());
    QVERIFY(!m_sync->active());
    m_sync->request(QStringLiteral("manual"));
    QTRY_COMPARE(m_service.size(), 1);
    QVERIFY(!m_sync->servedBy(kSyncd));
    QVERIFY(!m_sync->begin(kSyncd).isEmpty());
    QVERIFY(m_sync->servedBy(kSyncd));
    QVERIFY(m_sync->begin(stranger).isEmpty());
    QVERIFY(m_sync->servedBy(kSyncd));
    m_sync->finish(stranger, QStringLiteral("synced"), {});
    QVERIFY(m_sync->active());
    finish(QStringLiteral("what an odd result"));
    QCOMPARE(last(), QStringLiteral("failed"));
    QVERIFY(!m_sync->servedBy(kSyncd));
}

void TestPhoneSync::testTermsSayWhoOpenedBluetooth()
{
    const QString opened = QStringLiteral("opened");
    m_sync->request(QStringLiteral("scheduled"));
    QTRY_COMPARE(m_service.size(), 1);
    QVERIFY(m_sync->begin(kSyncd).value(opened).toBool());
    finish(QStringLiteral("synced"));
    QTRY_VERIFY(!m_sync->active());
    QVERIFY(m_radios->setBleState(true));
    QTRY_COMPARE(m_service.size(), 2);
    QVERIFY(!m_sync->begin(kSyncd).value(opened).toBool(true));
    // The user's to switch off, also during the sync that came with it.
    QVERIFY(m_radios->setBleState(false));
    QTRY_VERIFY(!bluetoothRequested());
    QCOMPARE(last(), QStringLiteral("failed"));
}

void TestPhoneSync::testWifiSyncWindowIsLeftAlone()
{
    RadioConfig config;
    config.wifi.state = RadioState::On;
    config.wifi.sync_mode = SyncMode::Interval;
    config.wifi.interval_hours = 1;
    config.wifi.max_duration_minutes = 5;
    QVERIFY(m_radios->applyConfig(config));
    QVERIFY(QMetaObject::invokeMethod(m_radios.get(), "onSyncTimer",
                                      Qt::DirectConnection));
    QTRY_VERIFY(m_subsystems->isActive(QStringLiteral("wifi")));
    m_sync->request(QStringLiteral("scheduled"));
    QTRY_COMPARE(m_service.size(), 1);
    m_sync->begin(kSyncd);
    finish(QStringLiteral("synced"));
    QTRY_VERIFY(!bluetoothRequested());
    QTest::qWait(20);
    QVERIFY(m_subsystems->isActive(QStringLiteral("wifi")));
    QVERIFY(m_radios->diagnostics()
                .value(QStringLiteral("sync_window_active")).toBool());
}

void TestPhoneSync::testWakeLockLastsForTheSync()
{
    m_sync->request(QStringLiteral("scheduled"));
    QVERIFY(written("wake_lock").startsWith(
        QStringLiteral("bolide_phone_sync ")));
    QVERIFY(written("wake_unlock").isEmpty());
    QTRY_COMPARE(m_service.size(), 1);
    m_sync->begin(kSyncd);
    QVERIFY(written("wake_unlock").isEmpty());
    // Until Bluetooth is off again.
    m_holdProbe = true;
    finish(QStringLiteral("no_phone"));
    QVERIFY(bluetoothRequested());
    QVERIFY(m_sync->active());
    QVERIFY(written("wake_unlock").isEmpty());
    QTRY_COMPARE(m_probes, 1);
    m_answerProbe();
    QTRY_VERIFY(!bluetoothRequested());
    QVERIFY(!m_sync->active());
    QVERIFY(written("wake_unlock").startsWith(
        QStringLiteral("bolide_phone_sync")));
}

void TestPhoneSync::testScheduleInWeek_data()
{
    QTest::addColumn<QString>("session");
    QTest::addColumn<bool>("otherLease");
    QTest::addColumn<QString>("ending");
    QTest::newRow("running") << "running" << false << "synced";
    QTest::newRow("stopped") << "stopped" << false << "synced";
    QTest::newRow("being stopped") << "stopping" << false << "synced";
    QTest::newRow("another lease") << "stopped" << true << "synced";
    QTest::newRow("no phone") << "stopped" << false << "no_phone";
    QTest::newRow("service dies") << "stopped" << false << "crash";
    QTest::newRow("no Bluetooth") << "stopped" << false << "broken";
}

void TestPhoneSync::testScheduleInWeek()
{
    QFETCH(QString, session);
    QFETCH(bool, otherLease);
    QFETCH(QString, ending);
    const QDir state(m_dir->filePath("lifecycle"));
    QVERIFY(state.mkpath(QStringLiteral("leases")));
    const auto write = [&state](const char *name, const QString &text) {
        QFile file(state.filePath(QLatin1String(name)));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(text.toUtf8());
    };
    const auto read = [&state](const char *name) {
        QFile file(state.filePath(QLatin1String(name)));
        file.open(QIODevice::ReadOnly);
        return QString::fromUtf8(file.readAll());
    };
    UserLifecycleController lifecycle(state.path());
    lifecycle.setActiveProfile(QStringLiteral("week"));
    lifecycle.setAlarmPresent(false);
    lifecycle.start();
    const bool running = session == QLatin1String("running");
    write("mode", running ? QStringLiteral("compat") : QStringLiteral("week"));
    write("applied", running ? QStringLiteral("unchanged")
                             : QStringLiteral("off"));
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    const QString lease = QStringLiteral(
        "version=1\nowner=other\nkind=settings\nactive=1\n"
        "expires_unix=%1\n").arg(now + 60);
    // A running session is not to be stopped before the sync begins.
    if (running)
        write("leases/other.lease", lease);
    lifecycle.setDisplayState(QStringLiteral("off"));
    QVERIFY(read("transaction.request").isEmpty());
    QFile::remove(state.filePath("leases/other.lease"));
    const QString generation = QStringLiteral("%1-%2-7").arg(now).arg(now + 60);
    if (session == QLatin1String("stopping"))
        write("stop.lock", QStringLiteral(
            "version=1\ngeneration=%1\nmode=week\nphase=stopping\n"
            "updated_unix=%2\n").arg(generation).arg(now));
    if (otherLease)
        write("leases/other.lease", lease);

    const auto demanded = [&lifecycle] {
        return lifecycle.diagnostics().value(QStringLiteral("demands"))
            .toObject().value(QStringLiteral("sync")).toBool();
    };
    // As main() does.
    connect(m_sync.get(), &PhoneSync::changed, &lifecycle, [&] {
        lifecycle.setDemand(QStringLiteral("sync"), m_sync->active());
    });
    if (ending == QLatin1String("broken"))
        m_runner.broken = kBluetooth;
    QCOMPARE(m_sync->request(QStringLiteral("scheduled")),
             QStringLiteral("started"));
    QVERIFY(demanded());
    lifecycle.evaluateNow();
    if (session == QLatin1String("stopping")) {
        QVERIFY(read("stop.cancel").contains(generation));
        QVERIFY(QFile::remove(state.filePath("stop.lock")));
    } else if (!running) {
        const QString request = read("transaction.request");
        QVERIFY(request.contains(QStringLiteral("operation=compat\n")));
        QVERIFY(request.contains(QStringLiteral("display=preserve\n")));
    }
    // Brought back, with or without timed.
    write("mode", QStringLiteral("compat"));
    write("applied", QStringLiteral("unchanged"));
    QFile::remove(state.filePath("transaction.request"));

    if (ending != QLatin1String("broken")) {
        QTRY_COMPARE(m_service, QStringList{QStringLiteral("start")});
        lifecycle.setAlarmPresent(false);
        lifecycle.evaluateNow();
        QVERIFY(read("transaction.request").isEmpty());
        m_sync->begin(kSyncd);
        if (ending == QLatin1String("crash"))
            m_serviceEnded();
        else
            finish(ending);
    }
    QTRY_VERIFY(!m_sync->active());
    QVERIFY(!demanded());
    lifecycle.setAlarmPresent(false);
    lifecycle.evaluateNow();
    QCOMPARE(read("transaction.request")
                 .contains(QStringLiteral("operation=week-idle\n")),
             !otherLease);
    m_sync->disconnect(&lifecycle);
}

void TestPhoneSync::testResultIsKept()
{
    m_sync->request(QStringLiteral("manual"));
    QTRY_COMPARE(m_service.size(), 1);
    m_sync->begin(kSyncd);
    finish(QStringLiteral("synced"));
    QTRY_VERIFY(!m_sync->active());
    const QJsonObject before = m_sync->toJson();
    create();
    QCOMPARE(m_sync->toJson(), before);
    QVERIFY(before.value(QStringLiteral("phone_known")).toBool());

    // A sync that fails does not touch the time of the last good one.
    QTest::qWait(5);
    m_sync->request(QStringLiteral("manual"));
    QTRY_COMPARE(m_service.size(), 1);
    m_sync->begin(kSyncd);
    finish(QStringLiteral("no_phone"));
    const QJsonObject after = m_sync->toJson();
    QCOMPARE(after.value(QStringLiteral("last_synced_ms")),
             before.value(QStringLiteral("last_synced_ms")));
    QVERIFY(after.value(QStringLiteral("last_ms")).toDouble() >
            before.value(QStringLiteral("last_ms")).toDouble());
}

void TestPhoneSync::goLive()
{
    m_sync->setLive(true);
    QTRY_COMPARE(m_service, QStringList{QStringLiteral("start")});
    QVERIFY(m_sync->begin(kSyncd).value(QStringLiteral("live")).toBool());
}

void TestPhoneSync::endService()
{
    const auto ended = m_serviceEnded;
    ended();
}

void TestPhoneSync::testInstantIdleCostsNothing()
{
    goLive();
    QVERIFY(m_sync->active());
    // A batch is done; the sync is not.
    finish(QStringLiteral("synced"));
    QCOMPARE(last(), QStringLiteral("synced"));
    QVERIFY(!QFile::exists(m_dir->filePath("phone-sync.json")));
    QTRY_VERIFY(!m_sync->active());
    QVERIFY(!written("wake_unlock").isEmpty());
    // Bluetooth is on, and the switch in the settings says so, but nothing
    // wants the session for it. BAND goes by that.
    QVERIFY(bluetoothRequested());
    QVERIFY(m_radios->bleRequested());
    QVERIFY(!m_radios->bleNeedsSession());
    QVERIFY(!m_subsystems->isRequiredByOther(
        kBluetooth, {QStringLiteral("phone-sync")}));
    QVERIFY(m_radios->setBleState(true));
    QVERIFY(!m_radios->bleNeedsSession());
    QVERIFY(m_subsystems->requestRequirements(
        QStringLiteral("heart-rate-strap"), {kBluetooth},
        QStringLiteral("workout")));
    QVERIFY(m_radios->bleNeedsSession());

    QVERIFY(m_sync->servedBy(kSyncd));
    QCOMPARE(m_sync->request(QStringLiteral("scheduled")),
             QStringLiteral("running"));
    QCOMPARE(m_service.size(), 1);
}

void TestPhoneSync::testLeavingInstantReleasesBluetooth()
{
    m_slowToStop = true;
    goLive();
    m_sync->setLive(false);
    QCOMPARE(m_service.last(), QStringLiteral("stop"));
    QVERIFY(!m_sync->servedBy(kSyncd));
    // The phone is still connected, so it is too early to ask.
    QTest::qWait(20);
    QCOMPARE(m_probes, 0);
    endService();
    QTRY_VERIFY(!bluetoothRequested());
    QVERIFY(!m_radios->bleRequested());
    QVERIFY(!m_sync->active());
    QCOMPARE(m_service.size(), 2);
    QCOMPARE(paused(), QString());
    QVERIFY(QFile::exists(m_dir->filePath("phone-sync.json")));

    // What the user has asked for stays.
    QVERIFY(m_radios->setBleState(true));
    QTRY_VERIFY(bluetoothRequested());
    m_service.clear();
    goLive();
    m_sync->setLive(false);
    endService();
    QTest::qWait(50);
    QVERIFY(bluetoothRequested());
    QVERIFY(m_radios->bleNeedsSession());
}

void TestPhoneSync::testHeadphonesOutlastInstant_data()
{
    QTest::addColumn<QString>("how");
    QTest::newRow("left") << "left";
    QTest::newRow("low battery") << "low_battery";
    QTest::newRow("gave up") << "failed";
}

void TestPhoneSync::testHeadphonesOutlastInstant()
{
    QFETCH(QString, how);
    m_activity = HelperProbe::Activity::Active;
    RadioIdleWatch &idle = m_radios->bleIdle();
    idle.setTimeoutMs(50);
    idle.setPollMs(10);
    idle.setProbe([this](RadioIdleWatch::Report report) {
        report(m_activity);
    });
    goLive();
    if (how == QLatin1String("left")) {
        m_sync->setLive(false);
    } else if (how == QLatin1String("low_battery")) {
        m_sync->setYield(how);
    } else {
        for (int i = 1; i <= 3; ++i) {
            QTRY_COMPARE(m_service.size(), i);
            endService();
        }
    }
    QTRY_VERIFY(!m_sync->active());
    QTest::qWait(100);
    QVERIFY(bluetoothRequested());
    // That was not the user switching it on.
    QCOMPARE(paused(), how == QLatin1String("left") ? QString() : how);
    QCOMPARE(m_service.count(QStringLiteral("start")),
             how == QLatin1String("failed") ? 3 : 1);
    // Nobody uses it any more.
    m_activity = HelperProbe::Activity::Idle;
    QTRY_VERIFY(!bluetoothRequested());
    QVERIFY(!m_radios->bleRequested());
}

void TestPhoneSync::testPhonesLeftConnectedHoldNothing_data()
{
    QTest::addColumn<QString>("how");
    QTest::addColumn<QStringList>("connected");
    const QStringList one{QStringLiteral("A1")};
    const QStringList two{QStringLiteral("A1"), QStringLiteral("A2")};
    const QStringList headphones = two + QStringList{QStringLiteral("CC")};
    for (const char *how : {"crash", "instant", "timeout"}) {
        const auto add = [how](const char *what, const QStringList &connected) {
            QTest::newRow(qPrintable(QStringLiteral("%1, %2").arg(
                QLatin1String(how), QLatin1String(what))))
                << how << connected;
        };
        add("one phone", one);
        add("two phones", two);
        add("headphones too", headphones);
    }
}

void TestPhoneSync::testPhonesLeftConnectedHoldNothing()
{
    QFETCH(QString, how);
    QFETCH(QStringList, connected);
    const auto write = [this](const char *name, const QByteArray &content) {
        QFile file(m_dir->filePath(QLatin1String(name)));
        QVERIFY(file.open(QIODevice::WriteOnly) &&
                file.write(content) == content.size());
        file.setPermissions(file.permissions() | QFileDevice::ExeOwner);
    };
    write("state.json", "{\"phones\":[\"A1\",\"A2\"]}");
    // As bolide-bluetooth-activity does it.
    write("activity", "#!/bin/sh\n"
          "for device in $(cat \"${0%/*}/connected\"); do\n"
          "case \" $* \" in *\" $device \"*) ;; *) exit 0 ;; esac\n"
          "done\nexit 1\n");
    write("connected", connected.join(QLatin1Char(' ')).toUtf8());
    const auto probe = [this](RadioIdleWatch::Report report) {
        probeBluetooth(m_sync.get(), m_dir->filePath(QStringLiteral("activity")),
                       m_dir->filePath(QStringLiteral("state.json")), report);
    };
    m_sync->setProbe(probe);
    RadioIdleWatch &idle = m_radios->bleIdle();
    idle.setTimeoutMs(50);
    idle.setPollMs(10);
    idle.setProbe(probe);
    PhoneSync::Timing timing;
    if (how == QLatin1String("timeout"))
        timing.closingMs = 200;
    m_sync->setTiming(timing);
    if (how == QLatin1String("crash")) {
        m_sync->request(QStringLiteral("scheduled"));
        QTRY_COMPARE(m_service.size(), 1);
        m_sync->begin(kSyncd);
        endService();
    } else {
        m_slowToStop = how == QLatin1String("timeout");
        goLive();
        m_sync->setLive(false);
    }
    QTRY_VERIFY(!m_sync->active());
    const bool headphones = connected.contains(QStringLiteral("CC"));
    QTest::qWait(150);
    QCOMPARE(m_radios->bleRequested(), headphones);
    QCOMPARE(bluetoothRequested(), headphones);
    // The phones do not hold it once those are gone.
    write("connected", "A1 A2");
    QTRY_VERIFY(!bluetoothRequested());
}

void TestPhoneSync::testUnclearActivityIsAskedAgain_data()
{
    QTest::addColumn<bool>("instant");
    QTest::newRow("scheduled") << false;
    QTest::newRow("instant") << true;
}

void TestPhoneSync::testUnclearActivityIsAskedAgain()
{
    QFETCH(bool, instant);
    PhoneSync::Timing timing;
    timing.probeMs = 10;
    m_sync->setTiming(timing);
    m_activity = HelperProbe::Activity::Unknown;
    if (instant) {
        goLive();
        m_sync->setLive(false);
    } else {
        m_sync->request(QStringLiteral("scheduled"));
        QTRY_COMPARE(m_service.size(), 1);
        m_sync->begin(kSyncd);
        finish(QStringLiteral("synced"));
    }
    QTRY_VERIFY(!bluetoothRequested());
    QCOMPARE(m_probes, 3);
    QVERIFY(!m_radios->bleRequested());
}

void TestPhoneSync::testInstantHoldsOnlyForTraffic()
{
    goLive();
    QVERIFY(m_sync->active());
    QSignalSpy changed(m_sync.get(), &PhoneSync::changed);
    m_sync->hold(1000);
    QCOMPARE(changed.count(), 0);
    QVERIFY(written("wake_unlock").isEmpty());
    QTRY_VERIFY(!m_sync->active());
    QCOMPARE(changed.count(), 1);
    QVERIFY(!written("wake_unlock").isEmpty());
    QVERIFY(m_sync->servedBy(kSyncd));
    m_sync->hold(1000);
    QVERIFY(m_sync->active());
    QCOMPARE(changed.count(), 2);
}

void TestPhoneSync::testInstantYields_data()
{
    QTest::addColumn<QString>("why");
    QTest::newRow("airplane") << "airplane";
    QTest::newRow("switched off, or the off schedule") << "bluetooth_off";
    QTest::newRow("low battery") << "low_battery";
    QTest::newRow("BAND") << "band";
}

void TestPhoneSync::testInstantYields()
{
    QFETCH(QString, why);
    const auto yield = [&](bool on) {
        if (why == QLatin1String("airplane"))
            m_radios->setAirplaneMode(on);
        else if (why == QLatin1String("bluetooth_off"))
            m_radios->setBleState(!on);
        else
            m_sync->setYield(on ? why : QString());
    };
    goLive();
    yield(true);
    QCOMPARE(paused(), why);
    QTRY_VERIFY(!bluetoothRequested());
    QVERIFY(!m_sync->active());
    QVERIFY(!m_radios->bleRequested());
    QCOMPARE(last(), QString());
    m_service.clear();

    // The radio coming on for something else is not the user's word.
    if (why != QLatin1String("airplane")) {
        QVERIFY(m_subsystems->requestRequirements(
            QStringLiteral("heart-rate-strap"), {kBluetooth},
            QStringLiteral("workout")));
        QTRY_VERIFY(bluetoothRequested());
    }
    QTest::qWait(20);
    QVERIFY(m_service.isEmpty());
    yield(false);
    QTRY_COMPARE(m_service, QStringList{QStringLiteral("start")});
    QCOMPARE(paused(), QString());
}

void TestPhoneSync::testOffSlotOutlastsAirplaneMode()
{
    goLive();
    QVERIFY(m_radios->setBleState(false));
    QVERIFY(m_radios->setAirplaneMode(true));
    QCOMPARE(paused(), QStringLiteral("airplane"));
    QVERIFY(m_radios->setAirplaneMode(false));
    QCOMPARE(paused(), QStringLiteral("bluetooth_off"));
    QTest::qWait(20);
    QCOMPARE(m_service.size(), 2);
}

void TestPhoneSync::testInstantGivesUpUntilTheWatchIsUsed()
{
    m_sync->setLive(true);
    for (int i = 1; i <= 3; ++i) {
        QTRY_COMPARE(m_service.size(), i);
        endService();
    }
    QCOMPARE(last(), QStringLiteral("failed"));
    QCOMPARE(paused(), QStringLiteral("failed"));
    // Nothing waits: no radio, no timer, no lock.
    QTRY_VERIFY(!bluetoothRequested());
    QVERIFY(!m_sync->active());
    QVERIFY(written("wake_unlock").startsWith(
        QStringLiteral("bolide_phone_sync")));
    QTest::qWait(50);
    QCOMPARE(m_service.size(), 3);

    // One more try each time the screen comes on, and three for the user.
    m_sync->wake();
    QTRY_COMPARE(m_service.size(), 4);
    endService();
    QCOMPARE(paused(), QStringLiteral("failed"));
    QTRY_VERIFY(!bluetoothRequested());
    QCOMPARE(m_sync->request(QStringLiteral("manual")),
             QStringLiteral("running"));
    QTRY_COMPARE(m_service.size(), 5);
    endService();
    QTRY_COMPARE(m_service.size(), 6);
    m_sync->begin(kSyncd);
    finish(QStringLiteral("synced"));
    QCOMPARE(paused(), QString());
}

void TestPhoneSync::testInstantMakesWayForPairing()
{
    m_slowToStop = true;
    goLive();
    QCOMPARE(m_sync->request(QStringLiteral("pairing")),
             QStringLiteral("started"));
    QCOMPARE(m_service.last(), QStringLiteral("stop"));
    QVERIFY(value("pairing"));
    QVERIFY(value("starting"));
    // Bluetooth stays on, and the old service ends first.
    QTest::qWait(20);
    QCOMPARE(m_service.size(), 2);
    QVERIFY(bluetoothRequested());
    endService();
    QTRY_COMPARE(m_service.size(), 3);
    const QJsonObject terms = m_sync->begin(kSyncd);
    QVERIFY(!value("starting"));
    QCOMPARE(terms.value(QStringLiteral("reason")).toString(),
             QStringLiteral("pairing"));
    // The phone is to come back for the instant one.
    QVERIFY(terms.value(QStringLiteral("live")).toBool());
    finish(QStringLiteral("synced"));
    QVERIFY(!value("pairing"));
    QTRY_COMPARE(m_service.size(), 4);
    QCOMPARE(m_sync->begin(kSyncd).value(QStringLiteral("reason")).toString(),
             QStringLiteral("instant"));
}

void TestPhoneSync::testPairingEndsAnotherSync()
{
    m_slowToStop = true;
    m_sync->request(QStringLiteral("scheduled"));
    QTRY_COMPARE(m_service.size(), 1);
    m_sync->begin(kSyncd);
    QCOMPARE(m_sync->request(QStringLiteral("pairing")),
             QStringLiteral("started"));
    QVERIFY(value("pairing"));
    endService();
    QTRY_COMPARE(m_service, (QStringList{QStringLiteral("start"),
                                         QStringLiteral("stop"),
                                         QStringLiteral("start")}));
    const QJsonObject terms = m_sync->begin(kSyncd);
    QCOMPARE(terms.value(QStringLiteral("reason")).toString(),
             QStringLiteral("pairing"));
    QVERIFY(!terms.value(QStringLiteral("live")).toBool());
    QVERIFY(m_pairingSeconds > 290 && m_pairingSeconds <= 300);
    QCOMPARE(m_sync->request(QStringLiteral("pairing")),
             QStringLiteral("running"));
    finish(QStringLiteral("synced"));
    QVERIFY(!value("pairing"));
    QCOMPARE(m_sync->toJson().value(QStringLiteral("apps")).toArray(),
             QJsonArray{QStringLiteral("link")});
    QTRY_VERIFY(!bluetoothRequested());
}

void TestPhoneSync::testPairingAlwaysEnds_data()
{
    QTest::addColumn<QString>("how");
    QTest::newRow("success") << "synced";
    QTest::newRow("failure") << "failed";
    QTest::newRow("service dies") << "dies";
    QTest::newRow("BlueZ refuses") << "refused";
    QTest::newRow("cancel") << "cancel";
    QTest::newRow("cancel while Bluetooth starts") << "early";
    QTest::newRow("time is up") << "time";
    QTest::newRow("airplane mode") << "airplane";
}

void TestPhoneSync::testPairingAlwaysEnds()
{
    QFETCH(QString, how);
    PhoneSync::Timing timing;
    if (how == QLatin1String("time"))
        timing.pairingMs = 300;
    m_sync->setTiming(timing);
    m_sync->request(QStringLiteral("pairing"));
    QVERIFY(value("pairing"));
    if (how == QLatin1String("early")) {
        m_sync->cancelPairing();
    } else {
        QTRY_COMPARE(m_service.size(), 1);
        m_sync->begin(kSyncd);
        if (how == QLatin1String("dies"))
            endService();
        else if (how == QLatin1String("refused"))
            m_pairingFailed();
        else if (how == QLatin1String("cancel"))
            m_sync->cancelPairing();
        else if (how == QLatin1String("airplane"))
            m_radios->setAirplaneMode(true), endService();
        else if (how == QLatin1String("time")) {
            // Asking again does not give more time.
            QTest::qWait(200);
            QCOMPARE(m_sync->request(QStringLiteral("pairing")),
                     QStringLiteral("running"));
            QTest::qWait(150);
            QCOMPARE(last(), QStringLiteral("no_phone"));
        } else
            finish(how);
    }
    QTRY_VERIFY(!value("pairing"));
    QCOMPARE(m_pairingsEnded, 1);
    QTRY_VERIFY(!bluetoothRequested());
    QVERIFY(!m_sync->active());
    if (how == QLatin1String("cancel"))
        QCOMPARE(last(), QString());
}

void TestPhoneSync::testCanceledBeforeTheOldSyncEnded()
{
    m_slowToStop = true;
    m_sync->request(QStringLiteral("scheduled"));
    QTRY_COMPARE(m_service.size(), 1);
    m_sync->begin(kSyncd);
    m_sync->request(QStringLiteral("pairing"));
    m_sync->cancelPairing();
    endService();
    QTRY_VERIFY(!bluetoothRequested());
    QCOMPARE(m_service.size(), 2);
}

void TestPhoneSync::testInstantTellsOfHealthData()
{
    QSignalSpy told(m_sync.get(), &PhoneSync::healthChanged);
    m_sync->noteHealthData(true);
    QCOMPARE(told.count(), 0);
    goLive();
    finish(QStringLiteral("synced"));
    QTRY_VERIFY(!m_sync->active());
    m_sync->noteHealthData(false);
    QCOMPARE(told.takeFirst().first().toBool(), false);
    // "Sync now" has nothing to start.
    QCOMPARE(m_sync->request(QStringLiteral("manual")),
             QStringLiteral("running"));
    QCOMPARE(told.takeFirst().first().toBool(), true);
    // bolide-syncd decides whether that is worth staying awake for.
    QVERIFY(!m_sync->active());
}

void TestPhoneSync::testWhoIsCalling()
{
    // systemd as far as it is asked here.
    class FakeSystemd : public QDBusVirtualObject
    {
    public:
        QString introspect(const QString &) const override { return QString(); }
        bool handleMessage(const QDBusMessage &message,
                           const QDBusConnection &bus) override
        {
            return bus.send(message.createReply(
                QVariant::fromValue(QDBusVariant(mainPid))));
        }
        uint mainPid = 0;
    } systemd;
    const QString unit = QStringLiteral("/org/freedesktop/systemd1/unit/x");
    QDBusConnection other = QDBusConnection::connectToBus(
        QDBusConnection::SessionBus, QStringLiteral("systemd"));
    const QDBusConnection bus = QDBusConnection::sessionBus();
    const QString caller = bus.baseService();
    // Answered by this thread, so asked by another.
    const auto isUnit = [&](const QString &who) {
        auto answer = std::async(std::launch::async, [&] {
            return BusCaller::isUnit(bus, who, unit);
        });
        while (answer.wait_for(std::chrono::milliseconds(5)) !=
               std::future_status::ready)
            QCoreApplication::processEvents();
        return answer.get();
    };
    QVERIFY(!isUnit(caller));
    QVERIFY(other.registerVirtualObject(unit, &systemd));
    QVERIFY(other.registerService(QStringLiteral("org.freedesktop.systemd1")));
    QVERIFY(!isUnit(caller));
    systemd.mainPid = uint(QCoreApplication::applicationPid()) + 1;
    QVERIFY(!isUnit(caller));
    systemd.mainPid = uint(QCoreApplication::applicationPid());
    QVERIFY(isUnit(caller));
    QVERIFY(!isUnit(QStringLiteral(":1.999")));

    const QByteArray me = qgetenv("USER").isEmpty()
        ? QByteArray("root") : qgetenv("USER");
    QVERIFY(BusCaller::isUser(bus, caller, me.constData()));
    QVERIFY(!BusCaller::isUser(bus, caller, "nobody"));
    QVERIFY(!BusCaller::isUser(bus, caller, "no-such-user"));
    QVERIFY(!BusCaller::isUser(bus, QStringLiteral(":1.999"), me.constData()));
}

// BlueZ's adapter, which answers when it is told to.
class FakeAdapter : public QDBusVirtualObject
{
public:
    FakeAdapter()
        : bus(QDBusConnection::connectToBus(QDBusConnection::SessionBus,
                                            QStringLiteral("adapter")))
    {
        bus.registerVirtualObject(QStringLiteral("/org/bluez/hci0"), this);
        bus.registerService(QStringLiteral("org.bluez"));
    }
    ~FakeAdapter() override
    {
        bus.unregisterService(QStringLiteral("org.bluez"));
        QDBusConnection::disconnectFromBus(QStringLiteral("adapter"));
    }
    QString introspect(const QString &) const override { return QString(); }
    bool handleMessage(const QDBusMessage &message,
                       const QDBusConnection &) override
    {
        set << message.arguments().value(1).toString() + QLatin1Char(' ') +
            message.arguments().value(2).value<QDBusVariant>().variant()
                .toString();
        waiting << message;
        if (!hold)
            answer();
        return true;
    }
    void answer()
    {
        const QDBusMessage message = waiting.takeFirst();
        bus.send(refusals > 0 && set.at(set.size() - 1 - waiting.size())
                         .endsWith(refused) && refusals--
            ? message.createErrorReply(QStringLiteral("org.bluez.Error.Busy"),
                                       QString())
            : message.createReply());
    }

    QDBusConnection bus;
    QStringList set;
    QList<QDBusMessage> waiting;
    bool hold = false;
    int refusals = 0;
    // Of these values.
    QString refused = QStringLiteral("false");
};

const QStringList kOpens{QStringLiteral("PairableTimeout 300"),
                         QStringLiteral("Pairable true")};
const QStringList kCloses{QStringLiteral("Pairable false"),
                          QStringLiteral("PairableTimeout 0")};

void TestPhoneSync::testPairingWindow()
{
    FakeAdapter adapter;
    PairingWindow window(QDBusConnection::sessionBus());
    window.close();
    window.open(300, [] { QFAIL("refused"); });
    QTRY_COMPARE(adapter.set, kOpens);
    window.close();
    QTRY_COMPARE(adapter.set, kOpens + kCloses);

    // One step at a time, and the last word counts.
    adapter.set.clear();
    adapter.hold = true;
    window.open(300, [] { QFAIL("refused"); });
    QTRY_COMPARE(adapter.waiting.size(), 1);
    adapter.answer();
    QTRY_COMPARE(adapter.set, kOpens);
    window.close();
    QTest::qWait(20);
    QCOMPARE(adapter.set, kOpens);
    adapter.answer();
    QTRY_COMPARE(adapter.set, kOpens + kCloses.mid(0, 1));
    // BlueZ's own limit stays until it has confirmed that.
    QTest::qWait(20);
    QCOMPARE(adapter.set, kOpens + kCloses.mid(0, 1));
    window.open(300, [] { QFAIL("refused"); });
    adapter.hold = false;
    adapter.answer();
    QTRY_COMPARE(adapter.set, kOpens + kCloses + kOpens);
}

void TestPhoneSync::testPairingWindowThatDoesNotClose()
{
    FakeAdapter adapter;
    PairingWindow window(QDBusConnection::sessionBus());
    window.setRetryMs(5);
    window.open(300, [] {});
    QTRY_COMPARE(adapter.set, kOpens);
    adapter.set.clear();
    adapter.refusals = 2;
    window.close();
    QTRY_COMPARE(adapter.set, kCloses.mid(0, 1) + kCloses.mid(0, 1) + kCloses);

    window.open(300, [] {});
    QTRY_COMPARE(adapter.set.size(), 6);
    adapter.set.clear();
    adapter.refusals = 100;
    window.close();
    QTRY_COMPARE(adapter.set.size(), 5);
    QTest::qWait(50);
    // Then the limit is left to end it.
    QCOMPARE(adapter.set.count(kCloses.first()), 5);
}

void TestPhoneSync::testPairingWindowThatDoesNotOpen()
{
    FakeAdapter adapter;
    PairingWindow window(QDBusConnection::sessionBus());
    window.setRetryMs(5);
    int failures = 0;
    // The adapter is late.
    adapter.refused = QStringLiteral("300");
    adapter.refusals = 2;
    window.open(300, [&failures] { ++failures; });
    QTRY_COMPARE(adapter.set,
                 kOpens.mid(0, 1) + kOpens.mid(0, 1) + kOpens);
    window.close();
    QTRY_COMPARE(adapter.set.size(), 6);
    QCOMPARE(failures, 0);

    adapter.set.clear();
    adapter.refused = QStringLiteral("true");
    adapter.refusals = 100;
    window.open(300, [&failures] { ++failures; });
    QTRY_COMPARE(failures, 1);
    QTRY_COMPARE(adapter.set.mid(6), kCloses);
}

void TestPhoneSync::testEasyToFindOnlyWhileNeeded()
{
    m_sync->request(QStringLiteral("scheduled"));
    QTRY_COMPARE(m_service.size(), 1);
    QVERIFY(m_searches.isEmpty());
    m_sync->begin(kSyncd);
    QCOMPARE(m_searches, QList<int>{0});
    QVERIFY(m_fastPhone);
    // It ends with the sync, and nothing else has a say in it.
    m_sync->setSearching(false);
    QCOMPARE(m_searches.size(), 1);
    finish(QStringLiteral("synced"));
    QCOMPARE(m_searches, (QList<int>{0, -1}));
    QVERIFY(!m_fastPhone);
    QTRY_VERIFY(!bluetoothRequested());

    m_service.clear();
    m_searches.clear();
    goLive();
    QVERIFY(value("live"));
    m_sync->setSearching(false);
    // For when it connects again.
    QVERIFY(m_fastPhone);
    m_sync->setSearching(true);
    const int limit = 2 * 60 * 1000;
    QCOMPARE(m_searches, (QList<int>{limit, -1, limit}));
    m_radios->setAirplaneMode(true);
    QCOMPARE(m_searches.last(), -1);
    // bolide-syncd asks for this before it lets go of the phone.
    QVERIFY(value("live"));
    m_sync->setLive(false);
    QVERIFY(!value("live"));
}

void TestPhoneSync::testSearchIntervals()
{
    PhoneSearch search(m_dir->path());
    search.setWakeLockDirectory(m_dir->path());
    // Without debugfs there is nothing to set, and nothing is made.
    search.setFast();
    search.setPhoneMayBeFast(true);
    QVERIFY(!QFile::exists(m_dir->filePath("adv_min_interval")));
    QVERIFY(!QFile::exists(m_dir->filePath("conn_min_interval")));
    for (const char *name :
         {"adv_min_interval", "adv_max_interval", "conn_min_interval"}) {
        QFile file(m_dir->filePath(QLatin1String(name)));
        QVERIFY(file.open(QIODevice::WriteOnly));
    }
    const auto interval = [this](const char *value) {
        return written("adv_min_interval") == QLatin1String(value) &&
            written("adv_max_interval") == QLatin1String(value);
    };
    search.setPhoneMayBeFast(true);
    QCOMPARE(written("conn_min_interval"), QStringLiteral("12"));
    search.setPhoneMayBeFast(false);
    QCOMPARE(written("conn_min_interval"), QStringLiteral("40"));
    QSignalSpy slowed(&search, &PhoneSearch::slowed);
    search.setFast();
    QVERIFY(interval("400"));
    search.setFast(50);
    QVERIFY(interval("400"));
    QTRY_COMPARE(slowed.count(), 1);
    QVERIFY(interval("2048"));
    QVERIFY(written("wake_lock").startsWith(
        QStringLiteral("bolide_phone_search")));
    // The phone is back in time.
    search.setFast(50);
    search.setSlow();
    QVERIFY(interval("2048"));
    QTest::qWait(100);
    QCOMPARE(slowed.count(), 1);
}

void TestPhoneSync::testInstantEndsAProfileWindow()
{
    RadioConfig config;
    config.ble.state = RadioState::On;
    config.ble.sync_mode = SyncMode::Interval;
    config.ble.interval_hours = 1;
    config.ble.max_duration_minutes = 5;
    QVERIFY(m_radios->applyConfig(config));
    goLive();
    QVERIFY(QMetaObject::invokeMethod(m_radios.get(), "onSyncTimer",
                                      Qt::DirectConnection));
    QTRY_VERIFY(!m_radios->diagnostics()
                     .value(QStringLiteral("sync_window_active")).toBool());
    QVERIFY(m_sync->servedBy(kSyncd));
    QVERIFY(bluetoothRequested());
}

QTEST_GUILESS_MAIN(TestPhoneSync)
#include "tst_phonesync.moc"
