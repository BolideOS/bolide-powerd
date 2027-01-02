#include <QtTest/QtTest>

#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QDBusVirtualObject>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QScopeGuard>
#include <QTemporaryDir>

#include <functional>
#include <memory>

#include <time.h>

#include "bandcontroller.h"

namespace {

qint64 ms(const QString &iso)
{
    return QDateTime::fromString(iso, Qt::ISODate).toMSecsSinceEpoch();
}

qint64 epoch(const QString &iso)
{
    return ms(iso) / 1000;
}

QByteArray slurp(const QString &path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

void spit(const QString &path, const QByteArray &data)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    QVERIFY2(file.open(QIODevice::WriteOnly | QIODevice::Truncate),
             qPrintable(path));
    file.write(data);
}

class FakeTimer : public BandTimer
{
public:
    using BandTimer::BandTimer;

    void arm(qint64 wallMs) override
    {
        ++armCalls;
        m_armed = true;
        atMs = wallMs;
    }
    void disarm() override
    {
        ++disarmCalls;
        m_armed = false;
    }
    bool armed() const override { return m_armed; }
    void fire(bool clockWasSet = false)
    {
        m_armed = false;
        emit fired(clockWasSet);
    }

    int armCalls = 0;
    int disarmCalls = 0;
    qint64 atMs = 0;

private:
    bool m_armed = false;
};

struct AlarmPair
{
    uint cookie = 0;
    uint epoch = 0;
};

} // namespace

Q_DECLARE_METATYPE(AlarmPair)

QDBusArgument &operator<<(QDBusArgument &argument, const AlarmPair &pair)
{
    argument.beginStructure();
    argument << pair.cookie << pair.epoch;
    argument.endStructure();
    return argument;
}

const QDBusArgument &operator>>(const QDBusArgument &argument, AlarmPair &pair)
{
    argument.beginStructure();
    argument >> pair.cookie >> pair.epoch;
    argument.endStructure();
    return argument;
}

namespace {

// Stands in for timed on a second bus connection.
class FakeTimed : public QDBusVirtualObject
{
public:
    enum Mode { Map, Structs, WrongType, Error };

    FakeTimed() : QDBusVirtualObject(nullptr) {}

    QString introspect(const QString &) const override { return QString(); }

    bool handleMessage(const QDBusMessage &message,
                       const QDBusConnection &connection) override
    {
        if (message.member() != QLatin1String("get_alarm_triggers"))
            return false;
        ++calls;
        QDBusMessage reply;
        switch (mode) {
        case Map: {
            QMap<uint, uint> map;
            for (qint64 trigger : triggers)
                map.insert(uint(map.size() + 1), uint(trigger));
            reply = message.createReply(QVariant::fromValue(map));
            break;
        }
        case Structs: {
            QList<AlarmPair> list;
            for (qint64 trigger : triggers)
                list.append({uint(list.size() + 1), uint(trigger)});
            reply = message.createReply(QVariant::fromValue(list));
            break;
        }
        case WrongType:
            reply = message.createReply(QStringLiteral("nothing"));
            break;
        case Error:
            reply = message.createErrorReply(QDBusError::Failed,
                                             QStringLiteral("no alarms"));
            break;
        }
        return connection.send(reply);
    }

    Mode mode = Map;
    QList<qint64> triggers;
    int calls = 0;
};

} // namespace

class TestBandController : public QObject
{
    Q_OBJECT

public:
    // BandController grants this class access to its internals.
    static QStringList windowVetoes(BandController &band, qint64 nowMs)
    {
        return band.evaluate(BandController::EntryKind::Window, nowMs, 0)
            .vetoes;
    }
    static qint64 windowWake(BandController &band, qint64 nowMs)
    {
        return band.evaluate(BandController::EntryKind::Window, nowMs, 0)
            .wakeEpoch;
    }
    static void runUnitCheck(BandController &band) { band.onUnitCheck(); }
    static bool unitCheckPending(BandController &band)
    {
        return band.m_unitCheckTimer.isActive();
    }
    static void setUnitCheckDelayMs(BandController &band, int ms)
    {
        band.m_unitCheckDelayMs = ms;
    }
    static qint64 retryBootMs(BandController &band)
    {
        return band.m_retryBootMs;
    }

private slots:
    void initTestCase();

    void testWindowMaths_data();
    void testWindowMaths();
    void testNextStart();
    void testWindowAcrossDst();
    void testWakeEpoch_data();
    void testWakeEpoch();
    void testVetoes_data();
    void testVetoes();
    void testAvailable();
    void testJsonShape();
    void testDisabledArmsNothing();
    void testWindowTimer();
    void testIdleTimer_data();
    void testIdleTimer();
    void testIdleNotArmedNearWindowEnd_data();
    void testIdleNotArmedNearWindowEnd();
    void testClockSetKeepsIdleOnBootClock();
    void testEntryWritesRequestAndLaunches();
    void testVetoAtFireWaitsForEvent();
    void testHelperAbortBacksOff();
    void testUnitFailure_data();
    void testUnitFailure();
    void testLaunchFailure();
    void testManualFailureHasNoBackoff();
    void testSuppression_data();
    void testSuppression();
    void testSuppressionEndsWithWindow();
    void testPolicyValidation_data();
    void testPolicyValidation();
    void testPolicyPersistence();
    void testHeartRate();
    void testTiltToWake();
    void testMidWindowStart();
    void testPolicyChangeInWindow();
    void testManualEnter_data();
    void testManualEnter();
    void testManualVetoes();
    void testIdleEntryWaitsForBlank();
    void testManualIgnoresWindowRules();
    void testCancel();
    void testCancelEntering();
    void testChangedSignal();
    void testTimerFdAlarm();
    void testAlarmWatcher();
};

namespace {

struct Rig
{
    QTemporaryDir root;
    QString statePath;
    BandController::Paths paths;
    qint64 wallMs = 0;
    qint64 bootMs = 10000000;
    qint64 minValid = 1700000000;
    bool displayOn = false;
    bool lease = false;
    bool charger = false;
    int battery = 80;
    BandAlarmInfo alarm{true, 0};
    int launches = 0;
    bool launchOk = true;
    QString unitState = QStringLiteral("active");
    bool requestAtLaunch = false;
    bool abortAtLaunch = false;
    QByteArray stateAtLaunch;
    QJsonObject extraState;
    // The shipped defaults are a night mode (on, 22:00-08:00); most cases
    // start from a plain disabled 23:00-07:00 policy instead.
    bool shippedDefaults = false;
    FakeTimer *windowTimer = nullptr;
    FakeTimer *entryTimer = nullptr;
    int timersMade = 0;
    std::unique_ptr<BandController> band;

    explicit Rig(const QString &nowIso =
                     QStringLiteral("2026-12-18T02:00:00"))
    {
        statePath = root.path() + QStringLiteral("/config/band-schedule.json");
        paths = BandController::Paths::underRoot(root.path(), statePath);
        spit(paths.helper, "#!/bin/sh\n");
        spit(paths.exitHook, "#!/bin/sh\n");
        spit(paths.unitFiles.first(), "[Service]\n");
        const QFileDevice::Permissions executable =
            QFileDevice::ReadOwner | QFileDevice::WriteOwner |
            QFileDevice::ExeOwner;
        QFile::setPermissions(paths.helper, executable);
        QFile::setPermissions(paths.exitHook, executable);
        wallMs = ms(nowIso);
    }

    QString requestPath() const
    {
        return paths.requestDir + QStringLiteral("/request");
    }
    QString abortPath() const
    {
        return paths.requestDir + QStringLiteral("/abort");
    }
    QString request() const { return QString::fromUtf8(slurp(requestPath())); }

    void advance(qint64 deltaMs)
    {
        wallMs += deltaMs;
        bootMs += deltaMs;
    }

    std::unique_ptr<BandController> makeController()
    {
        std::unique_ptr<BandController> controller(new BandController(paths));
        timersMade = 0;
        controller->setTimerFactory([this](QObject *parent) -> BandTimer * {
            auto *timer = new FakeTimer(parent);
            if (timersMade++ == 0)
                windowTimer = timer;
            else
                entryTimer = timer;
            return timer;
        });
        controller->setClock([this] { return wallMs; },
                             [this] { return bootMs; });
        BandController::Probes probes;
        probes.displayOn = [this] { return displayOn; };
        probes.leaseActive = [this] { return lease; };
        probes.chargerPresent = [this] { return charger; };
        probes.batteryPercent = [this] { return battery; };
        probes.alarm = [this](qint64) { return alarm; };
        controller->setProbes(probes);
        controller->setLauncher([this] {
            ++launches;
            requestAtLaunch = QFile::exists(requestPath());
            abortAtLaunch = QFile::exists(abortPath());
            stateAtLaunch = slurp(statePath);
            return launchOk;
        });
        controller->setUnitStateProbe(
            [this](std::function<void(const QString &)> done) {
            done(unitState);
        });
        controller->setMinValidEpoch(minValid);
        if (!shippedDefaults) {
            BandController::Policy plain;
            plain.enabled = false;
            plain.bedtimeMinute = 23 * 60;
            plain.wakeMinute = 7 * 60;
            controller->setDefaultPolicy(plain);
        }
        return controller;
    }

    // Writes the policy file, then starts the controller.
    void begin(bool enabled)
    {
        QJsonObject state = extraState;
        if (!state.contains(QStringLiteral("enabled")))
            state.insert(QStringLiteral("enabled"), enabled);
        spit(statePath, QJsonDocument(state).toJson());
        beginNoState();
    }

    void beginNoState()
    {
        band = makeController();
        band->start();
    }

    QJsonObject json() const { return band->toJson(); }
    QString stateName() const
    {
        return band->toJson().value(QStringLiteral("state")).toString();
    }
    QStringList vetoes() const
    {
        QStringList list;
        const QJsonArray array =
            band->toJson().value(QStringLiteral("vetoes")).toArray();
        for (const QJsonValue &value : array)
            list << value.toString();
        return list;
    }

    // A finished BAND: what powerd persisted and what the exit hook logged.
    void lastEntry(qint64 entryEpoch, qint64 wakeEpoch,
                   const QString &reason = QStringLiteral("window"))
    {
        QJsonObject last;
        last.insert(QStringLiteral("entry_epoch"),
                    static_cast<double>(entryEpoch));
        last.insert(QStringLiteral("wake_epoch"),
                    static_cast<double>(wakeEpoch));
        last.insert(QStringLiteral("reason"), reason);
        extraState.insert(QStringLiteral("last_entry"), last);
    }
    void exitLog(const QString &lines)
    {
        spit(paths.exitLog, lines.toUtf8());
    }
};

} // namespace

void TestBandController::initTestCase()
{
    qputenv("TZ", "America/Los_Angeles");
    tzset();
    qDBusRegisterMetaType<QMap<uint, uint>>();
    qDBusRegisterMetaType<AlarmPair>();
    qDBusRegisterMetaType<QList<AlarmPair>>();
}

// ── Window maths ──────────────────────────────────────────────────────────

