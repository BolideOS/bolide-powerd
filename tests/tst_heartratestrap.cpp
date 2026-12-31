// The chest strap client against a fake org.bluez on a private session bus.

#include "heartratestrap.h"
#include "subsystemcontroller.h"

#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusMessage>
#include <QDBusVariant>
#include <QDBusVirtualObject>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#include <memory>

namespace {

const QString kAdapterPath = QStringLiteral("/org/bluez/hci0");
const QString kAdapter = QStringLiteral("org.bluez.Adapter1");
const QString kDevice = QStringLiteral("org.bluez.Device1");
const QString kCharacteristic = QStringLiteral("org.bluez.GattCharacteristic1");
const QString kAddress = QStringLiteral("00:22:D0:00:00:01");
const QString kStrapPath =
    kAdapterPath + QStringLiteral("/dev_00_22_D0_00_00_01");
const QString kMeasurementPath =
    kStrapPath + QStringLiteral("/service000d/char000e");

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
            arguments.contains(QStringLiteral("restart")))
            active << subsystem;
        else if (arguments.contains(QStringLiteral("stop")))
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
};

class FakeBluez : public QDBusVirtualObject
{
public:
    explicit FakeBluez(const QDBusConnection &bus) : m_bus(bus) {}

    QString introspect(const QString &) const override { return QString(); }

    bool handleMessage(const QDBusMessage &message,
                       const QDBusConnection &) override
    {
        calls << message.member();
        if (hold.contains(message.member()))
            held << message;
        else
            complete(message);
        return true;
    }

    void addAdapter(bool powered = true)
    {
        objects[kAdapterPath][kAdapter] = {
            {QStringLiteral("Powered"), powered}};
    }

    void addStrap(bool connected = false)
    {
        objects[kStrapPath][kDevice] = {
            {QStringLiteral("Address"), kAddress},
            {QStringLiteral("Connected"), connected},
            {QStringLiteral("ServicesResolved"), connected},
        };
        if (connected)
            addMeasurement();
    }

    void announce(const QString &path)
    {
        QDBusMessage signal = QDBusMessage::createSignal(
            QStringLiteral("/"),
            QStringLiteral("org.freedesktop.DBus.ObjectManager"),
            QStringLiteral("InterfacesAdded"));
        signal << QVariant::fromValue(QDBusObjectPath(path))
               << QVariant::fromValue(objects.value(path));
        m_bus.send(signal);
    }

    void change(const QString &path, const QString &interface,
                const QVariantMap &changed)
    {
        for (auto it = changed.constBegin(); it != changed.constEnd(); ++it)
            objects[path][interface][it.key()] = it.value();
        QDBusMessage signal = QDBusMessage::createSignal(
            path, QStringLiteral("org.freedesktop.DBus.Properties"),
            QStringLiteral("PropertiesChanged"));
        signal << interface << changed << QStringList();
        m_bus.send(signal);
    }

    void beat(const QByteArray &value)
    {
        change(kMeasurementPath, kCharacteristic,
               {{QStringLiteral("Value"), value}});
    }

    void lose()
    {
        change(kStrapPath, kDevice,
               {{QStringLiteral("Connected"), false},
                {QStringLiteral("ServicesResolved"), false}});
    }

    void releaseHeld()
    {
        hold.clear();
        const QList<QDBusMessage> pending = held;
        held.clear();
        for (const QDBusMessage &message : pending)
            complete(message);
    }

    int count(const char *call) const
    {
        return calls.count(QLatin1String(call));
    }

    QStringList calls;
    QSet<QString> hold;
    QMap<QString, QString> fail;
    QMap<QString, StrapInterfaces> objects;
    QList<QDBusMessage> held;
    bool isStrap = true;

private:
    void addMeasurement()
    {
        objects[kMeasurementPath][kCharacteristic] = {
            {QStringLiteral("UUID"),
             QStringLiteral("00002a37-0000-1000-8000-00805f9b34fb")}};
    }

