#include "batterymonitor.h"
#include "displaybackend.h"
#include "displaybrightness.h"
#include "displaycontroller.h"
#include "common.h"
#include "mcecompatibilitybridge.h"
#include "monotonic.h"
#include <QDBusConnectionInterface>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusPendingCallWatcher>
#include <QDBusReply>
#include <QDBusVariant>
#include <QEventLoop>
#include <QFile>
#include <QTemporaryDir>
#include <QTimer>
#include <QtTest>
#include <memory>

namespace {

const auto kMce = QStringLiteral("com.nokia.mce");
const auto kRequestPath = QStringLiteral("/com/nokia/mce/request");
const auto kRequestInterface = QStringLiteral("com.nokia.mce.request");
const auto kVoland = QStringLiteral("com.nokia.voland");

bool writeFile(const QString &path, const QByteArray &data)
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly | QIODevice::Truncate) &&
        file.write(data) == data.size();
}

class NativeBackend final : public DisplayBackend
{
    Q_OBJECT

public:
    explicit NativeBackend(QObject *parent = nullptr)
        : DisplayBackend(parent)
    {
    }

    bool available() const override { return true; }
    bool supportsInputPolicy() const override { return false; }
    bool supportsDisplayLeases() const override { return true; }

    quint64 queryDisplayState() override
    {
        const quint64 id = ++m_next;
        QTimer::singleShot(0, this, [this, id]() {
            emit operationFinished(
                id, true, m_state, QString());
        });
        return id;
    }

    quint64 requestDisplayState(const QString &state) override
    {
        if (state != QLatin1String("on") &&
            state != QLatin1String("off")) {
            return 0;
        }
        const quint64 id = ++m_next;
        m_state = state;
        QTimer::singleShot(0, this, [this, id]() {
            emit operationFinished(id, true, QVariant(), QString());
        });
        return id;
    }

    quint64 getConfig(const QString &) override { return 0; }
    quint64 setConfig(const QString &, const QVariant &) override
    {
        return 0;
    }

private:
    QString m_state = QStringLiteral("off");
    quint64 m_next = 0;
};

} // namespace

class TestMceCompatibilityBridge final : public QObject
{
    Q_OBJECT

private slots:
    void init();
    void cleanup();
    void ownsCompatibilityNameAndServesNativeState();
    void keepsDisplayAwakeForVolandAndTimedWake();
    void inactiveAndFutureAlarmQueuesDoNotHoldSuspend();
    void alarmQueueHoldSurvivesOtherSenderClearing();
    void rtcWakeHandoffDoesNotKeepCompletedWorkAwakeForAMinute();
    void rtcWakeHandoffFailureIsExplicit();
    void cpuKeepaliveStopsOnlyItsSenderAndContext();
    void cpuKeepaliveReleaseFailureIsExplicit();
    void genericDisplayOnUsesNativeInactivity();
    void blanksAfterSevenSecondsWithoutALease();
    void plugNoticeCanBeTurnedOffAtOnce();
    void offRefusedForALeaseStillEndsDark();
    void offRefusedForALeaseDoesNotHitALaterTouch();
    void closingAnAppEndsItsBlankingPause();
    void lapsedBlankingPauseCanBeTakenAgain();
    void powerKeyThatBlanksALitDisplayAnswersTheAlarm();
    void introspectionIsWellFormedForQmlClients();
    void backlightIsServedPersistedAndRestoredOnUnblank();
    void bridgeStartAnnouncesTheCurrentBrightness();

private slots:
    void onAlarmFeedback(const QString &event);
    void onConfigChange(const QString &key, const QDBusVariant &value);

private:
    QDBusMessage call(
        const QString &member,
        const QVariantList &arguments = QVariantList());
    void prepareBattery();

    QTemporaryDir m_dir;
    QDBusConnection m_client{
        QStringLiteral("mce-compatibility-client")};
    std::unique_ptr<BatteryMonitor> m_battery;
    std::unique_ptr<NativeBackend> m_backend;
    std::unique_ptr<DisplayController> m_display;
    std::unique_ptr<MceCompatibilityBridge> m_bridge;
    int m_alarmFeedback = 0;
    QVariantMap m_configChanges;
};