void TestBandController::testWindowMaths_data()
{
    QTest::addColumn<int>("bed");
    QTest::addColumn<int>("wake");
    QTest::addColumn<QString>("now");
    QTest::addColumn<bool>("valid");
    QTest::addColumn<QString>("start");
    QTest::addColumn<QString>("end");

    const QString none;
    QTest::newRow("overnight before midnight")
        << 1380 << 420 << QStringLiteral("2026-12-17T23:30:00") << true
        << QStringLiteral("2026-12-17T23:00:00")
        << QStringLiteral("2026-12-18T07:00:00");
    QTest::newRow("overnight after midnight")
        << 1380 << 420 << QStringLiteral("2026-12-18T03:00:00") << true
        << QStringLiteral("2026-12-17T23:00:00")
        << QStringLiteral("2026-12-18T07:00:00");
    QTest::newRow("overnight at bedtime")
        << 1380 << 420 << QStringLiteral("2026-12-17T23:00:00") << true
        << QStringLiteral("2026-12-17T23:00:00")
        << QStringLiteral("2026-12-18T07:00:00");
    QTest::newRow("overnight at wake time")
        << 1380 << 420 << QStringLiteral("2026-12-18T07:00:00") << false
        << none << none;
    QTest::newRow("overnight by day")
        << 1380 << 420 << QStringLiteral("2026-12-18T12:00:00") << false
        << none << none;
    QTest::newRow("daytime inside")
        << 780 << 900 << QStringLiteral("2026-12-18T14:00:00") << true
        << QStringLiteral("2026-12-18T13:00:00")
        << QStringLiteral("2026-12-18T15:00:00");
    QTest::newRow("daytime outside")
        << 780 << 900 << QStringLiteral("2026-12-18T16:00:00") << false
        << none << none;
    QTest::newRow("midnight bedtime")
        << 0 << 360 << QStringLiteral("2026-12-18T00:00:00") << true
        << QStringLiteral("2026-12-18T00:00:00")
        << QStringLiteral("2026-12-18T06:00:00");
    QTest::newRow("same minute")
        << 420 << 420 << QStringLiteral("2026-12-18T07:00:00") << false
        << none << none;
    QTest::newRow("out of range bedtime")
        << 1440 << 420 << QStringLiteral("2026-12-18T03:00:00") << false
        << none << none;
    QTest::newRow("negative wake")
        << 1380 << -1 << QStringLiteral("2026-12-18T03:00:00") << false
        << none << none;
}

void TestBandController::testWindowMaths()
{
    QFETCH(int, bed);
    QFETCH(int, wake);
    QFETCH(QString, now);
    QFETCH(bool, valid);
    QFETCH(QString, start);
    QFETCH(QString, end);

    const BandController::Window window =
        BandController::windowAt(bed, wake, ms(now));
    QCOMPARE(window.valid, valid);
    if (valid) {
        QCOMPARE(window.startMs, ms(start));
        QCOMPARE(window.endMs, ms(end));
    }
}

void TestBandController::testNextStart()
{
    QCOMPARE(BandController::nextStartMs(1380, 420,
                                         ms(QStringLiteral("2026-12-18T12:00:00"))),
             ms(QStringLiteral("2026-12-18T23:00:00")));
    // Inside a window the next start is the following evening.
    QCOMPARE(BandController::nextStartMs(1380, 420,
                                         ms(QStringLiteral("2026-12-18T02:00:00"))),
             ms(QStringLiteral("2026-12-18T23:00:00")));
    QCOMPARE(BandController::nextStartMs(1380, 420,
                                         ms(QStringLiteral("2026-12-18T23:30:00"))),
             ms(QStringLiteral("2026-12-19T23:00:00")));
    // Exactly at bedtime the window has started already.
    QCOMPARE(BandController::nextStartMs(1380, 420,
                                         ms(QStringLiteral("2026-12-18T23:00:00"))),
             ms(QStringLiteral("2026-12-19T23:00:00")));
    QCOMPARE(BandController::nextStartMs(780, 900,
                                         ms(QStringLiteral("2026-12-18T16:00:00"))),
             ms(QStringLiteral("2026-12-19T13:00:00")));
    QCOMPARE(BandController::nextStartMs(420, 420, 0), qint64(-1));
    QCOMPARE(BandController::nextStartMs(1440, 420, 0), qint64(-1));
}

void TestBandController::testWindowAcrossDst()
{
    // The window follows the wall clock: an hour shorter across the spring
    // change and an hour longer across the autumn one.
    const qint64 hour = 3600 * 1000;
    BandController::Window spring = BandController::windowAt(
        1380, 420, ms(QStringLiteral("2026-03-08T05:00:00")));
    QVERIFY(spring.valid);
    QCOMPARE(spring.startMs, ms(QStringLiteral("2026-03-07T23:00:00")));
    QCOMPARE(spring.endMs, ms(QStringLiteral("2026-03-08T07:00:00")));
    QCOMPARE(spring.endMs - spring.startMs, 7 * hour);

    BandController::Window autumn = BandController::windowAt(
        1380, 420, ms(QStringLiteral("2026-11-01T05:00:00")));
    QVERIFY(autumn.valid);
    QCOMPARE(autumn.startMs, ms(QStringLiteral("2026-10-31T23:00:00")));
    QCOMPARE(autumn.endMs, ms(QStringLiteral("2026-11-01T07:00:00")));
    QCOMPARE(autumn.endMs - autumn.startMs, 9 * hour);

    // The evening before the spring change: the next bedtime is 23:00 local
    // even though the day has 23 hours.
    QCOMPARE(BandController::nextStartMs(
                 1380, 420, ms(QStringLiteral("2026-03-07T12:00:00"))),
             ms(QStringLiteral("2026-03-07T23:00:00")));
    QCOMPARE(BandController::nextStartMs(
                 1380, 420, ms(QStringLiteral("2026-03-08T12:00:00"))),
             ms(QStringLiteral("2026-03-08T23:00:00")));

    // A bedtime in the skipped hour starts an hour later instead of never.
    const qint64 start = BandController::nextStartMs(
        150, 360, ms(QStringLiteral("2026-03-07T12:00:00")));
    QVERIFY(start >= ms(QStringLiteral("2026-03-08T03:00:00")));
    QVERIFY(start <= ms(QStringLiteral("2026-03-08T04:00:00")));
    const BandController::Window gap = BandController::windowAt(
        150, 360, ms(QStringLiteral("2026-03-08T05:00:00")));
    QVERIFY(gap.valid);
    QCOMPARE(gap.endMs, ms(QStringLiteral("2026-03-08T06:00:00")));

    // The wall-clock window moves with a clock change: the same bedtime is
    // a different instant either side of it.
    QCOMPARE(BandController::nextStartMs(
                 1380, 420, ms(QStringLiteral("2026-03-01T12:00:00"))) -
                 ms(QStringLiteral("2026-03-01T12:00:00")),
             11 * hour);
}

// ── Wake epoch ────────────────────────────────────────────────────────────

void TestBandController::testWakeEpoch_data()
{
    QTest::addColumn<int>("bed");
    QTest::addColumn<int>("wake");
    QTest::addColumn<QString>("now");
    QTest::addColumn<qint64>("alarmAfterS");
    QTest::addColumn<qint64>("expectedAfterS");

    // alarmAfterS 0: no user alarm.
    QTest::newRow("window end")
        << 1380 << 420 << QStringLiteral("2026-12-18T02:00:00")
        << qint64(0) << qint64(5 * 3600);
    QTest::newRow("seven hours at most")
        << 1320 << 720 << QStringLiteral("2026-12-17T23:00:00")
        << qint64(0) << qint64(25200);
    QTest::newRow("just under seven hours")
        << 1380 << 420 << QStringLiteral("2026-12-18T00:00:00")
        << qint64(0) << qint64(7 * 3600);
    QTest::newRow("alarm before window end")
        << 1380 << 420 << QStringLiteral("2026-12-18T02:00:00")
        << qint64(4 * 3600) << qint64(4 * 3600 - 120);
    QTest::newRow("alarm after window end")
        << 1380 << 420 << QStringLiteral("2026-12-18T02:00:00")
        << qint64(6 * 3600) << qint64(5 * 3600);
    QTest::newRow("alarm inside seven hours")
        << 1320 << 720 << QStringLiteral("2026-12-17T23:00:00")
        << qint64(3 * 3600) << qint64(3 * 3600 - 120);
    QTest::newRow("window end nearer than the floor")
        << 1380 << 420 << QStringLiteral("2026-12-18T06:59:00")
        << qint64(0) << qint64(240);
    QTest::newRow("alarm nearer than the floor")
        << 1380 << 420 << QStringLiteral("2026-12-18T02:00:00")
        << qint64(300) << qint64(240);
    QTest::newRow("alarm just past the floor")
        << 1380 << 420 << QStringLiteral("2026-12-18T02:00:00")
        << qint64(361) << qint64(241);
    QTest::newRow("alarm exactly at the floor")
        << 1380 << 420 << QStringLiteral("2026-12-18T02:00:00")
        << qint64(360) << qint64(240);
}

void TestBandController::testWakeEpoch()
{
    QFETCH(int, bed);
    QFETCH(int, wake);
    QFETCH(QString, now);
    QFETCH(qint64, alarmAfterS);
    QFETCH(qint64, expectedAfterS);

    Rig rig(now);
    rig.extraState.insert(QStringLiteral("bedtime_minute"), bed);
    rig.extraState.insert(QStringLiteral("wake_minute"), wake);
    rig.alarm = {true, alarmAfterS ? rig.wallMs / 1000 + alarmAfterS : 0};
    rig.begin(true);
    QCOMPARE(windowWake(*rig.band, rig.wallMs),
             rig.wallMs / 1000 + expectedAfterS);
}

// ── Vetoes ────────────────────────────────────────────────────────────────

void TestBandController::testVetoes_data()
{
    QTest::addColumn<QString>("mutation");
    QTest::addColumn<qint64>("param");
    QTest::addColumn<QString>("now");
    QTest::addColumn<QStringList>("expected");

    const QString night = QStringLiteral("2026-12-18T02:00:00");
    QTest::newRow("all clear") << QString() << qint64(0) << night
                               << QStringList();
    QTest::newRow("charger") << QStringLiteral("charger") << qint64(0)
                             << night << QStringList{"charger"};
    QTest::newRow("display on") << QStringLiteral("display") << qint64(0)
                                << night << QStringList{"display_on"};
    QTest::newRow("lease") << QStringLiteral("lease") << qint64(0) << night
                           << QStringList{"lease"};
    QTest::newRow("alarm unknown")
        << QStringLiteral("alarm_unknown") << qint64(0) << night
        << QStringList{"alarm_soon"};
    QTest::newRow("alarm soon")
        << QStringLiteral("alarm") << qint64(300) << night
        << QStringList{"alarm_soon", "window_too_short"};
    QTest::newRow("alarm one second inside the limit")
        << QStringLiteral("alarm") << qint64(359) << night
        << QStringList{"alarm_soon", "window_too_short"};
    QTest::newRow("alarm at the limit")
        << QStringLiteral("alarm") << qint64(360) << night
        << QStringList{"window_too_short"};
    QTest::newRow("alarm leaves exactly 45 minutes")
        << QStringLiteral("alarm") << qint64(2820) << night
        << QStringList();
    QTest::newRow("alarm leaves under 45 minutes")
        << QStringLiteral("alarm") << qint64(2819) << night
        << QStringList{"window_too_short"};
    QTest::newRow("rtc invalid") << QStringLiteral("rtc") << qint64(0)
                                 << night << QStringList{"rtc_invalid"};
    QTest::newRow("battery low") << QStringLiteral("battery") << qint64(9)
                                 << night << QStringList{"battery_low"};
    QTest::newRow("battery at the minimum")
        << QStringLiteral("battery") << qint64(10) << night << QStringList();
    QTest::newRow("battery unknown")
        << QStringLiteral("battery") << qint64(-1) << night
        << QStringList{"battery_low"};
    QTest::newRow("helper missing") << QStringLiteral("helper") << qint64(0)
                                    << night
                                    << QStringList{"helper_missing"};
    QTest::newRow("helper not executable")
        << QStringLiteral("helper_mode") << qint64(0) << night
        << QStringList{"helper_missing"};
    QTest::newRow("unit missing") << QStringLiteral("unit") << qint64(0)
                                  << night << QStringList{"helper_missing"};
    QTest::newRow("window too short")
        << QString() << qint64(0) << QStringLiteral("2026-12-18T06:15:01")
        << QStringList{"window_too_short"};
    QTest::newRow("window just long enough")
        << QString() << qint64(0) << QStringLiteral("2026-12-18T06:15:00")
        << QStringList();
    QTest::newRow("exit hook missing")
        << QStringLiteral("hook") << qint64(0) << night
        << QStringList{"exit_hook_missing"};
    QTest::newRow("suppressed") << QStringLiteral("suppressed") << qint64(0)
                                << night << QStringList{"suppressed"};
    QTest::newRow("several")
        << QStringLiteral("several") << qint64(0) << night
        << QStringList{"charger", "display_on", "battery_low"};
}