    void complete(const QDBusMessage &message)
    {
        const QString member = message.member();
        if (fail.contains(member)) {
            m_bus.send(message.createErrorReply(
                fail.value(member), QStringLiteral("fake")));
            return;
        }
        if (member == QLatin1String("GetManagedObjects")) {
            StrapObjects reply;
            for (auto it = objects.constBegin(); it != objects.constEnd(); ++it)
                reply.insert(QDBusObjectPath(it.key()), it.value());
            m_bus.send(message.createReply(QVariant::fromValue(reply)));
            return;
        }
        m_bus.send(message.createReply());
        if (member == QLatin1String("Set")) {
            change(message.path(), message.arguments().at(0).toString(),
                   {{message.arguments().at(1).toString(),
                     message.arguments().at(2).value<QDBusVariant>()
                         .variant()}});
        } else if (member == QLatin1String("Connect")) {
            change(message.path(), kDevice,
                   {{QStringLiteral("Connected"), true}});
            if (isStrap) {
                addMeasurement();
                announce(kMeasurementPath);
            }
            change(message.path(), kDevice,
                   {{QStringLiteral("ServicesResolved"), true}});
        } else if (member == QLatin1String("Disconnect")) {
            lose();
        }
    }

    QDBusConnection m_bus;
};

QByteArray bytes(std::initializer_list<int> values)
{
    QByteArray result;
    for (int value : values)
        result.append(static_cast<char>(value));
    return result;
}

} // namespace

class TestHeartRateStrap : public QObject
{
    Q_OBJECT

private slots:
    void init();
    void cleanup();

    void parsesMeasurements_data();
    void parsesMeasurements();
    void remembersTheStrap();
    void refusesAWrongAddress();
    void doesNothingWithoutAReason();
    void readsDuringAWorkoutAndLetsGoAfterwards();
    void waitsForBluetooth();
    void findsAStrapBluezDoesNotKnow();
    void stopsASearchThatStartsTooLate_data();
    void stopsASearchThatStartsTooLate();
    void adoptsASearchThatIsStillRunning();
    void reconnectsAfterALostLink();
    void startsOverWhenItFallsSilent();
    void leavesAFailedStartToTheNextTry();
    void keepsTheConnectionDuringAShortPause();
    void checkEndsByItself();
    void checkSaysWhenItFailed();
    void ignoresADeviceThatIsNoStrap();
    void survivesABluezRestart();
    void stopsAConnectionAttempt();
    void switchesStraps();

private:
    HeartRateStrap *make();
    void startBluez();
    void stopBluez();
    QString state() const
    {
        return m_strap->state().value(QStringLiteral("state")).toString();
    }
    int bpm() const { return m_strap->state().value(QStringLiteral("bpm")).toInt(); }
    QString lastCheck() const
    {
        return m_strap->state().value(QStringLiteral("last_check")).toString();
    }
    bool radioOn() const
    {
        return m_subsystems->isRequiredByOther(QStringLiteral("bluetooth"),
                                               QString());
    }

    QTemporaryDir m_directory;
    std::unique_ptr<FakeRunner> m_runner;
    std::unique_ptr<SubsystemController> m_subsystems;
    std::unique_ptr<FakeBluez> m_bluez;
    std::unique_ptr<HeartRateStrap> m_strap;
    HeartRateStrap::Timing m_timing;
};

// Also a restart of powerd.
HeartRateStrap *TestHeartRateStrap::make()
{
    m_strap.reset();
    m_subsystems.reset(new SubsystemController(m_runner.get()));
    m_strap.reset(new HeartRateStrap(
        m_subsystems.get(), m_directory.filePath(QStringLiteral("strap.json")),
        QDBusConnection::sessionBus()));
    m_strap->setTiming(m_timing);
    return m_strap.get();
}

void TestHeartRateStrap::startBluez()
{
    QDBusConnection bus = QDBusConnection::connectToBus(
        QDBusConnection::SessionBus, QStringLiteral("bluez"));
    m_bluez.reset(new FakeBluez(bus));
    QVERIFY(bus.registerVirtualObject(QStringLiteral("/"), m_bluez.get(),
                                      QDBusConnection::SubPath));
    QVERIFY(bus.registerService(QStringLiteral("org.bluez")));
}

void TestHeartRateStrap::stopBluez()
{
    if (!m_bluez)
        return;
    QDBusConnection bus(QStringLiteral("bluez"));
    bus.unregisterService(QStringLiteral("org.bluez"));
    bus.unregisterObject(QStringLiteral("/"), QDBusConnection::UnregisterTree);
    m_bluez.reset();
    QDBusConnection::disconnectFromBus(QStringLiteral("bluez"));
}