void TestMceCompatibilityBridge::prepareBattery()
{
    QDir supplyRoot(m_dir.filePath(QStringLiteral("power_supply")));
    QVERIFY(supplyRoot.mkpath(QStringLiteral("battery")));
    QVERIFY(supplyRoot.mkpath(QStringLiteral("usb")));
    QVERIFY(writeFile(
        supplyRoot.filePath(QStringLiteral("battery/type")), "Battery\n"));
    QVERIFY(writeFile(
        supplyRoot.filePath(QStringLiteral("battery/capacity")), "67\n"));
    QVERIFY(writeFile(
        supplyRoot.filePath(QStringLiteral("battery/status")),
        "Discharging\n"));
    QVERIFY(writeFile(
        supplyRoot.filePath(QStringLiteral("usb/type")), "USB\n"));
    QVERIFY(writeFile(
        supplyRoot.filePath(QStringLiteral("usb/online")), "0\n"));
    QVERIFY(QDir(m_dir.path()).mkpath(QStringLiteral("wake")));
    QVERIFY(writeFile(
        m_dir.filePath(QStringLiteral("wake/wake_lock")), {}));
    QVERIFY(writeFile(
        m_dir.filePath(QStringLiteral("wake/wake_unlock")), {}));
}

void TestMceCompatibilityBridge::init()
{
    QVERIFY(m_dir.isValid());
    prepareBattery();
    QDBusConnection shared = QDBusConnection::sessionBus();
    QVERIFY(shared.isConnected());
    QVERIFY(shared.registerService(QLatin1String(POWERD_SERVICE)));
    m_battery = std::make_unique<BatteryMonitor>(
        m_dir.path(), m_dir.filePath(QStringLiteral("power_supply")));
    m_battery->start();
    m_backend = std::make_unique<NativeBackend>();
    m_display = std::make_unique<DisplayController>(
        m_backend.get(), nullptr, m_battery.get());
    m_display->start();
    QTRY_COMPARE(m_display->displayState(), QStringLiteral("off"));

    m_bridge = std::make_unique<MceCompatibilityBridge>(
        shared, m_display.get(), m_battery.get(), nullptr, nullptr,
        m_dir.filePath(QStringLiteral("wake")));
    QVERIFY(m_bridge->start());
    QVERIFY(m_bridge->active());
    m_client = QDBusConnection::connectToBus(
        QDBusConnection::SessionBus,
        QStringLiteral("mce-compatibility-client"));
    QVERIFY(m_client.isConnected());
    QVERIFY(m_client.connect(
        kMce, QStringLiteral("/com/nokia/mce/signal"),
        QStringLiteral("com.nokia.mce.signal"),
        QStringLiteral("alarm_ui_feedback_ind"),
        QStringLiteral("s"), this,
        SLOT(onAlarmFeedback(QString))));
    m_alarmFeedback = 0;
}

void TestMceCompatibilityBridge::cleanup()
{
    QDBusConnection::disconnectFromBus(
        QStringLiteral("mce-compatibility-second-client"));
    m_client.unregisterService(kVoland);
    QDBusConnection::disconnectFromBus(m_client.name());
    m_client = QDBusConnection(
        QStringLiteral("mce-compatibility-client"));
    if (m_bridge)
        m_bridge->stop();
    m_bridge.reset();
    m_display.reset();
    m_backend.reset();
    if (m_battery)
        m_battery->stop();
    m_battery.reset();
    QDBusConnection::sessionBus().unregisterService(kMce);
    QDBusConnection::sessionBus().unregisterService(
        QLatin1String(POWERD_SERVICE));
}

QDBusMessage TestMceCompatibilityBridge::call(
    const QString &member, const QVariantList &arguments)
{
    QDBusMessage request = QDBusMessage::createMethodCall(
        kMce, kRequestPath, kRequestInterface, member);
    request.setArguments(arguments);
    QDBusPendingCallWatcher watcher(m_client.asyncCall(request, 2000));
    QEventLoop loop;
    QTimer::singleShot(2500, &loop, &QEventLoop::quit);
    QObject::connect(
        &watcher, &QDBusPendingCallWatcher::finished,
        &loop, &QEventLoop::quit);
    loop.exec();
    return watcher.isFinished() ? watcher.reply() : QDBusMessage();
}