void TestBandController::testVetoes()
{
    QFETCH(QString, mutation);
    QFETCH(qint64, param);
    QFETCH(QString, now);
    QFETCH(QStringList, expected);

    Rig rig(now);
    const qint64 nowS = rig.wallMs / 1000;
    if (mutation == QLatin1String("charger") ||
        mutation == QLatin1String("several")) {
        rig.charger = true;
    }
    if (mutation == QLatin1String("display") ||
        mutation == QLatin1String("several")) {
        rig.displayOn = true;
    }
    if (mutation == QLatin1String("lease"))
        rig.lease = true;
    if (mutation == QLatin1String("alarm_unknown"))
        rig.alarm = {false, 0};
    if (mutation == QLatin1String("alarm"))
        rig.alarm = {true, nowS + param};
    if (mutation == QLatin1String("rtc"))
        rig.minValid = nowS + 1;
    if (mutation == QLatin1String("battery"))
        rig.battery = int(param);
    if (mutation == QLatin1String("several"))
        rig.battery = 3;
    if (mutation == QLatin1String("helper"))
        QVERIFY(QFile::remove(rig.paths.helper));
    if (mutation == QLatin1String("helper_mode"))
        QVERIFY(QFile::setPermissions(
            rig.paths.helper,
            QFileDevice::ReadOwner | QFileDevice::WriteOwner));
    if (mutation == QLatin1String("unit"))
        QVERIFY(QFile::remove(rig.paths.unitFiles.first()));
    if (mutation == QLatin1String("hook"))
        QVERIFY(QFile::remove(rig.paths.exitHook));
    if (mutation == QLatin1String("suppressed")) {
        rig.extraState.insert(
            QStringLiteral("cancelled_window_start_ms"),
            static_cast<double>(ms(QStringLiteral("2026-12-17T23:00:00"))));
    }
    rig.begin(true);
    QCOMPARE(windowVetoes(*rig.band, rig.wallMs), expected);
}

void TestBandController::testAvailable()
{
    Rig rig;
    rig.begin(true);
    QVERIFY(rig.json().value(QStringLiteral("available")).toBool());
    QVERIFY(QFile::remove(rig.paths.exitHook));
    QVERIFY(!rig.json().value(QStringLiteral("available")).toBool());
    QVERIFY(rig.vetoes().contains(QStringLiteral("exit_hook_missing")));

    Rig noHelper;
    noHelper.beginNoState();
    QVERIFY(QFile::remove(noHelper.paths.helper));
    QVERIFY(!noHelper.json().value(QStringLiteral("available")).toBool());

    Rig noUnit;
    noUnit.beginNoState();
    QVERIFY(QFile::remove(noUnit.paths.unitFiles.first()));
    QVERIFY(!noUnit.json().value(QStringLiteral("available")).toBool());
}

void TestBandController::testJsonShape()
{
    Rig rig;
    rig.charger = true;
    rig.displayOn = true;
    rig.beginNoState();

    QJsonObject object = rig.json();
    QCOMPARE(object.keys(),
             (QStringList{"available", "bedtime_minute", "enabled",
                          "estimated_percent_per_hour_max",
                          "estimated_percent_per_hour_min", "heart_rate",
                          "heart_rate_supported", "last",
                          "min_battery_percent", "next_entry_epoch",
                          "next_wake_epoch", "state", "tilt_to_wake",
                          "vetoes", "wake_minute"}));
    QCOMPARE(object.value(QStringLiteral("tilt_to_wake")).toBool(), false);
    QCOMPARE(object.value(QStringLiteral("heart_rate")).toBool(), false);
    QCOMPARE(object.value(QStringLiteral("heart_rate_supported")).toBool(),
             false);
    QCOMPARE(object.value(QStringLiteral("enabled")).toBool(), false);
    QCOMPARE(object.value(QStringLiteral("bedtime_minute")).toInt(), 1380);
    QCOMPARE(object.value(QStringLiteral("wake_minute")).toInt(), 420);
    QCOMPARE(object.value(QStringLiteral("min_battery_percent")).toInt(), 10);
    QCOMPARE(object.value(QStringLiteral("state")).toString(),
             QStringLiteral("disabled"));
    QCOMPARE(object.value(QStringLiteral("next_entry_epoch")).toDouble(), 0.0);
    QCOMPARE(object.value(QStringLiteral("next_wake_epoch")).toDouble(), 0.0);
    QCOMPARE(object.value(QStringLiteral("estimated_percent_per_hour_min"))
                 .toDouble(), 0.06);
    QCOMPARE(object.value(QStringLiteral("estimated_percent_per_hour_max"))
                 .toDouble(), 0.31);
    // Disabled, the vetoes are still reported, without the window ones.
    QCOMPARE(rig.vetoes(), (QStringList{"charger", "display_on"}));
    QCOMPARE(object.value(QStringLiteral("last")).toObject().keys(),
             (QStringList{"detail", "entry_epoch", "exit_cause", "hook",
                          "reason", "wake_epoch"}));
    const QJsonObject last = object.value(QStringLiteral("last")).toObject();
    QCOMPARE(last.value(QStringLiteral("reason")).toString(),
             QStringLiteral("unknown"));
    QCOMPARE(last.value(QStringLiteral("exit_cause")).toString(),
             QStringLiteral("unknown"));
    QCOMPARE(last.value(QStringLiteral("hook")).toString(),
             QStringLiteral("unknown"));

    // Enabled by day: armed for the next bedtime.
    Rig day(QStringLiteral("2026-12-18T12:00:00"));
    day.begin(true);
    object = day.json();
    QCOMPARE(object.value(QStringLiteral("state")).toString(),
             QStringLiteral("armed"));
    QCOMPARE(qint64(object.value(QStringLiteral("next_entry_epoch"))
                        .toDouble()),
             epoch(QStringLiteral("2026-12-18T23:00:00")));
    QCOMPARE(object.value(QStringLiteral("next_wake_epoch")).toDouble(), 0.0);

    // Enabled in the window: the entry and the wake it plans.
    Rig night;
    night.begin(true);
    object = night.json();
    QCOMPARE(object.value(QStringLiteral("state")).toString(),
             QStringLiteral("waiting_idle"));
    QCOMPARE(qint64(object.value(QStringLiteral("next_entry_epoch"))
                        .toDouble()),
             night.wallMs / 1000 + 600);
    QCOMPARE(qint64(object.value(QStringLiteral("next_wake_epoch"))
                        .toDouble()),
             epoch(QStringLiteral("2026-12-18T07:00:00")));
    QVERIFY(night.vetoes().isEmpty());
}

// ── Timers ────────────────────────────────────────────────────────────────

void TestBandController::testDisabledArmsNothing()
{
    Rig rig(QStringLiteral("2026-12-18T12:00:00"));
    rig.beginNoState();
    QCOMPARE(rig.band->state(), BandController::State::Disabled);
    QCOMPARE(rig.windowTimer->armCalls, 0);
    QCOMPARE(rig.entryTimer->armCalls, 0);

    rig.displayOn = true;
    rig.band->onEnvironmentChanged();
    rig.displayOn = false;
    rig.band->onEnvironmentChanged();
    rig.battery = 50;
    rig.band->onEnvironmentChanged();
    QCOMPARE(rig.windowTimer->armCalls, 0);
    QCOMPARE(rig.entryTimer->armCalls, 0);
    QVERIFY(!rig.windowTimer->armed());
    QVERIFY(!rig.entryTimer->armed());

    // Enabled by day: the bedtime timer only.
    QVERIFY(rig.band->setSchedule(QStringLiteral("{\"enabled\":true}")));
    QVERIFY(rig.windowTimer->armed());
    QCOMPARE(rig.windowTimer->atMs, ms(QStringLiteral("2026-12-18T23:00:00")));
    QCOMPARE(rig.entryTimer->armCalls, 0);

    // Disabled again: nothing stays armed.
    QVERIFY(rig.band->setSchedule(QStringLiteral("{\"enabled\":false}")));
    QVERIFY(!rig.windowTimer->armed());
    QVERIFY(!rig.entryTimer->armed());
    QCOMPARE(rig.band->state(), BandController::State::Disabled);
}

void TestBandController::testWindowTimer()
{
    Rig rig(QStringLiteral("2026-12-18T12:00:00"));
    rig.begin(true);
    QCOMPARE(rig.band->state(), BandController::State::Armed);
    QVERIFY(rig.windowTimer->armed());
    QCOMPARE(rig.windowTimer->atMs, ms(QStringLiteral("2026-12-18T23:00:00")));
    QVERIFY(!rig.entryTimer->armed());

    // The clock was set: the due time is worked out again.
    rig.wallMs = ms(QStringLiteral("2026-12-19T12:00:00"));
    rig.windowTimer->fire(true);
    QVERIFY(rig.windowTimer->armed());
    QCOMPARE(rig.windowTimer->atMs, ms(QStringLiteral("2026-12-19T23:00:00")));
    QCOMPARE(rig.band->state(), BandController::State::Armed);

    // Bedtime: the window starts and the watch has been quiet all along.
    rig.advance(ms(QStringLiteral("2026-12-19T23:00:00")) - rig.wallMs);
    rig.windowTimer->fire(false);
    QCOMPARE(rig.band->state(), BandController::State::WaitingIdle);
    QVERIFY(rig.entryTimer->armed());
    QCOMPARE(rig.entryTimer->atMs, rig.wallMs + 1);
    QVERIFY(rig.windowTimer->armed());
    QCOMPARE(rig.windowTimer->atMs, ms(QStringLiteral("2026-12-20T23:00:00")));

    // The display was on when the window started: no entry is planned.
    Rig lit(QStringLiteral("2026-12-18T22:00:00"));
    lit.displayOn = true;
    lit.begin(true);
    lit.advance(3600 * 1000);
    lit.windowTimer->fire(false);
    QVERIFY(!lit.entryTimer->armed());
    QCOMPARE(lit.band->state(), BandController::State::Armed);
    lit.displayOn = false;
    lit.band->onEnvironmentChanged();
    QVERIFY(lit.entryTimer->armed());
    QCOMPARE(lit.entryTimer->atMs, lit.wallMs + 600000);
}

void TestBandController::testIdleTimer_data()
{
    QTest::addColumn<int>("source");
    QTest::newRow("display") << 0;
    QTest::newRow("lease") << 1;
    QTest::newRow("charger") << 2;
}