void TestHeartRateStrap::init()
{
    m_timing = HeartRateStrap::Timing();
    m_timing.retryMinMs = 20;
    m_timing.retryMaxMs = 100;
    m_runner.reset(new FakeRunner);
    QFile::remove(m_directory.filePath(QStringLiteral("strap.json")));
    startBluez();
    m_bluez->addAdapter();
    m_bluez->addStrap();
    make();
}

void TestHeartRateStrap::cleanup()
{
    m_strap.reset();
    stopBluez();
    m_subsystems.reset();
    m_runner.reset();
}

void TestHeartRateStrap::parsesMeasurements_data()
{
    QTest::addColumn<QByteArray>("value");
    QTest::addColumn<int>("bpm");
    QTest::newRow("8 bit") << bytes({0x00, 72}) << 72;
    QTest::newRow("8 bit, contact, energy, R-R")
        << bytes({0x1e, 150, 1, 0, 0x90, 0x01}) << 150;
    QTest::newRow("16 bit") << bytes({0x01, 180, 0}) << 180;
    QTest::newRow("16 bit, too high") << bytes({0x01, 72, 1}) << 0;
    QTest::newRow("no skin contact") << bytes({0x04, 72}) << 0;
    QTest::newRow("no pulse") << bytes({0x06, 0}) << 0;
    QTest::newRow("cut short") << bytes({0x01, 72}) << 0;
    QTest::newRow("empty") << QByteArray() << 0;
}

void TestHeartRateStrap::parsesMeasurements()
{
    QFETCH(QByteArray, value);
    QFETCH(int, bpm);
    QCOMPARE(HeartRateStrap::parseMeasurement(value), bpm);
}

void TestHeartRateStrap::remembersTheStrap()
{
    QCOMPARE(state(), QStringLiteral("none"));
    QVERIFY(m_strap->setStrap(kAddress.toLower(), QStringLiteral(" HRM  Pro ")));
    make();
    QCOMPARE(state(), QStringLiteral("idle"));
    QCOMPARE(m_strap->state().value(QStringLiteral("address")).toString(),
             kAddress);
    QCOMPARE(m_strap->state().value(QStringLiteral("name")).toString(),
             QStringLiteral("HRM Pro"));

    QVERIFY(m_strap->setStrap(QString(), QString()));
    QCOMPARE(state(), QStringLiteral("none"));
    QVERIFY(!radioOn());
    QVERIFY(!m_strap->check());
    make();
    QCOMPARE(state(), QStringLiteral("none"));
}

void TestHeartRateStrap::refusesAWrongAddress()
{
    QVERIFY(m_strap->setStrap(kAddress, QStringLiteral("HRM")));
    QVERIFY(!m_strap->setStrap(QStringLiteral("00:22:D0"), QString()));
    QVERIFY(!m_strap->setStrap(kAddress + QStringLiteral("/x"), QString()));
    QCOMPARE(m_strap->state().value(QStringLiteral("address")).toString(),
             kAddress);
}

void TestHeartRateStrap::doesNothingWithoutAReason()
{
    m_strap->setWorkout(HeartRateStrap::Workout::Running);
    QTest::qWait(50);
    QVERIFY(!radioOn());
    m_strap->setWorkout(HeartRateStrap::Workout::None);
    QVERIFY(m_strap->setStrap(kAddress, QStringLiteral("HRM")));
    QVERIFY(radioOn());
    QTRY_COMPARE(state(), QStringLiteral("connected"));
    make();
    m_bluez->calls.clear();
    QTest::qWait(50);
    QVERIFY(!radioOn());
    QCOMPARE(m_bluez->calls, QStringList());
}