void TestMceCompatibilityBridge::ownsCompatibilityNameAndServesNativeState()
{
    QDBusConnectionInterface *dbus =
        QDBusConnection::sessionBus().interface();
    QVERIFY(dbus);
    QDBusReply<QString> owner = dbus->serviceOwner(kMce);
    QVERIFY(owner.isValid());
    QCOMPARE(owner.value(),
             QDBusConnection::sessionBus().baseService());

    QDBusMessage level = call(QStringLiteral("get_battery_level"));
    QVERIFY2(level.type() == QDBusMessage::ReplyMessage,
             qPrintable(level.errorName() + QStringLiteral(": ") +
                        level.errorMessage()));
    QCOMPARE(level.arguments().value(0).toInt(), 67);
    QDBusMessage state = call(QStringLiteral("get_battery_state"));
    QCOMPARE(state.arguments().value(0).toString(),
             QStringLiteral("discharging"));
    QDBusMessage charger = call(QStringLiteral("get_charger_state"));
    QCOMPARE(charger.arguments().value(0).toString(),
             QStringLiteral("off"));
    m_bridge->notePhysicalWakeInput();
    QTRY_COMPARE(m_alarmFeedback, 1);

    QDBusMessage denied = call(
        QStringLiteral("req_battery_level"), {99});
    QCOMPARE(denied.type(), QDBusMessage::ErrorMessage);
    QCOMPARE(denied.errorName(),
             QStringLiteral("org.freedesktop.DBus.Error.AccessDenied"));

    QDBusMessage blank = call(
        QStringLiteral("set_config"),
        {QStringLiteral(
             "/system/osso/dsm/display/inhibit_blank_mode"),
         QVariant::fromValue(QDBusVariant(3))});
    QCOMPARE(blank.arguments().value(0).toBool(), true);
    QDBusMessage blankValue = call(
        QStringLiteral("get_config"),
        {QVariant::fromValue(QDBusObjectPath(
            QStringLiteral(
                "/system/osso/dsm/display/inhibit_blank_mode")))});
    QVERIFY(blankValue.type() == QDBusMessage::ReplyMessage);
    QCOMPARE(blankValue.arguments().value(0).value<QDBusVariant>()
                 .variant().toInt(), 3);
    QTRY_COMPARE(m_display->state().value(QStringLiteral("lease_count")).toInt(),
                 1);

    QVERIFY(call(
        QStringLiteral("req_display_state_on")).type() ==
        QDBusMessage::ReplyMessage);
    QTRY_COMPARE(m_display->displayState(), QStringLiteral("on"));
    QDBusMessage display = call(QStringLiteral("get_display_status"));
    QCOMPARE(display.arguments().value(0).toString(),
             QStringLiteral("on"));

    QVERIFY(call(
        QStringLiteral("set_config"),
        {QStringLiteral(
             "/system/osso/dsm/display/inhibit_blank_mode"),
         QVariant::fromValue(QDBusVariant(0))}).arguments()
        .value(0).toBool());
    QVERIFY(call(
        QStringLiteral("req_display_state_off")).type() ==
        QDBusMessage::ReplyMessage);
    QTRY_COMPARE(m_display->state().value(QStringLiteral("lease_count")).toInt(),
                 0);
    QVERIFY(call(
        QStringLiteral("req_tklock_mode_change"),
        {QStringLiteral("unlocked")}).type() ==
        QDBusMessage::ReplyMessage);
    QCOMPARE(call(QStringLiteral("get_tklock_mode"))
                 .arguments().value(0).toString(),
             QStringLiteral("unlocked"));
}

void TestMceCompatibilityBridge::keepsDisplayAwakeForVolandAndTimedWake()
{
    QVERIFY(m_client.registerService(kVoland));
    QVERIFY(call(QStringLiteral("req_display_state_on")).type() ==
            QDBusMessage::ReplyMessage);
    QTRY_COMPARE(m_display->state().value(QStringLiteral("lease_count")).toInt(),
                 1);

    QDBusMessage timed = QDBusMessage::createSignal(
        QStringLiteral("/com/nokia/time"),
        QStringLiteral("com.nokia.time"),
        QStringLiteral("next_bootup_event"));
    timed << 1 << 0;
    QVERIFY(m_client.send(timed));
    QTRY_VERIFY(QFile(
        m_dir.filePath(QStringLiteral("wake/wake_lock"))).size() > 0);
    QCOMPARE(m_bridge->diagnostics()
                 .value(QStringLiteral("wake_lock_acquisitions")).toInt(),
             1);
    QFile wakeLock(m_dir.filePath(QStringLiteral("wake/wake_lock")));
    QVERIFY(wakeLock.open(QIODevice::ReadOnly));
    const QList<QByteArray> command = wakeLock.readAll().split(' ');
    QCOMPARE(command.size(), 2);
    QCOMPARE(command.at(0), QByteArray("bolide_mce_timed-next-boot"));
    QCOMPARE(command.at(1).toLongLong() / 1000000000LL, qint64(60));

    timed.setArguments({0, 0});
    QVERIFY(m_client.send(timed));
    QTRY_VERIFY(QFile(
        m_dir.filePath(QStringLiteral("wake/wake_unlock"))).size() > 0);
    QFile wakeUnlock(m_dir.filePath(QStringLiteral("wake/wake_unlock")));
    QVERIFY(wakeUnlock.open(QIODevice::ReadOnly));
    QCOMPARE(wakeUnlock.readAll(), QByteArray("bolide_mce_timed-next-boot"));

    QTest::qWait(7200);
    QCOMPARE(m_display->displayState(), QStringLiteral("on"));
    QCOMPARE(m_display->state().value(
                 QStringLiteral("lease_count")).toInt(), 1);
    QVERIFY(call(QStringLiteral("req_display_state_off")).type() ==
            QDBusMessage::ReplyMessage);
    QVERIFY(m_client.unregisterService(kVoland));
    QTRY_COMPARE(m_display->state().value(QStringLiteral("lease_count")).toInt(),
                 0);
}