void TestBandController::testIdleTimer()
{
    QFETCH(int, source);
    Rig rig;
    rig.begin(true);
    const auto set = [&](bool on) {
        if (source == 0)
            rig.displayOn = on;
        else if (source == 1)
            rig.lease = on;
        else
            rig.charger = on;
        rig.band->onEnvironmentChanged();
    };

    QVERIFY(rig.entryTimer->armed());
    const qint64 first = rig.wallMs + 600000;
    QCOMPARE(rig.entryTimer->atMs, first);
    QCOMPARE(rig.band->state(), BandController::State::WaitingIdle);

    // An event that changes nothing does not move the due time.
    rig.advance(120000);
    rig.band->onEnvironmentChanged();
    QVERIFY(rig.entryTimer->armed());
    QCOMPARE(rig.entryTimer->atMs, first);

    // A wake cancels the wait.
    set(true);
    QVERIFY(!rig.entryTimer->armed());
    QCOMPARE(rig.band->state(), BandController::State::Armed);

    // The wait begins again, in full, once the watch is quiet.
    rig.advance(30000);
    set(false);
    QVERIFY(rig.entryTimer->armed());
    QCOMPARE(rig.entryTimer->atMs, rig.wallMs + 600000);
    QCOMPARE(rig.band->state(), BandController::State::WaitingIdle);
    QCOMPARE(rig.launches, 0);
}

void TestBandController::testIdleNotArmedNearWindowEnd_data()
{
    QTest::addColumn<QString>("now");
    QTest::addColumn<bool>("armed");
    // The entry would be tried ten minutes on: 45 minutes must be left then.
    QTest::newRow("room to spare")
        << QStringLiteral("2026-12-18T06:00:00") << true;
    QTest::newRow("exactly enough")
        << QStringLiteral("2026-12-18T06:05:00") << true;
    QTest::newRow("a second short")
        << QStringLiteral("2026-12-18T06:05:01") << false;
    QTest::newRow("window nearly over")
        << QStringLiteral("2026-12-18T06:50:00") << false;
    QTest::newRow("outside the window")
        << QStringLiteral("2026-12-18T12:00:00") << false;
}

void TestBandController::testIdleNotArmedNearWindowEnd()
{
    QFETCH(QString, now);
    QFETCH(bool, armed);
    Rig rig(now);
    rig.begin(true);
    QCOMPARE(rig.entryTimer->armed(), armed);
    QCOMPARE(rig.band->state(), armed ? BandController::State::WaitingIdle
                                      : BandController::State::Armed);
}

void TestBandController::testClockSetKeepsIdleOnBootClock()
{
    Rig rig;
    rig.begin(true);
    QCOMPARE(rig.entryTimer->atMs, rig.wallMs + 600000);
    // A phone sync moves the wall clock an hour; the boot clock does not
    // move, so ten minutes are still due.
    rig.wallMs += 3600 * 1000;
    rig.entryTimer->fire(true);
    QVERIFY(rig.entryTimer->armed());
    QCOMPARE(rig.entryTimer->atMs, rig.wallMs + 600000);
    QCOMPARE(rig.launches, 0);
}

// ── Entry ─────────────────────────────────────────────────────────────────

void TestBandController::testEntryWritesRequestAndLaunches()
{
    Rig rig;
    rig.begin(true);
    QCOMPARE(rig.entryTimer->atMs, rig.wallMs + 600000);
    rig.advance(600000);
    rig.entryTimer->fire();

    const qint64 issued = rig.wallMs / 1000;
    const qint64 wake = epoch(QStringLiteral("2026-12-18T07:00:00"));
    QCOMPARE(rig.launches, 1);
    QVERIFY(rig.requestAtLaunch);
    QVERIFY(!rig.abortAtLaunch);
    QCOMPARE(rig.request(),
             QStringLiteral("issued_unix=%1\nexpires_unix=%2\n"
                            "wake_epoch=%3\nreason=window\ntilt=0\n")
                 .arg(issued).arg(issued + 60).arg(wake));
    QVERIFY(QFileInfo(rig.requestPath()).permissions() &
            QFileDevice::ReadOther);
    // Written atomically: nothing else is left in the directory.
    QCOMPARE(QDir(rig.paths.requestDir)
                 .entryList(QDir::Files | QDir::NoDotAndDotDot),
             QStringList{"request"});

    // The entry is on disk before the helper starts: the AP does not come
    // back to write it afterwards.
    const QJsonObject saved = QJsonDocument::fromJson(rig.stateAtLaunch)
                                  .object()
                                  .value(QStringLiteral("last_entry"))
                                  .toObject();
    QCOMPARE(qint64(saved.value(QStringLiteral("entry_epoch")).toDouble()),
             issued);
    QCOMPARE(qint64(saved.value(QStringLiteral("wake_epoch")).toDouble()),
             wake);
    QCOMPARE(saved.value(QStringLiteral("reason")).toString(),
             QStringLiteral("window"));

    QCOMPARE(rig.band->state(), BandController::State::Entering);
    QVERIFY(!rig.entryTimer->armed());
    const QJsonObject object = rig.json();
    QCOMPARE(object.value(QStringLiteral("state")).toString(),
             QStringLiteral("entering"));
    QCOMPARE(qint64(object.value(QStringLiteral("next_wake_epoch"))
                        .toDouble()), wake);
    QVERIFY(object.value(QStringLiteral("vetoes")).toArray().isEmpty());
    const QJsonObject last = object.value(QStringLiteral("last")).toObject();
    QCOMPARE(qint64(last.value(QStringLiteral("entry_epoch")).toDouble()),
             issued);
    QCOMPARE(qint64(last.value(QStringLiteral("wake_epoch")).toDouble()),
             wake);
    QCOMPARE(last.value(QStringLiteral("reason")).toString(),
             QStringLiteral("window"));

    // The helper powers the AP off, so a unit that is still running is the
    // only sign of success there is.
    QVERIFY(unitCheckPending(*rig.band));
    rig.unitState = QStringLiteral("active");
    runUnitCheck(*rig.band);
    QCOMPARE(rig.band->state(), BandController::State::Entering);
    rig.unitState = QStringLiteral("activating");
    runUnitCheck(*rig.band);
    QCOMPARE(rig.band->state(), BandController::State::Entering);

    // Neither a wake nor a second timer run starts another entry.
    rig.displayOn = true;
    rig.band->onEnvironmentChanged();
    rig.entryTimer->fire();
    QCOMPARE(rig.launches, 1);
    QCOMPARE(rig.band->state(), BandController::State::Entering);
    QVERIFY(QFile::exists(rig.requestPath()));
}

void TestBandController::testVetoAtFireWaitsForEvent()
{
    Rig rig;
    rig.begin(true);
    rig.advance(600000);
    // The battery dropped, and nothing told powerd yet.
    rig.battery = 5;
    rig.entryTimer->fire();
    QCOMPARE(rig.launches, 0);
    QVERIFY(!QFile::exists(rig.requestPath()));
    QCOMPARE(rig.band->state(), BandController::State::Armed);
    QVERIFY(!rig.entryTimer->armed());
    QVERIFY(rig.vetoes().contains(QStringLiteral("battery_low")));
    // No retry loop: nothing is armed until an event comes.
    const int armCalls = rig.entryTimer->armCalls;
    rig.advance(3600000);
    QCOMPARE(rig.entryTimer->armCalls, armCalls);

    rig.battery = 50;
    rig.band->onEnvironmentChanged();
    QVERIFY(rig.entryTimer->armed());
    QCOMPARE(rig.entryTimer->atMs, rig.wallMs + 1);
    rig.entryTimer->fire();
    QCOMPARE(rig.launches, 1);
}

void TestBandController::testHelperAbortBacksOff()
{
    Rig rig;
    rig.begin(true);
    rig.advance(600000);
    rig.entryTimer->fire();
    QCOMPARE(rig.launches, 1);
    QCOMPARE(rig.band->state(), BandController::State::Entering);

    // The helper refuses: one line says why.
    spit(rig.abortPath(), "ap_busy\nsecond line\n");
    QTRY_COMPARE_WITH_TIMEOUT(rig.band->state(),
                              BandController::State::Failed, 3000);
    QVERIFY(!QFile::exists(rig.requestPath()));
    QVERIFY(!unitCheckPending(*rig.band));

    QJsonObject object = rig.json();
    QCOMPARE(object.value(QStringLiteral("state")).toString(),
             QStringLiteral("failed"));
    QCOMPARE(object.value(QStringLiteral("last")).toObject()
                 .value(QStringLiteral("detail")).toString(),
             QStringLiteral("ap_busy"));
    // At least half an hour before the next try, inside the same window.
    QVERIFY(rig.entryTimer->armed());
    QCOMPARE(rig.entryTimer->atMs, rig.wallMs + 1800 * 1000);
    QVERIFY(qint64(object.value(QStringLiteral("next_entry_epoch"))
                       .toDouble()) >= rig.wallMs / 1000 + 1800);
    QCOMPARE(rig.launches, 1);

    // Events during the back-off do not bring the entry forward.
    const qint64 backoffEndMs = rig.entryTimer->atMs;
    rig.displayOn = true;
    rig.band->onEnvironmentChanged();
    rig.advance(60000);
    rig.displayOn = false;
    rig.band->onEnvironmentChanged();
    QCOMPARE(rig.entryTimer->atMs, backoffEndMs);
    QCOMPARE(rig.band->state(), BandController::State::Failed);

    // After the back-off the entry is tried once more.
    const qint64 retryAt = rig.entryTimer->atMs;
    rig.advance(retryAt - rig.wallMs);
    rig.entryTimer->fire();
    QCOMPARE(rig.launches, 2);
    QVERIFY(!rig.abortAtLaunch);
    QCOMPARE(rig.band->state(), BandController::State::Entering);

    // A new window forgets the back-off.
    spit(rig.abortPath(), "no_alarm_guard\n");
    QTRY_COMPARE_WITH_TIMEOUT(rig.band->state(),
                              BandController::State::Failed, 3000);
    rig.advance(ms(QStringLiteral("2026-12-18T23:00:00")) - rig.wallMs);
    rig.windowTimer->fire(false);
    QCOMPARE(rig.band->state(), BandController::State::WaitingIdle);
    QCOMPARE(rig.entryTimer->atMs, rig.wallMs + 1);
}

void TestBandController::testUnitFailure_data()
{
    QTest::addColumn<QString>("unit");
    QTest::addColumn<QString>("detail");
    QTest::newRow("failed") << QStringLiteral("failed")
                            << QStringLiteral("unit_failed");
    QTest::newRow("inactive") << QStringLiteral("inactive")
                              << QStringLiteral("unit_inactive");
}

void TestBandController::testUnitFailure()
{
    QFETCH(QString, unit);
    QFETCH(QString, detail);
    Rig rig;
    rig.begin(true);
    rig.advance(600000);
    rig.entryTimer->fire();
    QCOMPARE(rig.band->state(), BandController::State::Entering);

    rig.unitState = unit;
    runUnitCheck(*rig.band);
    QCOMPARE(rig.band->state(), BandController::State::Failed);
    QVERIFY(!QFile::exists(rig.requestPath()));
    QCOMPARE(rig.json().value(QStringLiteral("last")).toObject()
                 .value(QStringLiteral("detail")).toString(), detail);
    QCOMPARE(rig.entryTimer->atMs, rig.wallMs + 1800 * 1000);

    // A helper that left an abort line before it failed is quoted instead.
    Rig other;
    other.begin(true);
    other.advance(600000);
    other.entryTimer->fire();
    QVERIFY(QDir().mkpath(other.paths.requestDir));
    other.unitState = unit;
    spit(other.abortPath(), "alarm_guard\n");
    QTRY_COMPARE_WITH_TIMEOUT(other.band->state(),
                              BandController::State::Failed, 3000);
    QCOMPARE(other.json().value(QStringLiteral("last")).toObject()
                 .value(QStringLiteral("detail")).toString(),
             QStringLiteral("alarm_guard"));
}