void TestHeartRateStrap::readsDuringAWorkoutAndLetsGoAfterwards()
{
    QVERIFY(m_strap->setStrap(kAddress, QStringLiteral("HRM")));
    QTRY_COMPARE(state(), QStringLiteral("connected"));
    m_bluez->lose();
    make();
    m_bluez->calls.clear();
    QSignalSpy readings(m_strap.get(), &HeartRateStrap::reading);

    m_strap->setWorkout(HeartRateStrap::Workout::Running);
    QVERIFY(radioOn());
    QTRY_COMPARE(state(), QStringLiteral("connected"));
    QCOMPARE(m_bluez->count("StartNotify"), 1);
    QCOMPARE(m_bluez->count("StartDiscovery"), 0);
    QCOMPARE(m_bluez->count("Pair"), 0);

    QSignalSpy changes(m_strap.get(), &HeartRateStrap::changed);
    m_bluez->beat(bytes({0x16, 120, 0, 2}));
    QTRY_COMPARE(readings.count(), 1);
    QCOMPARE(readings.at(0).at(0).toInt(), 120);
    QCOMPARE(bpm(), 120);
    m_bluez->beat(bytes({0x16, 120, 0, 2}));
    QTRY_COMPARE(readings.count(), 2);
    m_bluez->beat(bytes({0x14, 0}));
    QTRY_COMPARE(bpm(), 0);
    QCOMPARE(readings.count(), 2);
    // Told about 120 and 0, not about the repeat.
    QCOMPARE(changes.count(), 2);

    m_strap->setWorkout(HeartRateStrap::Workout::None);
    QTRY_COMPARE(m_bluez->count("StopNotify"), 1);
    QCOMPARE(state(), QStringLiteral("idle"));
    QVERIFY(!radioOn());
    QTRY_COMPARE(m_bluez->count("Disconnect"), 1);
    QTest::qWait(50);
    QCOMPARE(m_bluez->count("Connect"), 1);
}

void TestHeartRateStrap::waitsForBluetooth()
{
    stopBluez();
    m_timing.startMs = 100;
    make();
    QVERIFY(m_strap->setStrap(kAddress, QStringLiteral("HRM")));
    QCOMPARE(state(), QStringLiteral("starting"));
    QTRY_COMPARE(state(), QStringLiteral("unavailable"));
    QVERIFY(radioOn());

    startBluez();
    QTRY_COMPARE(m_bluez->count("GetManagedObjects"), 1);
    m_bluez->addStrap();
    m_bluez->announce(kStrapPath);
    m_bluez->addAdapter(false);
    m_bluez->announce(kAdapterPath);
    QTRY_COMPARE(state(), QStringLiteral("connected"));
    QCOMPARE(m_bluez->count("Set"), 1);
}

void TestHeartRateStrap::findsAStrapBluezDoesNotKnow()
{
    m_bluez->objects.remove(kStrapPath);
    m_timing.searchMs = 60;
    make();
    QVERIFY(m_strap->setStrap(kAddress, QStringLiteral("HRM")));
    QTRY_COMPARE(m_bluez->count("StartDiscovery"), 1);
    QCOMPARE(state(), QStringLiteral("searching"));
    // Not for ever, but again.
    QTRY_COMPARE(m_bluez->count("StopDiscovery"), 1);
    QTRY_COMPARE(m_bluez->count("StartDiscovery"), 2);
    m_bluez->addStrap();
    m_bluez->announce(kStrapPath);
    QTRY_COMPARE(state(), QStringLiteral("connected"));
    QCOMPARE(m_bluez->count("StopDiscovery"), 2);
    QVERIFY(m_bluez->calls.lastIndexOf(QStringLiteral("StopDiscovery")) <
            m_bluez->calls.indexOf(QStringLiteral("Connect")));
}

void TestHeartRateStrap::stopsASearchThatStartsTooLate_data()
{
    QTest::addColumn<bool>("forget");
    QTest::newRow("the search was over") << false;
    QTest::newRow("the strap was forgotten") << true;
}

// BlueZ refuses to stop a search that is still starting.
void TestHeartRateStrap::stopsASearchThatStartsTooLate()
{
    QFETCH(bool, forget);
    m_bluez->objects.remove(kStrapPath);
    m_bluez->hold.insert(QStringLiteral("StartDiscovery"));
    m_timing.searchMs = forget ? 60000 : 30;
    m_timing.retryMinMs = 60000;
    make();
    QVERIFY(m_strap->setStrap(kAddress, QStringLiteral("HRM")));
    QTRY_COMPARE(m_bluez->held.size(), 1);
    if (forget)
        QVERIFY(m_strap->setStrap(QString(), QString()));
    QTRY_COMPARE(m_bluez->count("StopDiscovery"), 1);
    m_bluez->releaseHeld();
    QTRY_COMPARE(m_bluez->count("StopDiscovery"), 2);
}