void TestMceCompatibilityBridge::inactiveAndFutureAlarmQueuesDoNotHoldSuspend()
{
    QDBusMessage timed = QDBusMessage::createSignal(
        QStringLiteral("/com/nokia/time"), QStringLiteral("com.nokia.time"),
        QStringLiteral("next_bootup_event"));
    timed.setArguments({0, 0});
    QVERIFY(m_client.send(timed));
    const int future = static_cast<int>(
        QDateTime::currentSecsSinceEpoch() + 600);
    timed.setArguments({future, future + 600});
    QVERIFY(m_client.send(timed));
    QVERIFY(call(QStringLiteral("get_version")).type() ==
            QDBusMessage::ReplyMessage);
    QCOMPARE(m_bridge->diagnostics()
                 .value(QStringLiteral("wake_lock_acquisitions")).toInt(), 0);
    QCOMPARE(QFile(m_dir.filePath(QStringLiteral("wake/wake_lock"))).size(),
             qint64(0));
}

void TestMceCompatibilityBridge::alarmQueueHoldSurvivesOtherSenderClearing()
{
    QDBusConnection second = QDBusConnection::connectToBus(
        QDBusConnection::SessionBus,
        QStringLiteral("mce-compatibility-second-client"));
    QVERIFY(second.isConnected());
    QDBusMessage timed = QDBusMessage::createSignal(
        QStringLiteral("/com/nokia/time"), QStringLiteral("com.nokia.time"),
        QStringLiteral("next_bootup_event"));
    timed.setArguments({1, 0});
    QVERIFY(m_client.send(timed));
    timed.setArguments({0, 1});
    QVERIFY(second.send(timed));
    QTRY_COMPARE(m_bridge->diagnostics()
                     .value(QStringLiteral("imminent_alarm_owners")).toInt(), 2);

    timed.setArguments({0, 0});
    QVERIFY(m_client.send(timed));
    QTRY_COMPARE(m_bridge->diagnostics()
                     .value(QStringLiteral("imminent_alarm_owners")).toInt(), 1);
    QCOMPARE(QFile(m_dir.filePath(QStringLiteral("wake/wake_unlock"))).size(),
             qint64(0));

    QDBusConnection::disconnectFromBus(second.name());
    second = QDBusConnection(
        QStringLiteral("mce-compatibility-second-client"));
    QTRY_VERIFY(QFile(
        m_dir.filePath(QStringLiteral("wake/wake_unlock"))).size() > 0);
    QFile wakeUnlock(m_dir.filePath(QStringLiteral("wake/wake_unlock")));
    QVERIFY(wakeUnlock.open(QIODevice::ReadOnly));
    QCOMPARE(wakeUnlock.readAll(), QByteArray("bolide_mce_timed-next-boot"));
}

void TestMceCompatibilityBridge::genericDisplayOnUsesNativeInactivity()
{
    QVERIFY(call(
        QStringLiteral("req_display_state_on")).type() ==
            QDBusMessage::ReplyMessage);
    QTRY_COMPARE(m_display->displayState(), QStringLiteral("on"));
    QCOMPARE(m_display->state().value(
                 QStringLiteral("lease_count")).toInt(), 0);
    QTest::qWait(6500);
    QCOMPARE(m_display->displayState(), QStringLiteral("on"));
    QTRY_COMPARE_WITH_TIMEOUT(
        m_display->displayState(), QStringLiteral("off"), 2000);
}