void TestBandController::testLaunchFailure()
{
    Rig rig;
    rig.launchOk = false;
    rig.begin(true);
    rig.advance(600000);
    rig.entryTimer->fire();
    QCOMPARE(rig.launches, 1);
    QVERIFY(!QFile::exists(rig.requestPath()));
    QCOMPARE(rig.band->state(), BandController::State::Failed);
    const QJsonObject object = rig.json();
    QCOMPARE(object.value(QStringLiteral("last")).toObject()
                 .value(QStringLiteral("detail")).toString(),
             QStringLiteral("launch_failed"));
    // The entry that never started is not kept as the last one.
    QCOMPARE(object.value(QStringLiteral("last")).toObject()
                 .value(QStringLiteral("entry_epoch")).toDouble(), 0.0);
    const QJsonObject saved = QJsonDocument::fromJson(slurp(rig.statePath))
                                  .object()
                                  .value(QStringLiteral("last_entry"))
                                  .toObject();
    QCOMPARE(saved.value(QStringLiteral("entry_epoch")).toDouble(), 0.0);
    QCOMPARE(rig.entryTimer->atMs, rig.wallMs + 1800 * 1000);
}

void TestBandController::testManualFailureHasNoBackoff()
{
    Rig rig;
    rig.beginNoState();
    QVERIFY(rig.band->enterBand(QStringLiteral("manual"))
                .value(QStringLiteral("ok")).toBool());
    rig.unitState = QStringLiteral("failed");
    runUnitCheck(*rig.band);
    // Disabled policy: nothing is waiting, and no back-off was set.
    QCOMPARE(rig.band->state(), BandController::State::Disabled);
    QCOMPARE(retryBootMs(*rig.band), qint64(0));
    QCOMPARE(rig.json().value(QStringLiteral("last")).toObject()
                 .value(QStringLiteral("detail")).toString(),
             QStringLiteral("unit_failed"));
    QVERIFY(rig.band->enterBand(QStringLiteral("manual"))
                .value(QStringLiteral("ok")).toBool());
    QCOMPARE(rig.launches, 2);

    // Enabled, in the window: the failed manual try leaves the automatic
    // entry as it was.
    Rig enabled;
    enabled.begin(true);
    enabled.advance(60000);
    QVERIFY(enabled.band->enterBand(QStringLiteral("manual:900"))
                .value(QStringLiteral("ok")).toBool());
    enabled.unitState = QStringLiteral("inactive");
    runUnitCheck(*enabled.band);
    QCOMPARE(retryBootMs(*enabled.band), qint64(0));
    QCOMPARE(enabled.band->state(), BandController::State::WaitingIdle);
}

// ── Suppression ───────────────────────────────────────────────────────────

void TestBandController::testSuppression_data()
{
    QTest::addColumn<QString>("entry");
    QTest::addColumn<QString>("wake");
    QTest::addColumn<QString>("logAt");
    QTest::addColumn<QString>("logText");
    QTest::addColumn<bool>("charger");
    QTest::addColumn<QString>("cause");
    QTest::addColumn<QString>("hook");
    QTest::addColumn<bool>("suppressed");

    const QString none;
    const QString entry = QStringLiteral("2026-12-18T00:10:00");
    const QString wake = QStringLiteral("2026-12-18T07:00:00");
    QTest::newRow("key exit")
        << entry << wake << QStringLiteral("2026-12-18T00:40:00")
        << QStringLiteral("PASS exited") << false << QStringLiteral("key")
        << QStringLiteral("pass") << true;
    QTest::newRow("charger exit")
        << entry << wake << QStringLiteral("2026-12-18T00:40:00")
        << QStringLiteral("PASS exited") << true << QStringLiteral("charger")
        << QStringLiteral("pass") << true;
    QTest::newRow("rtc exit")
        << QStringLiteral("2026-12-17T23:30:00")
        << QStringLiteral("2026-12-18T00:30:00")
        << QStringLiteral("2026-12-18T00:30:20")
        << QStringLiteral("PASS exited") << false << QStringLiteral("rtc")
        << QStringLiteral("pass") << false;
    QTest::newRow("rtc exit with the charger on")
        << QStringLiteral("2026-12-17T23:30:00")
        << QStringLiteral("2026-12-18T00:30:00")
        << QStringLiteral("2026-12-18T00:30:20")
        << QStringLiteral("PASS exited") << true << QStringLiteral("rtc")
        << QStringLiteral("pass") << false;
    QTest::newRow("rtc exit three minutes early")
        << QStringLiteral("2026-12-17T23:30:00")
        << QStringLiteral("2026-12-18T00:30:00")
        << QStringLiteral("2026-12-18T00:27:00")
        << QStringLiteral("PASS exited") << false << QStringLiteral("rtc")
        << QStringLiteral("pass") << false;
    QTest::newRow("key exit just before that")
        << QStringLiteral("2026-12-17T23:30:00")
        << QStringLiteral("2026-12-18T00:30:00")
        << QStringLiteral("2026-12-18T00:26:59")
        << QStringLiteral("PASS exited") << false << QStringLiteral("key")
        << QStringLiteral("pass") << true;
    QTest::newRow("explicit key cause")
        << entry << wake << QStringLiteral("2026-12-18T06:59:00")
        << QStringLiteral("PASS cause=key") << false << QStringLiteral("key")
        << QStringLiteral("pass") << true;
    QTest::newRow("explicit rtc cause")
        << entry << wake << QStringLiteral("2026-12-18T00:40:00")
        << QStringLiteral("PASS cause=rtc") << false << QStringLiteral("rtc")
        << QStringLiteral("pass") << false;
    QTest::newRow("hook failed")
        << entry << wake << QStringLiteral("2026-12-18T00:40:00")
        << QStringLiteral("FAIL clock-unset") << false << QStringLiteral("key")
        << QStringLiteral("fail") << true;
    QTest::newRow("exit of an earlier window")
        << QStringLiteral("2026-12-16T01:00:00")
        << QStringLiteral("2026-12-16T07:00:00")
        << QStringLiteral("2026-12-16T01:30:00")
        << QStringLiteral("PASS exited") << false << QStringLiteral("key")
        << QStringLiteral("pass") << false;
    QTest::newRow("rtc exit of an earlier window")
        << QStringLiteral("2026-12-16T01:00:00")
        << QStringLiteral("2026-12-16T07:00:00")
        << QStringLiteral("2026-12-16T07:00:00")
        << QStringLiteral("PASS cause=rtc") << false << QStringLiteral("rtc")
        << QStringLiteral("pass") << false;
    QTest::newRow("no log, booted since")
        << QStringLiteral("2026-12-17T23:05:00") << wake << none << none
        << false << QStringLiteral("key") << QStringLiteral("unknown") << true;
    QTest::newRow("no log, not booted since")
        << QStringLiteral("2026-12-18T01:59:00") << wake << none << none
        << false << QStringLiteral("unknown") << QStringLiteral("unknown")
        << false;
    QTest::newRow("log older than the entry")
        << QStringLiteral("2026-12-18T01:59:00") << wake
        << QStringLiteral("2026-12-17T20:00:00")
        << QStringLiteral("PASS exited") << false << QStringLiteral("unknown")
        << QStringLiteral("unknown") << false;
    QTest::newRow("never entered")
        << none << none << none << none << false << QStringLiteral("unknown")
        << QStringLiteral("unknown") << false;
}

void TestBandController::testSuppression()
{
    QFETCH(QString, entry);
    QFETCH(QString, wake);
    QFETCH(QString, logAt);
    QFETCH(QString, logText);
    QFETCH(bool, charger);
    QFETCH(QString, cause);
    QFETCH(QString, hook);
    QFETCH(bool, suppressed);

    // The watch has been up since 23:13:20.
    Rig rig;
    rig.charger = charger;
    if (!entry.isEmpty())
        rig.lastEntry(epoch(entry), epoch(wake));
    if (!logAt.isEmpty()) {
        rig.exitLog(QStringLiteral("%1 earlier line\n%2 %3\n")
                        .arg(epoch(QStringLiteral("2026-12-10T00:00:00")))
                        .arg(epoch(logAt))
                        .arg(logText));
    }
    rig.begin(true);

    const QJsonObject object = rig.json();
    const QJsonObject last = object.value(QStringLiteral("last")).toObject();
    QCOMPARE(last.value(QStringLiteral("exit_cause")).toString(), cause);
    QCOMPARE(last.value(QStringLiteral("hook")).toString(), hook);
    if (hook == QLatin1String("fail")) {
        QVERIFY(last.value(QStringLiteral("detail")).toString()
                    .contains(QStringLiteral("FAIL clock-unset")));
    }
    QCOMPARE(object.value(QStringLiteral("state")).toString() ==
                 QLatin1String("suppressed"), suppressed);
    QCOMPARE(rig.vetoes().contains(QStringLiteral("suppressed")),
             suppressed);
    if (suppressed) {
        QVERIFY(!rig.entryTimer->armed());
        QCOMPARE(qint64(object.value(QStringLiteral("next_entry_epoch"))
                            .toDouble()),
                 epoch(QStringLiteral("2026-12-18T23:00:00")));
    } else if (!charger) {
        QCOMPARE(object.value(QStringLiteral("state")).toString(),
                 QStringLiteral("waiting_idle"));
        // After an RTC wake in this window BAND comes back sooner.
        const bool soon = cause == QLatin1String("rtc") &&
            epoch(entry) > epoch(QStringLiteral("2026-12-17T08:00:00"));
        QCOMPARE(rig.entryTimer->atMs,
                 rig.wallMs + (soon ? 120000 : 600000));
    }
    if (!entry.isEmpty()) {
        QCOMPARE(qint64(last.value(QStringLiteral("entry_epoch")).toDouble()),
                 epoch(entry));
        QCOMPARE(qint64(last.value(QStringLiteral("wake_epoch")).toDouble()),
                 epoch(wake));
        QCOMPARE(last.value(QStringLiteral("reason")).toString(),
                 QStringLiteral("window"));
    }
}

void TestBandController::testSuppressionEndsWithWindow()
{
    Rig rig;
    rig.lastEntry(epoch(QStringLiteral("2026-12-18T00:10:00")),
                  epoch(QStringLiteral("2026-12-18T07:00:00")));
    rig.exitLog(QStringLiteral("%1 PASS exited\n")
                    .arg(epoch(QStringLiteral("2026-12-18T00:40:00"))));
    rig.begin(true);
    QCOMPARE(rig.band->state(), BandController::State::Suppressed);
    QVERIFY(rig.windowTimer->armed());
    QCOMPARE(rig.windowTimer->atMs, ms(QStringLiteral("2026-12-18T23:00:00")));

    // Through the rest of the window nothing changes it.
    rig.displayOn = true;
    rig.band->onEnvironmentChanged();
    rig.displayOn = false;
    rig.band->onEnvironmentChanged();
    QCOMPARE(rig.band->state(), BandController::State::Suppressed);
    QVERIFY(!rig.entryTimer->armed());

    // The next window starts clean.
    rig.advance(ms(QStringLiteral("2026-12-18T23:00:00")) - rig.wallMs);
    rig.windowTimer->fire(false);
    QCOMPARE(rig.band->state(), BandController::State::WaitingIdle);
    QVERIFY(rig.entryTimer->armed());
    QVERIFY(!rig.vetoes().contains(QStringLiteral("suppressed")));
}

// ── Policy ────────────────────────────────────────────────────────────────