void TestHeartRateStrap::adoptsASearchThatIsStillRunning()
{
    m_bluez->objects.remove(kStrapPath);
    m_bluez->fail.insert(QStringLiteral("StartDiscovery"),
                         QStringLiteral("org.bluez.Error.InProgress"));
    m_timing.retryMinMs = 60000;
    make();
    QVERIFY(m_strap->setStrap(kAddress, QStringLiteral("HRM")));
    QTRY_COMPARE(m_bluez->count("StartDiscovery"), 1);
    QTest::qWait(50);
    QVERIFY(m_strap->setStrap(QString(), QString()));
    QTRY_COMPARE(m_bluez->count("StopDiscovery"), 1);
}

void TestHeartRateStrap::reconnectsAfterALostLink()
{
    QVERIFY(m_strap->setStrap(kAddress, QStringLiteral("HRM")));
    m_strap->setWorkout(HeartRateStrap::Workout::Running);
    QTRY_COMPARE(state(), QStringLiteral("connected"));
    m_bluez->beat(bytes({0x00, 99}));
    QTRY_COMPARE(bpm(), 99);

    m_bluez->fail.insert(QStringLiteral("Connect"),
                         QStringLiteral("org.bluez.Error.Failed"));
    // BlueZ still has the subscription of before.
    m_bluez->fail.insert(QStringLiteral("StartNotify"),
                         QStringLiteral("org.bluez.Error.InProgress"));
    m_bluez->lose();
    QTRY_COMPARE(state(), QStringLiteral("connecting"));
    QCOMPARE(bpm(), 0);
    QTRY_VERIFY(m_bluez->count("Connect") >= 4);
    m_bluez->fail.remove(QStringLiteral("Connect"));
    QTRY_COMPARE(state(), QStringLiteral("connected"));
    m_bluez->beat(bytes({0x00, 101}));
    QTRY_COMPARE(bpm(), 101);
}

void TestHeartRateStrap::startsOverWhenItFallsSilent()
{
    m_timing.readingMs = 80;
    make();
    QVERIFY(m_strap->setStrap(kAddress, QStringLiteral("HRM")));
    QTRY_COMPARE(state(), QStringLiteral("connected"));
    QTRY_COMPARE(m_bluez->count("Disconnect"), 1);
    QTRY_COMPARE(m_bluez->count("Connect"), 2);
    QTRY_COMPARE(state(), QStringLiteral("connected"));
    // Worn badly isn't silence.
    for (int i = 0; i < 10; ++i) {
        m_bluez->beat(bytes({0x04, i}));
        QTest::qWait(20);
    }
    QCOMPARE(m_bluez->count("Disconnect"), 1);
}

void TestHeartRateStrap::leavesAFailedStartToTheNextTry()
{
    m_bluez->fail.insert(QStringLiteral("StartNotify"),
                         QStringLiteral("org.bluez.Error.Failed"));
    QVERIFY(m_strap->setStrap(kAddress, QStringLiteral("HRM")));
    QTRY_VERIFY(m_bluez->count("StartNotify") >= 3);
    QCOMPARE(state(), QStringLiteral("connecting"));
    m_bluez->fail.clear();
    QTRY_COMPARE(state(), QStringLiteral("connected"));
}

void TestHeartRateStrap::keepsTheConnectionDuringAShortPause()
{
    m_timing.pauseMs = 150;
    m_timing.checkMs = 1;
    make();
    QVERIFY(m_strap->setStrap(kAddress, QStringLiteral("HRM")));
    m_strap->setWorkout(HeartRateStrap::Workout::Running);
    QTRY_COMPARE(state(), QStringLiteral("connected"));

    m_strap->setWorkout(HeartRateStrap::Workout::Paused);
    QTest::qWait(50);
    QCOMPARE(state(), QStringLiteral("connected"));
    m_strap->setWorkout(HeartRateStrap::Workout::Running);
    QTest::qWait(200);
    QCOMPARE(state(), QStringLiteral("connected"));

    m_strap->setWorkout(HeartRateStrap::Workout::Paused);
    QTRY_COMPARE(state(), QStringLiteral("idle"));
    QVERIFY(!radioOn());
    m_strap->setWorkout(HeartRateStrap::Workout::Running);
    QTRY_COMPARE(state(), QStringLiteral("connected"));
}