void TestMceCompatibilityBridge::rtcWakeHandoffDoesNotKeepCompletedWorkAwakeForAMinute()
{
    const QDBusMessage wake =
        call(QStringLiteral("req_cpu_keepalive_wakeup"));
    QCOMPARE(wake.type(), QDBusMessage::ReplyMessage);
    QVERIFY(wake.arguments().value(0).toBool());
    QFile wakeLock(m_dir.filePath(QStringLiteral("wake/wake_lock")));
    QVERIFY(wakeLock.open(QIODevice::ReadOnly));
    QCOMPARE(wakeLock.readAll(),
             QByteArray("bolide_mce_dsme-wakeup 5000000000"));

    QVERIFY(call(QStringLiteral("req_cpu_keepalive_start"),
                 {QStringLiteral("work")}).arguments().value(0).toBool());
    QVERIFY(wakeLock.seek(0));
    const QList<QByteArray> workCommand = wakeLock.readAll().split(' ');
    QCOMPARE(workCommand.size(), 2);
    QVERIFY(workCommand.at(0) != QByteArray("bolide_mce_dsme-wakeup"));
    QCOMPARE(workCommand.at(1).toLongLong(), qint64(60000000000LL));
    QVERIFY(call(QStringLiteral("req_cpu_keepalive_stop"),
                 {QStringLiteral("work")}).arguments().value(0).toBool());
    QFile wakeUnlock(m_dir.filePath(QStringLiteral("wake/wake_unlock")));
    QVERIFY(wakeUnlock.open(QIODevice::ReadOnly));
    QCOMPARE(wakeUnlock.readAll(), workCommand.at(0));
    QCOMPARE(m_display->displayState(), QStringLiteral("off"));
}

void TestMceCompatibilityBridge::rtcWakeHandoffFailureIsExplicit()
{
    QVERIFY(QFile::remove(
        m_dir.filePath(QStringLiteral("wake/wake_lock"))));
    const QDBusMessage wake =
        call(QStringLiteral("req_cpu_keepalive_wakeup"));
    QCOMPARE(wake.type(), QDBusMessage::ReplyMessage);
    QVERIFY(!wake.arguments().value(0).toBool());
    QVERIFY(!m_bridge->diagnostics()
                 .value(QStringLiteral("wake_lock_failure")).toString().isEmpty());
}

void TestMceCompatibilityBridge::cpuKeepaliveStopsOnlyItsSenderAndContext()
{
    QVERIFY(call(QStringLiteral("req_cpu_keepalive_start"),
                 {QStringLiteral("alpha")}).arguments().first().toBool());
    QFile wakeLock(m_dir.filePath(QStringLiteral("wake/wake_lock")));
    QVERIFY(wakeLock.open(QIODevice::ReadOnly));
    const QByteArray alphaName = wakeLock.readAll().split(' ').first();
    QVERIFY(call(QStringLiteral("req_cpu_keepalive_start"),
                 {QStringLiteral("beta")}).arguments().first().toBool());
    QDBusConnection first = m_client;
    QDBusConnection second = QDBusConnection::connectToBus(
        QDBusConnection::SessionBus,
        QStringLiteral("mce-compatibility-second-client"));
    QVERIFY(second.isConnected());
    m_client = second;
    QVERIFY(call(QStringLiteral("req_cpu_keepalive_start"),
                 {QStringLiteral("alpha")}).arguments().first().toBool());
    m_client = first;
    QVERIFY(wakeLock.seek(0));
    const QByteArray secondName = wakeLock.readAll().split(' ').first();
    QVERIFY(secondName != alphaName);
    QCOMPARE(m_bridge->diagnostics().value(
                 QStringLiteral("cpu_keepalive_sessions")).toInt(), 3);
    QVERIFY(call(QStringLiteral("req_cpu_keepalive_stop"),
                 {QStringLiteral("unknown")}).arguments().first().toBool());
    QCOMPARE(QFile(m_dir.filePath(QStringLiteral("wake/wake_unlock"))).size(),
             qint64(0));
    QVERIFY(call(QStringLiteral("req_cpu_keepalive_stop"),
                 {QStringLiteral("alpha")}).arguments().first().toBool());
    QFile wakeUnlock(m_dir.filePath(QStringLiteral("wake/wake_unlock")));
    QVERIFY(wakeUnlock.open(QIODevice::ReadOnly));
    QCOMPARE(wakeUnlock.readAll(), alphaName);
    QCOMPARE(m_bridge->diagnostics().value(
                 QStringLiteral("cpu_keepalive_sessions")).toInt(), 2);
    QVERIFY(call(QStringLiteral("req_cpu_keepalive_stop"),
                 {QStringLiteral("beta")}).arguments().first().toBool());
    QDBusConnection::disconnectFromBus(second.name());
    second = QDBusConnection(QStringLiteral("mce-compatibility-second-client"));
    QTRY_COMPARE(m_bridge->diagnostics().value(
                     QStringLiteral("cpu_keepalive_sessions")).toInt(), 0);
    QVERIFY(wakeUnlock.seek(0));
    QCOMPARE(wakeUnlock.readAll(), secondName);
}