void TestBandController::testPolicyValidation_data()
{
    QTest::addColumn<QString>("json");
    QTest::addColumn<bool>("accepted");
    QTest::addColumn<bool>("changes");

    QTest::newRow("enable") << QStringLiteral("{\"enabled\":true}")
                            << true << true;
    QTest::newRow("bedtime") << QStringLiteral("{\"bedtime_minute\":1320}")
                             << true << true;
    QTest::newRow("wake to midnight")
        << QStringLiteral("{\"wake_minute\":0}") << true << true;
    QTest::newRow("battery minimum")
        << QStringLiteral("{\"min_battery_percent\":5}") << true << true;
    QTest::newRow("battery maximum")
        << QStringLiteral("{\"min_battery_percent\":90}") << true << true;
    QTest::newRow("all four")
        << QStringLiteral("{\"enabled\":true,\"bedtime_minute\":1350,"
                          "\"wake_minute\":390,\"min_battery_percent\":15}")
        << true << true;
    QTest::newRow("daytime window")
        << QStringLiteral("{\"bedtime_minute\":780,\"wake_minute\":900}")
        << true << true;
    QTest::newRow("heart rate on")
        << QStringLiteral("{\"heart_rate\":true}") << true << true;
    QTest::newRow("heart rate already off")
        << QStringLiteral("{\"heart_rate\":false}") << true << false;
    QTest::newRow("tilt to wake on")
        << QStringLiteral("{\"tilt_to_wake\":true}") << true << true;
    QTest::newRow("tilt to wake as a number")
        << QStringLiteral("{\"tilt_to_wake\":1}") << false << false;
    QTest::newRow("empty object") << QStringLiteral("{}") << true << false;
    QTest::newRow("same values")
        << QStringLiteral("{\"enabled\":false,\"bedtime_minute\":1380}")
        << true << false;
    QTest::newRow("enabled as text")
        << QStringLiteral("{\"enabled\":\"yes\"}") << false << false;
    QTest::newRow("enabled as number")
        << QStringLiteral("{\"enabled\":1}") << false << false;
    QTest::newRow("bedtime too large")
        << QStringLiteral("{\"bedtime_minute\":1440}") << false << false;
    QTest::newRow("bedtime negative")
        << QStringLiteral("{\"bedtime_minute\":-1}") << false << false;
    QTest::newRow("bedtime fraction")
        << QStringLiteral("{\"bedtime_minute\":12.5}") << false << false;
    QTest::newRow("bedtime as text")
        << QStringLiteral("{\"bedtime_minute\":\"1380\"}") << false << false;
    QTest::newRow("bedtime equals wake")
        << QStringLiteral("{\"bedtime_minute\":420}") << false << false;
    QTest::newRow("both equal")
        << QStringLiteral("{\"bedtime_minute\":600,\"wake_minute\":600}")
        << false << false;
    QTest::newRow("battery too low")
        << QStringLiteral("{\"min_battery_percent\":4}") << false << false;
    QTest::newRow("battery too high")
        << QStringLiteral("{\"min_battery_percent\":91}") << false << false;
    QTest::newRow("heart rate as a number")
        << QStringLiteral("{\"heart_rate\":1}") << false << false;
    QTest::newRow("heart rate as a string")
        << QStringLiteral("{\"heart_rate\":\"true\"}") << false << false;
    QTest::newRow("unknown key") << QStringLiteral("{\"unknown\":1}")
                                 << false << false;
    QTest::newRow("internal key")
        << QStringLiteral("{\"idle_before_enter_s\":5}") << false << false;
    QTest::newRow("good key with a bad one")
        << QStringLiteral("{\"enabled\":true,\"bedtime_minute\":99999}")
        << false << false;
    QTest::newRow("good key with an unknown one")
        << QStringLiteral("{\"enabled\":true,\"extra\":0}") << false << false;
    QTest::newRow("array") << QStringLiteral("[]") << false << false;
    QTest::newRow("string") << QStringLiteral("\"x\"") << false << false;
    QTest::newRow("not json") << QStringLiteral("enabled=true")
                              << false << false;
    QTest::newRow("empty") << QString() << false << false;
}

void TestBandController::testPolicyValidation()
{
    QFETCH(QString, json);
    QFETCH(bool, accepted);
    QFETCH(bool, changes);

    Rig rig(QStringLiteral("2026-12-18T12:00:00"));
    rig.beginNoState();
    const BandController::Policy before = rig.band->policy();
    const QJsonObject shown = rig.json();
    QSignalSpy spy(rig.band.get(), &BandController::changed);

    QCOMPARE(rig.band->setSchedule(json), accepted);
    QCOMPARE(spy.count() > 0, changes);
    if (!accepted) {
        const BandController::Policy after = rig.band->policy();
        QCOMPARE(after.enabled, before.enabled);
        QCOMPARE(after.bedtimeMinute, before.bedtimeMinute);
        QCOMPARE(after.wakeMinute, before.wakeMinute);
        QCOMPARE(after.minBatteryPercent, before.minBatteryPercent);
        QCOMPARE(after.heartRate, before.heartRate);
        QCOMPARE(rig.json(), shown);
        QVERIFY(!QFile::exists(rig.statePath));
        QCOMPARE(rig.windowTimer->armCalls, 0);
    }
    if (accepted && changes)
        QVERIFY(QFile::exists(rig.statePath));
}

void TestBandController::testPolicyPersistence()
{
    Rig rig(QStringLiteral("2026-12-18T12:00:00"));
    rig.beginNoState();
    QVERIFY(rig.band->setSchedule(
        QStringLiteral("{\"enabled\":true,\"bedtime_minute\":1320,"
                       "\"wake_minute\":360,\"min_battery_percent\":20}")));
    // A partial update leaves the rest as it was.
    QVERIFY(rig.band->setSchedule(QStringLiteral("{\"wake_minute\":330}")));

    rig.band = rig.makeController();
    rig.band->start();
    const BandController::Policy policy = rig.band->policy();
    QCOMPARE(policy.enabled, true);
    QCOMPARE(policy.bedtimeMinute, 1320);
    QCOMPARE(policy.wakeMinute, 330);
    QCOMPARE(policy.minBatteryPercent, 20);
    QCOMPARE(policy.idleBeforeEnterS, 600);
    QCOMPARE(policy.heartRate, false);
    const QJsonObject object = rig.json();
    QCOMPARE(object.value(QStringLiteral("bedtime_minute")).toInt(), 1320);
    QCOMPARE(object.value(QStringLiteral("wake_minute")).toInt(), 330);
    QCOMPARE(object.value(QStringLiteral("min_battery_percent")).toInt(), 20);
    QCOMPARE(object.value(QStringLiteral("state")).toString(),
             QStringLiteral("armed"));
    QCOMPARE(rig.windowTimer->atMs, ms(QStringLiteral("2026-12-18T22:00:00")));

    // The heart rate choice survives a restart on its own.
    QVERIFY(rig.band->setSchedule(QStringLiteral("{\"heart_rate\":true}")));
    rig.band = rig.makeController();
    rig.band->start();
    QCOMPARE(rig.band->policy().heartRate, true);
    QCOMPARE(rig.band->policy().minBatteryPercent, 20);
    QCOMPARE(rig.json().value(QStringLiteral("heart_rate")).toBool(), true);

    // The idle wait is not a setting, but a hand-edited file is honoured.
    QJsonObject edited =
        QJsonDocument::fromJson(slurp(rig.statePath)).object();
    edited.insert(QStringLiteral("idle_before_enter_s"), 120);
    spit(rig.statePath, QJsonDocument(edited).toJson());
    Rig night;
    night.extraState = edited;
    night.begin(true);
    QCOMPARE(night.band->policy().idleBeforeEnterS, 120);
    QCOMPARE(night.entryTimer->atMs, night.wallMs + 120000);

    // Unreadable or out-of-range files fall back to the shipped defaults: a
    // night mode that is on from 22:00 to 08:00.
    Rig garbage;
    garbage.shippedDefaults = true;
    spit(garbage.statePath, "{not json");
    garbage.beginNoState();
    QCOMPARE(garbage.band->policy().enabled, true);
    QCOMPARE(garbage.band->policy().bedtimeMinute, 1320);
    QCOMPARE(garbage.band->policy().wakeMinute, 480);
    QCOMPARE(garbage.band->policy().minBatteryPercent, 10);

    Rig fresh;
    fresh.shippedDefaults = true;
    fresh.beginNoState();
    QCOMPARE(fresh.band->policy().enabled, true);
    QCOMPARE(fresh.band->policy().bedtimeMinute, 1320);
    QCOMPARE(fresh.band->policy().wakeMinute, 480);

    Rig range;
    range.shippedDefaults = true;
    range.extraState.insert(QStringLiteral("bedtime_minute"), 5000);
    range.extraState.insert(QStringLiteral("min_battery_percent"), 2);
    range.extraState.insert(QStringLiteral("idle_before_enter_s"), -5);
    range.begin(true);
    QCOMPARE(range.band->policy().bedtimeMinute, 1320);
    QCOMPARE(range.band->policy().minBatteryPercent, 10);
    QCOMPARE(range.band->policy().idleBeforeEnterS, 600);
}

void TestBandController::testHeartRate()
{
    // Without the proof marker a request does not mention heart rate and the
    // toggle is not offered, whatever the policy says.
    Rig plain;
    plain.begin(true);
    QVERIFY(plain.band->setSchedule(QStringLiteral("{\"heart_rate\":true}")));
    QCOMPARE(plain.json().value(QStringLiteral("heart_rate_supported")).toBool(),
             false);
    plain.advance(600000);
    plain.entryTimer->fire();
    QCOMPARE(plain.launches, 1);
    QVERIFY(!plain.request().contains(QStringLiteral("hr=")));

    // With it, every request states the choice, on or off.
    for (const bool on : {false, true}) {
        Rig rig;
        spit(rig.paths.heartRateMarker, "");
        rig.begin(true);
        QVERIFY(rig.band->setSchedule(
            QStringLiteral("{\"heart_rate\":%1}")
                .arg(on ? "true" : "false")));
        QCOMPARE(rig.json().value(QStringLiteral("heart_rate_supported"))
                     .toBool(), true);
        rig.advance(600000);
        rig.entryTimer->fire();
        QCOMPARE(rig.launches, 1);
        QVERIFY2(rig.request().endsWith(
                     QStringLiteral("reason=window\nhr=%1\ntilt=0\n").arg(on ? 1 : 0)),
                 qPrintable(rig.request()));
    }

    // Changing only the heart rate does not restart the idle wait.
    Rig rig;
    rig.begin(true);
    const qint64 due = rig.entryTimer->atMs;
    rig.advance(120000);
    QSignalSpy spy(rig.band.get(), &BandController::changed);
    QVERIFY(rig.band->setSchedule(QStringLiteral("{\"heart_rate\":true}")));
    QCOMPARE(spy.count(), 1);
    QCOMPARE(rig.entryTimer->atMs, due);
    QCOMPARE(rig.band->state(), BandController::State::WaitingIdle);
}

void TestBandController::testTiltToWake()
{
    Rig rig;
    rig.begin(true);
    const qint64 due = rig.entryTimer->atMs;
    rig.advance(120000);
    QVERIFY(rig.band->setSchedule(QStringLiteral("{\"tilt_to_wake\":true}")));
    QCOMPARE(rig.entryTimer->atMs, due);

    // The choice survives a restart and reaches the helper.
    rig.band = rig.makeController();
    rig.band->start();
    QCOMPARE(rig.json().value(QStringLiteral("tilt_to_wake")).toBool(), true);
    rig.advance(600000);
    rig.entryTimer->fire();
    QCOMPARE(rig.launches, 1);
    QVERIFY2(rig.request().endsWith(QStringLiteral("\ntilt=1\n")),
             qPrintable(rig.request()));
}

