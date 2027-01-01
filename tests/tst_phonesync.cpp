// The phone sync's lifecycle in powerd, with a fake subsystem helper and a
// fake sync service.

#include "phonesync.h"
#include "radiocontroller.h"
#include "subsystemcontroller.h"

#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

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

private:
    void create();
    void finish(const QString &result) { m_sync->finish(kSyncd, result, true); }
    bool bluetoothRequested() const;
    QString last() const;
    QString written(const char *name) const;

    std::unique_ptr<QTemporaryDir> m_dir;
    FakeRunner m_runner;
    std::unique_ptr<SubsystemController> m_subsystems;
    std::unique_ptr<RadioController> m_radios;
    std::unique_ptr<PhoneSync> m_sync;
    QStringList m_service;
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
    m_subsystems.reset(new SubsystemController(&m_runner));
    m_radios.reset(new RadioController(m_subsystems.get()));
    m_sync.reset(new PhoneSync(m_radios.get(), m_subsystems.get(),
                               m_dir->filePath("phone-sync.json")));
    m_sync->setService({
        [this](std::function<void()> ended) {
            m_service << QStringLiteral("start");
            m_serviceEnded = ended;
        },
        [this] { m_service << QStringLiteral("stop"); }});
    m_sync->setProbe([this](std::function<void(HelperProbe::Activity)> report) {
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
    QVERIFY(!m_subsystems->isRequiredByOther(kBluetooth, QString()));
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
    m_sync->finish(stranger, QStringLiteral("synced"), true);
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
    m_answerProbe();
    QTRY_VERIFY(!bluetoothRequested());
    QVERIFY(!m_sync->active());
    QVERIFY(written("wake_unlock").startsWith(
        QStringLiteral("bolide_phone_sync")));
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

QTEST_GUILESS_MAIN(TestPhoneSync)
#include "tst_phonesync.moc"