void TestMceCompatibilityBridge::cpuKeepaliveReleaseFailureIsExplicit()
{
    QVERIFY(call(QStringLiteral("req_cpu_keepalive_start"),
                 {QStringLiteral("work")}).arguments().first().toBool());
    const QString unlock = m_dir.filePath(QStringLiteral("wake/wake_unlock"));
    QVERIFY(QFile::remove(unlock));
    QVERIFY(!call(QStringLiteral("req_cpu_keepalive_stop"),
                  {QStringLiteral("work")}).arguments().first().toBool());
    QCOMPARE(m_bridge->diagnostics().value(
                 QStringLiteral("cpu_keepalive_sessions")).toInt(), 1);
    QVERIFY(!m_bridge->diagnostics().value(
                 QStringLiteral("wake_lock_failure")).toString().isEmpty());
    QVERIFY(writeFile(unlock, {}));
    QVERIFY(call(QStringLiteral("req_cpu_keepalive_stop"),
                 {QStringLiteral("work")}).arguments().first().toBool());
    QCOMPARE(m_bridge->diagnostics().value(
                 QStringLiteral("cpu_keepalive_sessions")).toInt(), 0);
}

void TestMceCompatibilityBridge::blanksAfterSevenSecondsWithoutALease()
{
    QVERIFY(m_display->requestDisplayState(true) != 0);
    QTRY_COMPARE(m_display->displayState(), QStringLiteral("on"));
    QTest::qWait(6500);
    QCOMPARE(m_display->displayState(), QStringLiteral("on"));
    QTRY_COMPARE_WITH_TIMEOUT(
        m_display->displayState(), QStringLiteral("off"), 2000);
}

void TestMceCompatibilityBridge::plugNoticeCanBeTurnedOffAtOnce()
{
    emit m_battery->chargerConnectedChanged(true);
    QTRY_COMPARE(m_display->displayState(), QStringLiteral("on"));
    QVERIFY(m_display->requestDisplayState(false) != 0);
    QTRY_COMPARE_WITH_TIMEOUT(
        m_display->displayState(), QStringLiteral("off"), 1000);
}

void TestMceCompatibilityBridge::offRefusedForALeaseStillEndsDark()
{
    QVERIFY(call(QStringLiteral("req_display_blanking_pause")).type() ==
            QDBusMessage::ReplyMessage);
    QTRY_COMPARE(m_display->state().value(
                     QStringLiteral("lease_count")).toInt(), 1);
    QCOMPARE(m_display->displayState(), QStringLiteral("on"));
    QVERIFY(m_display->requestDisplayState(false) != 0);
    // Outlast the blank watchdog, which looks after 3 s.
    QTest::qWait(3600);
    QCOMPARE(m_display->displayState(), QStringLiteral("on"));
    QVERIFY(call(QStringLiteral("req_display_cancel_blanking_pause")).type() ==
            QDBusMessage::ReplyMessage);
    QTRY_COMPARE_WITH_TIMEOUT(
        m_display->displayState(), QStringLiteral("off"), 8500);
}

void TestMceCompatibilityBridge::offRefusedForALeaseDoesNotHitALaterTouch()
{
    QVERIFY(call(QStringLiteral("req_display_blanking_pause")).type() ==
            QDBusMessage::ReplyMessage);
    QTRY_COMPARE(m_display->displayState(), QStringLiteral("on"));
    QVERIFY(m_display->requestDisplayState(false) != 0);
    QVERIFY(call(QStringLiteral("req_display_cancel_blanking_pause")).type() ==
            QDBusMessage::ReplyMessage);
    QTest::qWait(1000);
    m_display->noteUserInteraction();
    QTest::qWait(4000);
    QCOMPARE(m_display->displayState(), QStringLiteral("on"));
}

void TestMceCompatibilityBridge::closingAnAppEndsItsBlankingPause()
{
    const auto leases = [this]() {
        return m_display->state().value(
            QStringLiteral("lease_count")).toInt();
    };
    const QDBusMessage pause = QDBusMessage::createMethodCall(
        kMce, kRequestPath, kRequestInterface,
        QStringLiteral("req_display_blanking_pause"));
    QVERIFY(call(QStringLiteral("req_display_blanking_pause")).type() ==
            QDBusMessage::ReplyMessage);
    QTRY_COMPARE(leases(), 1);

    const QString name = QStringLiteral("mce-compatibility-second-client");
    for (const bool settled : {true, false}) {
        {
            QDBusConnection app = QDBusConnection::connectToBus(
                QDBusConnection::SessionBus, name);
            QVERIFY(app.isConnected());
            QVERIFY(app.send(pause));
            if (settled)
                QTRY_COMPARE(leases(), 2);
        }
        QDBusConnection::disconnectFromBus(name);
        QTest::qWait(300);
        QCOMPARE(leases(), 1);
    }

    QVERIFY(call(QStringLiteral("req_display_cancel_blanking_pause")).type() ==
            QDBusMessage::ReplyMessage);
    QTRY_COMPARE(leases(), 0);
    QVERIFY(m_display->requestDisplayState(false) != 0);
    QTRY_COMPARE_WITH_TIMEOUT(
        m_display->displayState(), QStringLiteral("off"), 1000);
}