void TestHeartRateStrap::checkEndsByItself()
{
    m_timing.checkMs = 300;
    make();
    QVERIFY(m_strap->setStrap(kAddress, QStringLiteral("HRM")));
    QTRY_COMPARE(state(), QStringLiteral("connected"));
    QCOMPARE(lastCheck(), QString());
    QSignalSpy changes(m_strap.get(), &HeartRateStrap::changed);
    m_bluez->beat(bytes({0x00, 64}));
    QTRY_COMPARE(bpm(), 64);
    QCOMPARE(changes.count(), 1);
    QCOMPARE(lastCheck(), QStringLiteral("ok"));
    QTRY_COMPARE(state(), QStringLiteral("idle"));
    QVERIFY(!radioOn());
    QCOMPARE(lastCheck(), QStringLiteral("ok"));
}

void TestHeartRateStrap::checkSaysWhenItFailed()
{
    m_bluez->fail.insert(QStringLiteral("Connect"),
                         QStringLiteral("org.bluez.Error.Failed"));
    m_timing.checkMs = 100;
    make();
    QVERIFY(m_strap->setStrap(kAddress, QStringLiteral("HRM")));
    QTRY_COMPARE(state(), QStringLiteral("idle"));
    QCOMPARE(lastCheck(), QStringLiteral("failed"));
    QVERIFY(m_strap->check());
    QCOMPARE(lastCheck(), QString());
}

void TestHeartRateStrap::ignoresADeviceThatIsNoStrap()
{
    m_bluez->isStrap = false;
    m_timing.checkMs = 200;
    make();
    QVERIFY(m_strap->setStrap(kAddress, QStringLiteral("Headphones")));
    QTRY_VERIFY(m_bluez->count("Disconnect") >= 1);
    QTRY_COMPARE(lastCheck(), QStringLiteral("failed"));
    QCOMPARE(m_bluez->count("StartNotify"), 0);
}

void TestHeartRateStrap::survivesABluezRestart()
{
    QVERIFY(m_strap->setStrap(kAddress, QStringLiteral("HRM")));
    QTRY_COMPARE(state(), QStringLiteral("connected"));
    m_bluez->beat(bytes({0x00, 64}));
    QTRY_COMPARE(bpm(), 64);
    stopBluez();
    QTRY_VERIFY(state() != QLatin1String("connected"));
    QCOMPARE(bpm(), 0);
    startBluez();
    m_bluez->addAdapter();
    m_bluez->addStrap();
    QTRY_COMPARE(state(), QStringLiteral("connected"));
}

void TestHeartRateStrap::stopsAConnectionAttempt()
{
    m_bluez->hold.insert(QStringLiteral("Connect"));
    QVERIFY(m_strap->setStrap(kAddress, QStringLiteral("HRM")));
    QTRY_COMPARE(m_bluez->held.size(), 1);
    QVERIFY(m_strap->setStrap(QString(), QString()));
    QTRY_COMPARE(m_bluez->count("Disconnect"), 1);
    QCOMPARE(state(), QStringLiteral("none"));
    m_bluez->releaseHeld();
    QTest::qWait(50);
    QCOMPARE(state(), QStringLiteral("none"));
    QCOMPARE(m_bluez->count("StartNotify"), 0);
}

void TestHeartRateStrap::switchesStraps()
{
    QVERIFY(m_strap->setStrap(kAddress, QStringLiteral("HRM")));
    m_strap->setWorkout(HeartRateStrap::Workout::Running);
    QTRY_COMPARE(state(), QStringLiteral("connected"));
    m_bluez->beat(bytes({0x00, 64}));
    QTRY_COMPARE(bpm(), 64);
    QVERIFY(m_strap->setStrap(QStringLiteral("00:22:D0:00:00:02"),
                              QStringLiteral("Other")));
    QCOMPARE(bpm(), 0);
    QCOMPARE(lastCheck(), QString());
    QTRY_COMPARE(state(), QStringLiteral("searching"));
    QCOMPARE(m_bluez->count("Disconnect"), 1);
    QVERIFY(radioOn());
}

QTEST_GUILESS_MAIN(TestHeartRateStrap)
#include "tst_heartratestrap.moc"