void TestBandController::testMidWindowStart()
{
    // powerd came up inside the window: the window has just started.
    Rig rig;
    rig.begin(true);
    QCOMPARE(rig.band->state(), BandController::State::WaitingIdle);
    QCOMPARE(rig.entryTimer->atMs, rig.wallMs + 600000);
    QCOMPARE(rig.launches, 0);

    // With the display on, it waits for the display to go off.
    Rig lit;
    lit.displayOn = true;
    lit.begin(true);
    QCOMPARE(lit.band->state(), BandController::State::Armed);
    QVERIFY(!lit.entryTimer->armed());
    lit.advance(5000);
    lit.displayOn = false;
    lit.band->onEnvironmentChanged();
    QCOMPARE(lit.entryTimer->atMs, lit.wallMs + 600000);

    // The default guards are cautious: a controller nobody gave probes to
    // never enters.
    Rig bare;
    spit(bare.statePath, "{\"enabled\":true}");
    BandController plain(bare.paths);
    plain.setClock([&bare] { return bare.wallMs; },
                   [&bare] { return bare.bootMs; });
    plain.setLauncher([&bare] { ++bare.launches; return true; });
    plain.start();
    QCOMPARE(windowVetoes(plain, bare.wallMs).contains(
                 QStringLiteral("display_on")), true);
    QCOMPARE(bare.launches, 0);
}

void TestBandController::testPolicyChangeInWindow()
{
    Rig rig;
    rig.begin(false);
    QCOMPARE(rig.band->state(), BandController::State::Disabled);
    rig.advance(3600000);
    QVERIFY(rig.band->setSchedule(QStringLiteral("{\"enabled\":true}")));
    QCOMPARE(rig.band->state(), BandController::State::WaitingIdle);
    QVERIFY(rig.entryTimer->armed());
    // The wait runs from the change, not from the last wake.
    QCOMPARE(rig.entryTimer->atMs, rig.wallMs + 600000);

    // A new window that does not contain now disarms the entry.
    QVERIFY(rig.band->setSchedule(
        QStringLiteral("{\"bedtime_minute\":1200,\"wake_minute\":1260}")));
    QVERIFY(!rig.entryTimer->armed());
    QCOMPARE(rig.band->state(), BandController::State::Armed);
    QCOMPARE(rig.windowTimer->atMs, ms(QStringLiteral("2026-12-18T20:00:00")));
}

// ── Manual entry ──────────────────────────────────────────────────────────

void TestBandController::testManualEnter_data()
{
    QTest::addColumn<QString>("reason");
    QTest::addColumn<bool>("ok");
    QTest::addColumn<qint64>("seconds");

    QTest::newRow("plain") << QStringLiteral("manual") << true << qint64(600);
    QTest::newRow("suffix") << QStringLiteral("manual:900") << true
                            << qint64(900);
    QTest::newRow("below the floor") << QStringLiteral("manual:10") << true
                                     << qint64(300);
    QTest::newRow("at the floor") << QStringLiteral("manual:240") << true
                                  << qint64(300);
    QTest::newRow("at the ceiling") << QStringLiteral("manual:25200") << true
                                    << qint64(25200);
    QTest::newRow("above the ceiling") << QStringLiteral("manual:99999")
                                       << true << qint64(25200);
    QTest::newRow("six digits") << QStringLiteral("manual:999999") << true
                                << qint64(25200);
    QTest::newRow("empty") << QString() << false << qint64(0);
    QTest::newRow("window") << QStringLiteral("window") << false << qint64(0);
    QTest::newRow("empty suffix") << QStringLiteral("manual:") << false
                                  << qint64(0);
    QTest::newRow("text suffix") << QStringLiteral("manual:abc") << false
                                 << qint64(0);
    QTest::newRow("negative suffix") << QStringLiteral("manual:-5") << false
                                     << qint64(0);
    QTest::newRow("seven digits") << QStringLiteral("manual:1234567") << false
                                  << qint64(0);
    QTest::newRow("trailing text") << QStringLiteral("manual:900x") << false
                                   << qint64(0);
    QTest::newRow("leading space") << QStringLiteral(" manual") << false
                                   << qint64(0);
}

void TestBandController::testManualEnter()
{
    QFETCH(QString, reason);
    QFETCH(bool, ok);
    QFETCH(qint64, seconds);

    // Works with the policy off, by day, and at any hour.
    Rig rig(QStringLiteral("2026-12-18T12:00:00"));
    rig.beginNoState();
    const QJsonObject reply = rig.band->enterBand(reason);
    QCOMPARE(reply.value(QStringLiteral("ok")).toBool(), ok);
    if (!ok) {
        QCOMPARE(reply.value(QStringLiteral("detail")).toString(),
                 QStringLiteral("bad_reason"));
        QCOMPARE(rig.launches, 0);
        QVERIFY(!QFile::exists(rig.requestPath()));
        return;
    }
    const qint64 issued = rig.wallMs / 1000;
    QCOMPARE(rig.launches, 1);
    QCOMPARE(rig.request(),
             QStringLiteral("issued_unix=%1\nexpires_unix=%2\n"
                            "wake_epoch=%3\nreason=manual\ntilt=0\n")
                 .arg(issued).arg(issued + 60).arg(issued + seconds));
    QCOMPARE(reply.value(QStringLiteral("detail")).toString(),
             QStringLiteral("entering wake_epoch=%1").arg(issued + seconds));
    QCOMPARE(rig.band->state(), BandController::State::Entering);
    QCOMPARE(rig.json().value(QStringLiteral("last")).toObject()
                 .value(QStringLiteral("reason")).toString(),
             QStringLiteral("manual"));
}

void TestBandController::testManualVetoes()
{
    Rig rig;
    rig.beginNoState();
    rig.charger = true;
    rig.displayOn = true;
    QJsonObject reply = rig.band->enterBand(QStringLiteral("manual"));
    QCOMPARE(reply.value(QStringLiteral("ok")).toBool(), false);
    QCOMPARE(reply.value(QStringLiteral("detail")).toString(),
             QStringLiteral("vetoes=charger,display_on"));
    QCOMPARE(rig.launches, 0);
    QVERIFY(!QFile::exists(rig.requestPath()));
    QCOMPARE(rig.band->state(), BandController::State::Disabled);

    rig.charger = false;
    rig.displayOn = false;
    rig.alarm = {false, 0};
    reply = rig.band->enterBand(QStringLiteral("manual:900"));
    QCOMPARE(reply.value(QStringLiteral("detail")).toString(),
             QStringLiteral("vetoes=alarm_soon"));

    rig.alarm = {true, rig.wallMs / 1000 + 300};
    reply = rig.band->enterBand(QStringLiteral("manual"));
    QCOMPARE(reply.value(QStringLiteral("detail")).toString(),
             QStringLiteral("vetoes=alarm_soon"));

    rig.alarm = {true, 0};
    rig.battery = 4;
    rig.lease = true;
    QVERIFY(QFile::remove(rig.paths.helper));
    QVERIFY(QFile::remove(rig.paths.exitHook));
    reply = rig.band->enterBand(QStringLiteral("manual"));
    QCOMPARE(reply.value(QStringLiteral("detail")).toString(),
             QStringLiteral("vetoes=lease,battery_low,helper_missing,"
                            "exit_hook_missing"));
    QCOMPARE(rig.launches, 0);

    // A user alarm further out shortens the stay.
    Rig later;
    later.beginNoState();
    later.alarm = {true, later.wallMs / 1000 + 3600};
    QVERIFY(later.band->enterBand(QStringLiteral("manual:7200"))
                .value(QStringLiteral("ok")).toBool());
    QCOMPARE(later.request(),
             QStringLiteral("issued_unix=%1\nexpires_unix=%2\n"
                            "wake_epoch=%3\nreason=manual\ntilt=0\n")
                 .arg(later.wallMs / 1000)
                 .arg(later.wallMs / 1000 + 60)
                 .arg(later.wallMs / 1000 + 3600 - 120));

    // The clock is not set.
    Rig unset;
    unset.minValid = unset.wallMs / 1000 + 1;
    unset.beginNoState();
    QCOMPARE(unset.band->enterBand(QStringLiteral("manual"))
                 .value(QStringLiteral("detail")).toString(),
             QStringLiteral("vetoes=rtc_invalid"));
}

void TestBandController::testIdleEntryWaitsForBlank()
{
    int blanks = 0;
    const auto lit = [&blanks](Rig &rig) {
        rig.beginNoState();
        rig.band->setBlanker([&blanks] { ++blanks; });
        rig.displayOn = true;
        return rig.band->enterBand(QStringLiteral("idle:3600"));
    };

    Rig rig(QStringLiteral("2026-12-18T12:00:00"));
    QCOMPARE(lit(rig).value(QStringLiteral("detail")).toString(),
             QStringLiteral("waiting_display_off"));
    QCOMPARE(blanks, 1);
    rig.band->onEnvironmentChanged();
    QCOMPARE(rig.launches, 0);
    rig.displayOn = false;
    rig.band->onEnvironmentChanged();
    QCOMPARE(rig.launches, 1);
    const qint64 now = rig.wallMs / 1000;
    QVERIFY(rig.request().contains(
        QStringLiteral("wake_epoch=%1\n").arg(now + 3600)));

    // A panel that goes off late, or a cancel, drops the request.
    Rig late;
    lit(late);
    late.advance(11000);
    late.displayOn = false;
    late.band->onEnvironmentChanged();
    QCOMPARE(late.launches, 0);
    Rig cancelled;
    lit(cancelled);
    QVERIFY(cancelled.band->cancel());
    cancelled.displayOn = false;
    cancelled.band->onEnvironmentChanged();
    QCOMPARE(cancelled.launches, 0);

    // Any other veto is reported and the panel is left alone.
    blanks = 0;
    Rig charging;
    charging.charger = true;
    QCOMPARE(lit(charging).value(QStringLiteral("detail")).toString(),
             QStringLiteral("vetoes=charger,display_on"));
    QCOMPARE(blanks, 0);
}

void TestBandController::testManualIgnoresWindowRules()
{
    // Five minutes before the window ends, and the watch just woke: the
    // window and the idle wait do not apply to a manual entry.
    Rig rig(QStringLiteral("2026-12-18T06:55:00"));
    rig.begin(true);
    QVERIFY(rig.vetoes().contains(QStringLiteral("window_too_short")));
    QVERIFY(rig.band->enterBand(QStringLiteral("manual"))
                .value(QStringLiteral("ok")).toBool());
    const qint64 now = rig.wallMs / 1000;
    QCOMPARE(rig.request(),
             QStringLiteral("issued_unix=%1\nexpires_unix=%2\n"
                            "wake_epoch=%3\nreason=manual\ntilt=0\n")
                 .arg(now).arg(now + 60).arg(now + 600));
    QCOMPARE(rig.band->enterBand(QStringLiteral("manual"))
                 .value(QStringLiteral("detail")).toString(),
             QStringLiteral("already_entering"));
    QCOMPARE(rig.launches, 1);

    // A window that is suppressed does not stop a manual entry.
    Rig suppressed;
    suppressed.lastEntry(epoch(QStringLiteral("2026-12-18T00:10:00")),
                         epoch(QStringLiteral("2026-12-18T07:00:00")));
    suppressed.exitLog(QStringLiteral("%1 PASS exited\n")
                           .arg(epoch(QStringLiteral("2026-12-18T00:40:00"))));
    suppressed.begin(true);
    QCOMPARE(suppressed.band->state(), BandController::State::Suppressed);
    QVERIFY(suppressed.band->enterBand(QStringLiteral("manual"))
                .value(QStringLiteral("ok")).toBool());
    QCOMPARE(suppressed.launches, 1);

    // The launcher refusing is reported, and nothing stays behind.
    Rig refused;
    refused.launchOk = false;
    refused.beginNoState();
    const QJsonObject reply = refused.band->enterBand(QStringLiteral("manual"));
    QCOMPARE(reply.value(QStringLiteral("ok")).toBool(), false);
    QCOMPARE(reply.value(QStringLiteral("detail")).toString(),
             QStringLiteral("launch_failed"));
    QVERIFY(!QFile::exists(refused.requestPath()));
    QCOMPARE(refused.band->state(), BandController::State::Disabled);
}