void TestMceCompatibilityBridge::lapsedBlankingPauseCanBeTakenAgain()
{
    const auto leases = [this]() {
        return m_display->state().value(
            QStringLiteral("lease_count")).toInt();
    };
    const QString name = QStringLiteral("alarm");
    QVERIFY(call(QStringLiteral("notification_begin_req"),
                 {name, 1000, 0}).type() == QDBusMessage::ReplyMessage);
    QTRY_COMPARE(leases(), 1);
    QTRY_COMPARE_WITH_TIMEOUT(leases(), 0, 2000);
    QVERIFY(call(QStringLiteral("notification_begin_req"),
                 {name, 60000, 0}).type() == QDBusMessage::ReplyMessage);
    QTRY_COMPARE(leases(), 1);
    QVERIFY(call(QStringLiteral("notification_end_req"), {name, 0}).type() ==
            QDBusMessage::ReplyMessage);
    QTRY_COMPARE(leases(), 0);
}

void TestMceCompatibilityBridge::powerKeyThatBlanksALitDisplayAnswersTheAlarm()
{
    QVERIFY(m_display->requestDisplayState(true) != 0);
    QTRY_COMPARE(m_display->displayState(), QStringLiteral("on"));
    QCOMPARE(m_alarmFeedback, 0);
    QVERIFY(!m_display->handlePhysicalButtonInput(
        monotonicNanoseconds(), monotonicNanoseconds()));
    QTRY_COMPARE(m_alarmFeedback, 1);
}

void TestMceCompatibilityBridge::introspectionIsWellFormedForQmlClients()
{
    // The QML DBusInterface parses this reply to learn which signals to
    // match; a nested document made it drop every mce signal.
    const struct { QString path; QString member; } cases[] = {
        {kRequestPath, QStringLiteral("req_display_blanking_pause")},
        {QStringLiteral("/com/nokia/mce/signal"),
         QStringLiteral("alarm_ui_feedback_ind")},
    };
    for (const auto &item : cases) {
        QDBusMessage request = QDBusMessage::createMethodCall(
            kMce, item.path,
            QStringLiteral("org.freedesktop.DBus.Introspectable"),
            QStringLiteral("Introspect"));
        QDBusPendingCallWatcher watcher(m_client.asyncCall(request, 2000));
        QEventLoop loop;
        QTimer::singleShot(2500, &loop, &QEventLoop::quit);
        QObject::connect(&watcher, &QDBusPendingCallWatcher::finished,
                         &loop, &QEventLoop::quit);
        loop.exec();
        QVERIFY(watcher.isFinished());
        const QString xml = watcher.reply().arguments().value(0).toString();
        QXmlStreamReader reader(xml);
        bool sawMember = false;
        while (!reader.atEnd()) {
            reader.readNext();
            if (reader.isStartElement() &&
                reader.attributes().value(QLatin1String("name")) ==
                    item.member)
                sawMember = true;
        }
        QVERIFY2(!reader.hasError(), qPrintable(reader.errorString()));
        QVERIFY2(sawMember, qPrintable(item.path));
    }
}

void TestMceCompatibilityBridge::backlightIsServedPersistedAndRestoredOnUnblank()
{
    const QString led = m_dir.filePath(QStringLiteral("led"));
    const QString state = m_dir.filePath(QStringLiteral("state/display-brightness"));
    QVERIFY(QDir(m_dir.path()).mkpath(QStringLiteral("led")));
    QVERIFY(writeFile(led + QStringLiteral("/max_brightness"), "255\n"));
    QVERIFY(writeFile(led + QStringLiteral("/brightness"), "0\n"));
    const auto ledValue = [&led]() {
        QFile file(led + QStringLiteral("/brightness"));
        return file.open(QIODevice::ReadOnly)
            ? file.readAll().trimmed().toInt() : -1;
    };
    const auto brightnessKey = QStringLiteral(
        "/system/osso/dsm/display/display_brightness");
    const auto setBrightness = [&](int value) {
        return call(QStringLiteral("set_config"),
                    {brightnessKey, QVariant::fromValue(QDBusVariant(value))})
            .arguments().value(0).toBool();
    };

    {
        DisplayBrightness brightness(led, state);
        m_bridge->setBrightness(&brightness);
        QCOMPARE(call(QStringLiteral("get_config"), {brightnessKey})
                     .arguments().value(0).value<QDBusVariant>()
                     .variant().toInt(), 100);

        const auto maximumKey = QStringLiteral(
            "/system/osso/dsm/display/max_display_brightness_levels");
        call(QStringLiteral("set_config"),
             {maximumKey, QVariant::fromValue(QDBusVariant(0))});
        call(QStringLiteral("reset_config"), {maximumKey});
        QCOMPARE(call(QStringLiteral("get_config"), {maximumKey})
                     .arguments().value(0).value<QDBusVariant>()
                     .variant().toInt(), 100);

        // The kernel loses the level on a blank; the next unblank must
        // put it back instead of leaving the panel black.
        QVERIFY(setBrightness(50));
        QCOMPARE(ledValue(), 128);
        QVERIFY(writeFile(led + QStringLiteral("/brightness"), "0\n"));
        QVERIFY(call(QStringLiteral("req_display_state_on")).type() ==
                QDBusMessage::ReplyMessage);
        QTRY_COMPARE(ledValue(), 128);

        QVERIFY(!setBrightness(-1));
        QVERIFY(!setBrightness(0));
        QCOMPARE(ledValue(), 128);
        QCOMPARE(call(QStringLiteral("get_config"), {brightnessKey})
                     .arguments().value(0).value<QDBusVariant>()
                     .variant().toInt(), 50);
        QVERIFY(setBrightness(1));
        QCOMPARE(ledValue(), 26);
        QCOMPARE(call(QStringLiteral("reset_config"), {brightnessKey})
                     .arguments().value(0).toInt(), 1);
        QCOMPARE(ledValue(), 255);
        QVERIFY(setBrightness(40));
        m_bridge->setBrightness(nullptr);
    }

    // The destructor flushed the last value; a new instance resumes it.
    DisplayBrightness restored(led, state);
    QCOMPARE(restored.percent(), 40);
    QCOMPARE(DisplayBrightness::rawLevel(1, 255), 26);
    QCOMPARE(DisplayBrightness::rawLevel(1, 10), 1);
    QCOMPARE(DisplayBrightness::rawLevel(-5, 255), 26);
    QCOMPARE(DisplayBrightness::rawLevel(1000, 255), 255);

    // A level stored below the floor by an older version is not resumed.
    QVERIFY(writeFile(state, "1\n"));
    QCOMPARE(DisplayBrightness(led, state).percent(), 100);
}

void TestMceCompatibilityBridge::bridgeStartAnnouncesTheCurrentBrightness()
{
    const QString led = m_dir.filePath(QStringLiteral("led"));
    QVERIFY(QDir(m_dir.path()).mkpath(QStringLiteral("led")));
    QVERIFY(writeFile(led + QStringLiteral("/max_brightness"), "255\n"));
    QVERIFY(writeFile(led + QStringLiteral("/brightness"), "0\n"));
    DisplayBrightness brightness(
        led, m_dir.filePath(QStringLiteral("state/display-brightness")));
    brightness.setPercent(40);

    // A client that queried before the bridge owned the name got no
    // answer, so the bridge must announce the value once it is serving.
    m_bridge->stop();
    m_bridge->setBrightness(&brightness);
    m_configChanges.clear();
    QVERIFY(m_client.connect(
        QString(), QStringLiteral("/com/nokia/mce/signal"),
        QStringLiteral("com.nokia.mce.signal"),
        QStringLiteral("config_change_ind"),
        QStringLiteral("sv"), this,
        SLOT(onConfigChange(QString, QDBusVariant))));
    QVERIFY(m_bridge->start());
    QTRY_VERIFY(m_configChanges.contains(QStringLiteral(
        "/system/osso/dsm/display/display_brightness")));
    QCOMPARE(m_configChanges.value(QStringLiteral(
        "/system/osso/dsm/display/display_brightness")).toInt(), 40);
    m_bridge->setBrightness(nullptr);
}

void TestMceCompatibilityBridge::onConfigChange(
    const QString &key, const QDBusVariant &value)
{
    m_configChanges.insert(key, value.variant());
}

void TestMceCompatibilityBridge::onAlarmFeedback(const QString &event)
{
    if (event == QLatin1String("powerkey"))
        ++m_alarmFeedback;
}

QTEST_GUILESS_MAIN(TestMceCompatibilityBridge)
#include "tst_mcecompat.moc"