// ── Cancel ────────────────────────────────────────────────────────────────

void TestBandController::testCancel()
{
    Rig rig;
    rig.displayOn = true;
    rig.begin(true);
    // Nothing to cancel.
    QVERIFY(!rig.band->cancel());

    // A stale request file is taken away.
    spit(rig.requestPath(), "issued_unix=1\n");
    QVERIFY(rig.band->cancel());
    QVERIFY(!QFile::exists(rig.requestPath()));
    QVERIFY(!rig.band->cancel());

    // A waiting automatic entry is stopped, and does not come back for the
    // rest of this window.
    rig.displayOn = false;
    rig.band->onEnvironmentChanged();
    QVERIFY(rig.entryTimer->armed());
    QVERIFY(rig.band->cancel());
    QVERIFY(!rig.entryTimer->armed());
    QCOMPARE(rig.band->state(), BandController::State::Suppressed);
    QVERIFY(!rig.band->cancel());
    rig.band->onEnvironmentChanged();
    QVERIFY(!rig.entryTimer->armed());
    QCOMPARE(rig.launches, 0);

    // The cancel survives a restart, and ends with the window.
    rig.band = rig.makeController();
    rig.band->start();
    QCOMPARE(rig.band->state(), BandController::State::Suppressed);
    rig.advance(ms(QStringLiteral("2026-12-18T23:00:00")) - rig.wallMs);
    rig.windowTimer->fire(false);
    QCOMPARE(rig.band->state(), BandController::State::WaitingIdle);
}

void TestBandController::testCancelEntering()
{
    // A manual entry that was cancelled leaves the window alone.
    Rig manual;
    manual.beginNoState();
    QVERIFY(manual.band->enterBand(QStringLiteral("manual"))
                .value(QStringLiteral("ok")).toBool());
    QVERIFY(QFile::exists(manual.requestPath()));
    QVERIFY(manual.band->cancel());
    QVERIFY(!QFile::exists(manual.requestPath()));
    QCOMPARE(manual.band->state(), BandController::State::Disabled);
    QVERIFY(!unitCheckPending(*manual.band));
    QVERIFY(!manual.band->cancel());
    QVERIFY(manual.band->enterBand(QStringLiteral("manual"))
                .value(QStringLiteral("ok")).toBool());

    Rig enabled;
    enabled.begin(true);
    enabled.advance(60000);
    QVERIFY(enabled.band->enterBand(QStringLiteral("manual"))
                .value(QStringLiteral("ok")).toBool());
    QVERIFY(enabled.band->cancel());
    QCOMPARE(enabled.band->state(), BandController::State::WaitingIdle);

    // An automatic entry that was cancelled while the request was out
    // suppresses the window.
    Rig rig;
    rig.begin(true);
    rig.advance(600000);
    rig.entryTimer->fire();
    QCOMPARE(rig.band->state(), BandController::State::Entering);
    QVERIFY(rig.band->cancel());
    QVERIFY(!QFile::exists(rig.requestPath()));
    QCOMPARE(rig.band->state(), BandController::State::Suppressed);
    QVERIFY(!rig.band->cancel());
    QCOMPARE(rig.launches, 1);

    // Once the helper has taken the request, the watch is powering off.
    Rig taken;
    taken.beginNoState();
    QVERIFY(taken.band->enterBand(QStringLiteral("manual"))
                .value(QStringLiteral("ok")).toBool());
    QVERIFY(QFile::rename(taken.requestPath(),
                          taken.requestPath() + QStringLiteral(".taken")));
    QVERIFY(!taken.band->cancel());
    QCOMPARE(taken.band->state(), BandController::State::Entering);
}

void TestBandController::testChangedSignal()
{
    Rig rig;
    rig.begin(true);
    QSignalSpy spy(rig.band.get(), &BandController::changed);

    // Screen wakes and sleeps change the vetoes and the idle wait, not what
    // the settings screen shows, so they stay off the bus.
    for (int i = 0; i < 3; ++i) {
        rig.displayOn = true;
        rig.band->onEnvironmentChanged();
        rig.advance(1000);
        rig.displayOn = false;
        rig.band->onEnvironmentChanged();
        rig.lease = true;
        rig.band->onEnvironmentChanged();
        rig.lease = false;
        rig.band->onEnvironmentChanged();
    }
    QCOMPARE(spy.count(), 0);

    rig.advance(600000);
    rig.entryTimer->fire();
    QCOMPARE(spy.count(), 1);
    QVERIFY(rig.band->setSchedule(QStringLiteral("{\"min_battery_percent\":30}")));
    QVERIFY(spy.count() >= 1);
}

// ── Real timer and alarm source ───────────────────────────────────────────

void TestBandController::testTimerFdAlarm()
{
    TimerFdAlarm timer;
    QSignalSpy fired(&timer, &BandTimer::fired);
    QVERIFY(!timer.armed());

    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    timer.arm(now + 150);
    QVERIFY(timer.armed());
    QTRY_COMPARE_WITH_TIMEOUT(fired.count(), 1, 3000);
    QCOMPARE(fired.takeFirst().at(0).toBool(), false);
    QVERIFY(!timer.armed());

    // A timer that was disarmed does not fire.
    timer.arm(QDateTime::currentMSecsSinceEpoch() + 100);
    timer.disarm();
    QVERIFY(!timer.armed());
    QTest::qWait(300);
    QCOMPARE(fired.count(), 0);

    // Armed again after it fired once.
    timer.arm(QDateTime::currentMSecsSinceEpoch() + 100);
    QTRY_COMPARE_WITH_TIMEOUT(fired.count(), 1, 3000);
}

void TestBandController::testAlarmWatcher()
{
    QDBusConnection session = QDBusConnection::sessionBus();
    if (!session.isConnected())
        QSKIP("no session bus");
    const QString connectionName = QStringLiteral("fake-timed");
    {
        QDBusConnection fake = QDBusConnection::connectToBus(
            QDBusConnection::SessionBus, connectionName);
        QVERIFY(fake.isConnected());
        FakeTimed timed;
        const QString path = QStringLiteral("/com/nokia/time");
        const QString service = QStringLiteral("com.nokia.time");
        QVERIFY(fake.registerVirtualObject(path, &timed,
                                           QDBusConnection::SingleNode));
        auto cleanup = qScopeGuard([&] {
            fake.unregisterObject(path);
            fake.unregisterService(service);
        });

        const qint64 now = 1800000000;
        TimedAlarmWatcher watcher(session);
        QSignalSpy changed(&watcher, &TimedAlarmWatcher::changed);
        QVERIFY(!watcher.info(now).known);
        // timed is not on the bus yet: unknown, not "no alarm".
        watcher.start();
        QVERIFY(!watcher.info(now).known);

        const auto signalChange = [&](const QString &name, bool withArgument) {
            QDBusMessage message =
                QDBusMessage::createSignal(path, service, name);
            if (withArgument)
                message << true;
            QVERIFY(fake.send(message));
        };

        // timed appears: the times are read at once.
        timed.triggers = {now + 3000, now + 1000};
        QVERIFY(fake.registerService(service));
        QTRY_VERIFY_WITH_TIMEOUT(watcher.info(now).known, 5000);
        QCOMPARE(watcher.info(now).nextEpoch, now + 1000);
        QVERIFY(changed.count() >= 1);

        // The next alarm is the smallest one after now, whatever the order.
        // Once a listed time has passed the list is not trusted.
        QCOMPARE(watcher.info(now + 900).nextEpoch, now + 1000);
        QVERIFY(!watcher.info(now + 1500).known);

        timed.triggers = {now + 500};
        signalChange(QStringLiteral("alarm_triggers_changed"), false);
        QTRY_COMPARE_WITH_TIMEOUT(watcher.info(now).nextEpoch, now + 500, 5000);

        // alarm_present_changed carries a flag; it is a reason to read again.
        timed.triggers = {now + 900};
        signalChange(QStringLiteral("alarm_present_changed"), true);
        QTRY_COMPARE_WITH_TIMEOUT(watcher.info(now).nextEpoch, now + 900, 5000);

        // No alarm: known, and none.
        timed.triggers = {};
        signalChange(QStringLiteral("alarm_triggers_changed"), false);
        QTRY_VERIFY_WITH_TIMEOUT(watcher.info(now).known &&
                                     watcher.info(now).nextEpoch == 0, 5000);

        // An alarm that has passed means the list is out of date.
        timed.triggers = {now - 10};
        signalChange(QStringLiteral("alarm_triggers_changed"), false);
        QTRY_VERIFY_WITH_TIMEOUT(!watcher.info(now).known, 5000);

        // Both array shapes are understood.
        timed.mode = FakeTimed::Structs;
        timed.triggers = {now + 700, now + 200};
        signalChange(QStringLiteral("alarm_triggers_changed"), false);
        QTRY_COMPARE_WITH_TIMEOUT(watcher.info(now).nextEpoch, now + 200, 5000);

        // Anything else, or an error, is unknown: never a guess.
        timed.mode = FakeTimed::WrongType;
        signalChange(QStringLiteral("alarm_triggers_changed"), false);
        QTRY_VERIFY_WITH_TIMEOUT(!watcher.info(now).known, 5000);
        timed.mode = FakeTimed::Map;
        timed.triggers = {now + 800};
        signalChange(QStringLiteral("alarm_triggers_changed"), false);
        QTRY_COMPARE_WITH_TIMEOUT(watcher.info(now).nextEpoch, now + 800, 5000);
        timed.mode = FakeTimed::Error;
        signalChange(QStringLiteral("alarm_triggers_changed"), false);
        QTRY_VERIFY_WITH_TIMEOUT(!watcher.info(now).known, 5000);

        // timed goes away and comes back.
        timed.mode = FakeTimed::Map;
        timed.triggers = {now + 400};
        signalChange(QStringLiteral("alarm_triggers_changed"), false);
        QTRY_COMPARE_WITH_TIMEOUT(watcher.info(now).nextEpoch, now + 400, 5000);
        QVERIFY(fake.unregisterService(service));
        QTRY_VERIFY_WITH_TIMEOUT(!watcher.info(now).known, 5000);
        QVERIFY(fake.registerService(service));
        QTRY_COMPARE_WITH_TIMEOUT(watcher.info(now).nextEpoch, now + 400, 5000);

        // A burst of changes does not pile up reads.
        const int callsBefore = timed.calls;
        for (int i = 0; i < 20; ++i)
            signalChange(QStringLiteral("alarm_triggers_changed"), false);
        QTest::qWait(300);
        QVERIFY(timed.calls - callsBefore <= 6);
    }
    QDBusConnection::disconnectFromBus(connectionName);
}

QTEST_MAIN(TestBandController)
#include "tst_bandcontroller.moc"
