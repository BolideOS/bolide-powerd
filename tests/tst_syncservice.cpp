// bolide-syncd's service against a fake org.bluez and a fake notification
// server on a private bus. The fake BlueZ plays the phone.

#include "framer.h"
#include "notificationsink.h"
#include "powerdclient.h"
#include "syncservice.h"

#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QDBusPendingCallWatcher>
#include <QDBusVariant>
#include <QDBusVirtualObject>
#include <QJsonDocument>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#include <memory>

namespace {

const QString kAdapterPath = QStringLiteral("/org/bluez/hci0");
const QString kDevice = QStringLiteral("org.bluez.Device1");
const QString kCharacteristic = QStringLiteral("org.bluez.GattCharacteristic1");
const QString kPhone = kAdapterPath + QStringLiteral("/dev_AA");
const QString kOther = kAdapterPath + QStringLiteral("/dev_BB");
const QString kHeadphones = kAdapterPath + QStringLiteral("/dev_CC");

QString uuid(const char *number)
{
    return QStringLiteral("0000%1-0000-0000-0000-00a57e401d05")
        .arg(QLatin1String(number));
}

QJsonObject json(const char *text)
{
    return QJsonDocument::fromJson(QByteArray(text).replace('\'', '"'))
        .object();
}

class FakeBluez : public QDBusVirtualObject
{
public:
    explicit FakeBluez(const QDBusConnection &bus) : m_bus(bus)
    {
        objects[QDBusObjectPath(kAdapterPath)] = {
            {QStringLiteral("org.bluez.Adapter1"),
             {{QStringLiteral("Powered"), true},
              {QStringLiteral("Pairable"), true}}},
            {QStringLiteral("org.bluez.GattManager1"), {}},
            {QStringLiteral("org.bluez.LEAdvertisingManager1"), {}}};
    }

    QString introspect(const QString &) const override { return QString(); }

    bool handleMessage(const QDBusMessage &message,
                       const QDBusConnection &) override
    {
        const QString member = message.member();
        if (message.type() == QDBusMessage::SignalMessage)
            return false;
        calls << member;
        if (refused.contains(member) ||
            refused.contains(member + QString::number(calls.count(member)))) {
            m_bus.send(message.createErrorReply(
                QStringLiteral("org.bluez.Error.Failed"), QString()));
            return true;
        }
        if (member == QLatin1String("GetManagedObjects")) {
            m_bus.send(message.createReply(QVariant::fromValue(objects)));
            return true;
        }
        if (member == QLatin1String("Set"))
        {
            const QVariant value = message.arguments().value(2)
                                       .value<QDBusVariant>().variant();
            set << message.arguments().value(1).toString() +
                (value.type() != QVariant::Bool
                     ? QLatin1Char(' ') + value.toString()
                 : value.toBool() ? QStringLiteral(" on")
                                  : QStringLiteral(" off"));
        }
        if (member == QLatin1String("RegisterApplication"))
            readApplication(message);
        else if (member == QLatin1String("RegisterAdvertisement"))
            readAdvertisement(message);
        else
            m_bus.send(message.createReply());
        return true;
    }

    void addPhone(const QString &path, bool paired,
                  const QStringList &services = {})
    {
        objects[QDBusObjectPath(path)] = {{kDevice,
            {{QStringLiteral("Address"), path.right(2)},
             {QStringLiteral("Paired"), paired},
             {QStringLiteral("UUIDs"), services},
             {QStringLiteral("Connected"), false}}}};
    }

    void setPairable(bool on)
    {
        objects[QDBusObjectPath(kAdapterPath)]
               [QStringLiteral("org.bluez.Adapter1")]
               [QStringLiteral("Pairable")] = on;
    }

    void setConnected(const QString &path, bool connected)
    {
        change(path, kDevice, QStringLiteral("Connected"), connected);
    }

    void change(const QString &path, const QString &interface,
                const QString &property, bool value)
    {
        QDBusMessage signal = QDBusMessage::createSignal(
            path, QStringLiteral("org.freedesktop.DBus.Properties"),
            QStringLiteral("PropertiesChanged"));
        signal << interface << QVariantMap{{property, value}}
               << QStringList();
        m_bus.send(signal);
    }

    // BlueZ announces each object by itself, the adapter first.
    void announce(const QString &path)
    {
        QDBusMessage signal = objectSignal(QStringLiteral("InterfacesAdded"));
        signal << QVariant::fromValue(QDBusObjectPath(path))
               << QVariant::fromValue(objects.value(QDBusObjectPath(path)));
        m_bus.send(signal);
    }

    void withdraw(const QString &path)
    {
        QDBusMessage signal = objectSignal(QStringLiteral("InterfacesRemoved"));
        signal << QVariant::fromValue(QDBusObjectPath(path))
               << QStringList(objects.take(QDBusObjectPath(path)).keys());
        m_bus.send(signal);
    }

    static QDBusMessage objectSignal(const QString &name)
    {
        return QDBusMessage::createSignal(
            QStringLiteral("/"),
            QStringLiteral("org.freedesktop.DBus.ObjectManager"), name);
    }

    BluezObjects objects;
    QStringList calls;
    QStringList refused;
    QStringList set;
    // What the program registered, by UUID.
    QString client;
    QMap<QString, QString> characteristics;
    QMap<QString, QStringList> flags;
    QList<QVariantMap> advertisements;

private:
    // Like BlueZ, asks for the objects before it answers.
    void readApplication(const QDBusMessage &message)
    {
        client = message.service();
        ask(message, QStringLiteral("org.freedesktop.DBus.ObjectManager"),
            QStringLiteral("GetManagedObjects"), {},
            [this](const QDBusMessage &reply) {
            const auto found =
                qdbus_cast<BluezObjects>(reply.arguments().value(0));
            for (auto it = found.cbegin(); it != found.cend(); ++it) {
                const QVariantMap values = it.value().value(kCharacteristic);
                if (values.isEmpty())
                    continue;
                const QString id =
                    values.value(QStringLiteral("UUID")).toString();
                characteristics[id] = it.key().path();
                flags[id] =
                    values.value(QStringLiteral("Flags")).toStringList();
            }
        });
    }

    void readAdvertisement(const QDBusMessage &message)
    {
        ask(message, QStringLiteral("org.freedesktop.DBus.Properties"),
            QStringLiteral("GetAll"),
            {QStringLiteral("org.bluez.LEAdvertisement1")},
            [this](const QDBusMessage &reply) {
            advertisements <<
                qdbus_cast<QVariantMap>(reply.arguments().value(0));
        });
    }

    void ask(const QDBusMessage &request, const QString &interface,
             const QString &method, const QVariantList &arguments,
             std::function<void(const QDBusMessage &)> read)
    {
        QDBusMessage call = QDBusMessage::createMethodCall(
            request.service(),
            request.arguments().value(0).value<QDBusObjectPath>().path(),
            interface, method);
        call.setArguments(arguments);
        auto *watcher =
            new QDBusPendingCallWatcher(m_bus.asyncCall(call), this);
        connect(watcher, &QDBusPendingCallWatcher::finished, this,
                [this, request, read](QDBusPendingCallWatcher *finished) {
            finished->deleteLater();
            read(finished->reply());
            m_bus.send(request.createReply());
        });
    }

    QDBusConnection m_bus;
};

// Lipstick's side of org.freedesktop.Notifications.
class FakeLipstick : public QDBusVirtualObject
{
public:
    struct Entry {
        uint id;
        QString app;
        QString title;
        QString text;
        QVariantMap hints;
    };

    QString introspect(const QString &) const override { return QString(); }

    bool handleMessage(const QDBusMessage &message,
                       const QDBusConnection &bus) override
    {
        const QVariantList arguments = message.arguments();
        calls << message.member();
        if (message.member() == hung) {
            message.setDelayedReply(true);
        } else if (absent) {
            bus.send(message.createErrorReply(QDBusError::ServiceUnknown,
                                              QString()));
        } else if (message.member() == refused) {
            bus.send(message.createErrorReply(QStringLiteral("x.Failed"),
                                              QString()));
        } else if (message.member() == QLatin1String("Notify")) {
            const uint replaces = arguments.value(1).toUInt();
            if (replaces && replaces == dismissing) {
                dismiss(replaces);
                bus.send(message.createReply(0u));
                return true;
            }
            Entry entry{replaces ? replaces : ++m_lastId,
                        arguments.value(0).toString(),
                        arguments.value(3).toString(),
                        arguments.value(4).toString(),
                        qdbus_cast<QVariantMap>(arguments.value(6))};
            dismiss(entry.id);
            entries << entry;
            bus.send(message.createReply(entry.id));
        } else if (message.member() == QLatin1String("CloseNotification")) {
            dismiss(arguments.value(0).toUInt());
            bus.send(message.createReply());
        } else {
            bus.send(message.createReply(QVariant::fromValue(entries)));
        }
        return true;
    }

    void dismiss(uint id)
    {
        for (int i = entries.size() - 1; i >= 0; --i) {
            if (entries.at(i).id == id)
                entries.removeAt(i);
        }
    }
    QStringList titles() const
    {
        QStringList titles;
        for (const Entry &entry : entries)
            titles << entry.title;
        return titles;
    }
    int vibrating() const
    {
        int count = 0;
        for (const Entry &entry : entries)
            count += entry.hints.contains(QStringLiteral("x-nemo-feedback"));
        return count;
    }

    QList<Entry> entries;
    QStringList calls;
    QString refused;
    QString hung;
    bool absent = false;
    // The user dismisses this one while it is being replaced.
    uint dismissing = 0;

private:
    uint m_lastId = 0;
};

QDBusArgument &operator<<(QDBusArgument &argument,
                          const FakeLipstick::Entry &entry)
{
    argument.beginStructure();
    argument << entry.app << entry.id << QString() << entry.title
             << entry.text << QStringList() << entry.hints << -1;
    argument.endStructure();
    return argument;
}

const QDBusArgument &operator>>(const QDBusArgument &argument,
                                FakeLipstick::Entry &)
{
    return argument;
}

class FakeHealth : public HealthSource
{
public:
    void request(const QString &category, qint64, Reply reply) override
    {
        reply({{QStringLiteral("type"), QStringLiteral("data_hr")},
               {QStringLiteral("category"), category},
               {QStringLiteral("pad"), QString(3000, QLatin1Char('x'))}});
    }
    void acknowledge(const QJsonObject &, Accepted done) override
    {
        ++acks;
        done(accepts);
    }
    bool accepts = true;
    int acks = 0;
};

} // namespace

Q_DECLARE_METATYPE(FakeLipstick::Entry)

class TestSyncService : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase();
    void init();
    void cleanup();

    void testPublishesBothServices();
    void testOneAdvertisementIsEnough();
    void testRefusedServicesFail();
    void testBluetoothAloneNeedsAKnownPhone();
    void testAdapterBeforeItsDevices_data();
    void testAdapterBeforeItsDevices();
    void testForgetsOnlyOnEvidence_data();
    void testForgetsOnlyOnEvidence();
    void testForgottenByMistake_data();
    void testForgottenByMistake();
    void testBothAppsAtOnce();
    void testPairingOnlyWhenAsked_data();
    void testPairingOnlyWhenAsked();
    void testHealthIsForOnePhone();
    void testSecondPhoneIsRefused();
    void testDisconnectMidMessageThenAgain();
    void testBluezGoesAway();
    void testLiveGoesOn();
    void testLeavingInstantIsSaid_data();
    void testLeavingInstantIsSaid();
    void testSearchingFollowsThePhone();
    void testPairingEndsWithTheFirstApp();
    void testPairingOutlastsAKnownApp();
    void testOnlyApprovedPhones_data();
    void testOnlyApprovedPhones();
    void testHealthDataWaitsForMicrocore();
    void testCutTransferIsNoFailure_data();
    void testCutTransferIsNoFailure();

    void testNotificationsFollowTheSnapshot();
    void testDismissedStayAway();
    void testDismissedWhileReplaced();
    void testNotificationsWaitForTheSession();
    void testHungNotificationsGiveUp();
    void testWithoutASessionTheRestIsSynced();
    void testNotificationLimits();
    void testNotificationFailureIsReported();

public slots:
    void onValue(const QDBusMessage &message);

private:
    void start(const QString &reason = QStringLiteral("manual"),
               int afterCompletionMs = 300, bool opened = true,
               bool live = false);
    // The bus error, empty when the write was accepted.
    QString write(const char *id, const QByteArray &frame,
                  const QString &device = kPhone);
    void say(const char *id, const QJsonObject &message);
    void syncLink();
    void listen(bool on);
    QStringList phones() const;
    bool showSnapshot(const QJsonArray &items);

    QDBusConnection m_bluezBus{QString()};
    std::unique_ptr<FakeBluez> m_bluez;
    std::unique_ptr<FakeLipstick> m_lipstick;
    std::unique_ptr<QTemporaryDir> m_dir;
    std::unique_ptr<FakeHealth> m_health;
    std::unique_ptr<NotificationSink> m_sink;
    std::unique_ptr<SyncService> m_service;
    std::unique_ptr<QSignalSpy> m_finished;
    QMap<QString, FrameAssembler> m_assemblers;
    // By characteristic.
    QMap<QString, QList<QJsonObject>> m_heard;
    int m_largestFrame = 0;
    QList<int> m_holds;
    bool m_phonesKnown = true;
};

void TestSyncService::initTestCase()
{
    QVERIFY(QDBusConnection::sessionBus().isConnected());
    qDBusRegisterMetaType<BluezInterfaces>();
    qDBusRegisterMetaType<BluezObjects>();
    qDBusRegisterMetaType<FakeLipstick::Entry>();
    qDBusRegisterMetaType<QList<FakeLipstick::Entry>>();
}

void TestSyncService::init()
{
    m_bluezBus = QDBusConnection::connectToBus(QDBusConnection::SessionBus,
                                               QStringLiteral("bluez"));
    QVERIFY(m_bluezBus.registerService(QStringLiteral("org.bluez")));
    QVERIFY(m_bluezBus.registerService(
        QStringLiteral("org.freedesktop.Notifications")));
    m_bluez.reset(new FakeBluez(m_bluezBus));
    m_bluez->addPhone(kPhone, true);
    m_bluez->addPhone(kOther, true);
    m_bluez->addPhone(kHeadphones, true, {
        QStringLiteral("0000110b-0000-1000-8000-00805f9b34fb")});
    QVERIFY(m_bluezBus.registerVirtualObject(
        QStringLiteral("/"), m_bluez.get()));
    QVERIFY(m_bluezBus.registerVirtualObject(
        kAdapterPath, m_bluez.get(), QDBusConnection::SubPath));
    m_lipstick.reset(new FakeLipstick);
    QVERIFY(m_bluezBus.registerVirtualObject(
        QStringLiteral("/org/freedesktop/Notifications"), m_lipstick.get()));
    m_bluezBus.connect(QString(), QString(),
                       QStringLiteral("org.freedesktop.DBus.Properties"),
                       QStringLiteral("PropertiesChanged"), this,
                       SLOT(onValue(QDBusMessage)));
    m_dir.reset(new QTemporaryDir);
    m_health.reset(new FakeHealth);
    m_sink.reset(new NotificationSink(QDBusConnection::sessionBus(),
                                      m_dir->filePath("seen.json")));
    m_assemblers.clear();
    m_heard.clear();
    m_largestFrame = 0;
    m_phonesKnown = true;
}

void TestSyncService::cleanup()
{
    m_service.reset();
    m_sink.reset();
    m_bluez.reset();
    m_lipstick.reset();
    m_bluezBus = QDBusConnection(QString());
    QDBusConnection::disconnectFromBus(QStringLiteral("bluez"));
    QTRY_VERIFY(!QDBusConnection::sessionBus().interface()
                     ->isServiceRegistered(QStringLiteral("org.bluez")));
}

void TestSyncService::start(const QString &reason, int afterCompletionMs,
                            bool opened, bool live)
{
    m_service.reset();
    for (const char *address : {"AA", "BB"}) {
        if (m_phonesKnown)
            SyncState(m_dir->filePath("state.json"))
                .addPhone(QLatin1String(address));
    }
    m_service.reset(new SyncService(QDBusConnection::sessionBus(),
                                    m_dir->path(), m_health.get()));
    m_service->link().setSink(QStringLiteral("notifications"), m_sink.get());
    m_service->setTiming({20000, afterCompletionMs, 50, 30000});
    m_finished.reset(
        new QSignalSpy(m_service.get(), &SyncService::finished));
    PowerdClient::Terms terms;
    terms.reason = reason;
    terms.battery = 70;
    terms.opened = opened;
    terms.live = live;
    m_holds.clear();
    connect(m_service.get(), &SyncService::hold, this,
            [this](int ms) { m_holds << ms; });
    m_service->start(terms);
}

QString TestSyncService::write(const char *id, const QByteArray &frame,
                               const QString &device)
{
    QDBusMessage call = QDBusMessage::createMethodCall(
        m_bluez->client, m_bluez->characteristics.value(uuid(id)),
        kCharacteristic, QStringLiteral("WriteValue"));
    call << frame << QVariantMap{
        {QStringLiteral("device"),
         QVariant::fromValue(QDBusObjectPath(device))},
        {QStringLiteral("mtu"), QVariant::fromValue(quint16(100))},
        {QStringLiteral("offset"), QVariant::fromValue(quint16(0))}};
    // A write with response. BlueZ 5.79 passes it on without asking for an
    // answer if the characteristic can also be written without response, and
    // the phone's write times out. It waits 5 s for an answer otherwise.
    if (m_bluez->flags.value(uuid(id))
            .contains(QStringLiteral("write-without-response"))) {
        m_bluezBus.send(call);
        return QStringLiteral("timeout");
    }
    QDBusPendingCallWatcher watcher(m_bluezBus.asyncCall(call, 5000));
    QSignalSpy done(&watcher, &QDBusPendingCallWatcher::finished);
    if (!watcher.isFinished())
        done.wait(6000);
    return watcher.error().name();
}

void TestSyncService::say(const char *id, const QJsonObject &message)
{
    for (const QByteArray &frame : Framer::encode(message, 97))
        QCOMPARE(write(id, frame), QString());
}

void TestSyncService::onValue(const QDBusMessage &message)
{
    // One can still be on its way when a test ends.
    if (!m_bluez ||
        message.arguments().value(0).toString() != kCharacteristic)
        return;
    const QString id = m_bluez->characteristics.key(message.path());
    const QByteArray frame =
        qdbus_cast<QVariantMap>(message.arguments().value(1))
            .value(QStringLiteral("Value")).toByteArray();
    m_largestFrame = qMax(m_largestFrame, frame.size());
    const QJsonObject whole = m_assemblers[id].add(frame);
    if (!whole.isEmpty())
        m_heard[id.mid(4, 4)] << whole;
}

void TestSyncService::testPublishesBothServices()
{
    start(QStringLiteral("pairing"));
    QTRY_COMPARE(m_bluez->advertisements.size(), 2);
    QCOMPARE(m_bluez->characteristics.size(), 5);
    for (const char *id : {"a002", "a003"})
        QCOMPARE(m_bluez->flags.value(uuid(id)),
                 (QStringList{QStringLiteral("encrypt-write"),
                              QStringLiteral("encrypt-notify")}));
    for (const QStringList &flags : qAsConst(m_bluez->flags)) {
        for (const char *open : {"read", "write", "notify"})
            QVERIFY(!flags.contains(QLatin1String(open)));
    }
    QStringList advertised;
    for (const QVariantMap &advertisement : qAsConst(m_bluez->advertisements)) {
        QCOMPARE(advertisement.value(QStringLiteral("Type")).toString(),
                 QStringLiteral("peripheral"));
        advertised += advertisement.value(QStringLiteral("ServiceUUIDs"))
                          .toStringList();
    }
    QCOMPARE(advertised, (QStringList{uuid("a001"), uuid("b001")}));

    QDBusMessage read = QDBusMessage::createMethodCall(
        m_bluez->client, m_bluez->characteristics.value(uuid("a004")),
        kCharacteristic, QStringLiteral("ReadValue"));
    read << QVariantMap{{QStringLiteral("device"),
                         QVariant::fromValue(QDBusObjectPath(kPhone))}};
    QDBusPendingCallWatcher watcher(m_bluezBus.asyncCall(read));
    QSignalSpy done(&watcher, &QDBusPendingCallWatcher::finished);
    QVERIFY(done.wait());
    QCOMPARE(QJsonDocument::fromJson(
                 watcher.reply().arguments().value(0).toByteArray())
                 .object().value(QStringLiteral("bat")).toInt(), 70);
}

void TestSyncService::testOneAdvertisementIsEnough()
{
    m_bluez->refused << QStringLiteral("RegisterAdvertisement1");
    start();
    QTRY_COMPARE(m_bluez->advertisements.size(), 1);
    QTest::qWait(50);
    QCOMPARE(m_finished->count(), 0);
}

void TestSyncService::testRefusedServicesFail()
{
    m_bluez->refused << QStringLiteral("RegisterApplication");
    start();
    QTRY_COMPARE(m_finished->count(), 1);
    QCOMPARE(m_finished->first().first().toString(), QStringLiteral("failed"));
}

void TestSyncService::testBluetoothAloneNeedsAKnownPhone()
{
    m_phonesKnown = false;
    start(QStringLiteral("bluetooth"));
    QTRY_COMPARE(m_finished->count(), 1);
    QCOMPARE(m_finished->first(),
             (QVariantList{QStringLiteral("no_phone"), QStringList()}));
    QVERIFY(!m_bluez->calls.contains(QStringLiteral("RegisterApplication")));

    SyncState(m_dir->filePath("state.json"))
        .addPhone(QStringLiteral("AA"));
    start(QStringLiteral("bluetooth"));
    QTRY_COMPARE(m_bluez->advertisements.size(), 1);

    // Unpaired since: forgotten.
    m_bluez->addPhone(kPhone, false);
    start(QStringLiteral("bluetooth"));
    QTRY_COMPARE(m_finished->count(), 1);
    QCOMPARE(m_finished->first(),
             (QVariantList{QStringLiteral("no_phone"), QStringList()}));
}

QStringList TestSyncService::phones() const
{
    return SyncState(m_dir->filePath("state.json")).phones();
}

void TestSyncService::testAdapterBeforeItsDevices_data()
{
    QTest::addColumn<QString>("reason");
    QTest::addColumn<bool>("loaded");
    for (const char *reason : {"bluetooth", "instant", "scheduled"}) {
        QTest::addRow("%s", reason) << reason << true;
        QTest::addRow("%s, devices later", reason) << reason << false;
    }
}

void TestSyncService::testAdapterBeforeItsDevices()
{
    QFETCH(QString, reason);
    QFETCH(bool, loaded);
    const BluezObjects all = m_bluez->objects;
    m_bluez->objects.clear();
    start(reason, 20000, true, reason == QLatin1String("instant"));
    QTRY_COMPARE(m_bluez->calls.size(), 1);
    QTest::qWait(50);

    m_bluez->objects = all;
    if (!loaded) {
        for (const QString &path : {kPhone, kOther, kHeadphones})
            m_bluez->objects.remove(QDBusObjectPath(path));
    }
    m_bluez->announce(kAdapterPath);
    if (loaded)
        m_bluez->announce(kPhone);
    QTRY_VERIFY(!m_bluez->advertisements.isEmpty());
    if (!loaded) {
        QTest::qWait(50);
        m_bluez->objects = all;
        m_bluez->announce(kPhone);
    }
    m_bluez->setConnected(kPhone, true);
    say("b002", json("{'type':'hello','v':1}"));
    QCOMPARE(phones(), (QStringList{QStringLiteral("AA"),
                                    QStringLiteral("BB")}));
    QCOMPARE(m_finished->count(), 0);
}

void TestSyncService::testForgetsOnlyOnEvidence_data()
{
    QTest::addColumn<QString>("event");
    QTest::addColumn<bool>("forgotten");
    QTest::newRow("loaded without a pairing") << "loaded" << true;
    QTest::newRow("pairing read late") << "late" << false;
    QTest::newRow("pairing ended") << "unpaired" << true;
    QTest::newRow("removed") << "removed" << true;
    QTest::newRow("removed with the adapter") << "adapter" << false;
    QTest::newRow("BlueZ ends") << "ends" << false;
    QTest::newRow("its second object removed") << "merged" << false;
}

void TestSyncService::testForgetsOnlyOnEvidence()
{
    QFETCH(QString, event);
    QFETCH(bool, forgotten);
    const QString twin = kAdapterPath + QStringLiteral("/dev_RPA_AA");
    if (event == QLatin1String("merged"))
        m_bluez->objects[QDBusObjectPath(twin)] =
            m_bluez->objects.value(QDBusObjectPath(kPhone));
    start(QStringLiteral("instant"), 1, false, true);
    QTRY_COMPARE(m_bluez->advertisements.size(), 1);
    if (event == QLatin1String("loaded")) {
        m_bluez->addPhone(kPhone, false);
        m_bluez->announce(kPhone);
    } else if (event == QLatin1String("late")) {
        m_bluez->addPhone(kPhone, false);
        m_bluez->announce(kPhone);
        m_bluez->addPhone(kPhone, true);
    } else if (event == QLatin1String("unpaired")) {
        m_bluez->addPhone(kPhone, false);
        m_bluez->change(kPhone, kDevice, QStringLiteral("Paired"), false);
    } else if (event == QLatin1String("merged")) {
        m_bluez->withdraw(twin);
    } else {
        if (event == QLatin1String("ends"))
            m_bluez->refused << QStringLiteral("GetManagedObjects");
        m_bluez->withdraw(kPhone);
        if (event == QLatin1String("adapter"))
            m_bluez->withdraw(kAdapterPath);
    }
    QTRY_COMPARE(m_bluez->calls.count(QStringLiteral("GetManagedObjects")), 2);
    QTest::qWait(50);
    QCOMPARE(phones().contains(QStringLiteral("AA")), !forgotten);
    QVERIFY(phones().contains(QStringLiteral("BB")));
}

void TestSyncService::testForgottenByMistake_data()
{
    QTest::addColumn<QString>("reason");
    QTest::addColumn<bool>("served");
    QTest::newRow("the user lets phones in") << "pairing" << true;
    QTest::newRow("by itself") << "scheduled" << false;
}

void TestSyncService::testForgottenByMistake()
{
    QFETCH(QString, reason);
    QFETCH(bool, served);
    m_phonesKnown = false;
    {
        SyncState state(m_dir->filePath("state.json"));
        state.addPhone(QStringLiteral("AA"));
        state.forgetPhone(QStringLiteral("AA"));
    }
    start(reason);
    QTRY_COMPARE(m_bluez->advertisements.size(), served ? 2 : 1);
    const auto frames = Framer::encode(json("{'type':'hello','v':1}"), 97);
    QCOMPARE(write("b002", frames.first()).isEmpty(), served);
    QCOMPARE(phones().contains(QStringLiteral("AA")), served);
    // Paired, but never let in.
    QVERIFY(!write("b002", frames.first(), kOther).isEmpty());
}

void TestSyncService::testBothAppsAtOnce()
{
    start();
    QTRY_COMPARE(m_bluez->advertisements.size(), 2);
    m_bluez->setConnected(kPhone, true);
    // Two apps of one phone write in turns.
    const auto hello = Framer::encode(
        json("{'type':'hello','v':1,'app':'SilentPulse','time_ms':0}"), 20);
    const auto request = Framer::encode(
        json("{'type':'request_data','category':'hr','since':'x'}"), 20);
    for (int i = 0; i < qMax(hello.size(), request.size()); ++i) {
        if (i < hello.size())
            QCOMPARE(write("b002", hello.at(i)), QString());
        if (i < request.size())
            QCOMPARE(write("a002", request.at(i)), QString());
    }
    QTRY_COMPARE(m_heard.value("b003").size(), 1);
    QCOMPARE(m_heard.value("b003").first()
                 .value(QStringLiteral("battery")).toInt(), 70);
    QTRY_COMPARE(m_heard.value("a003").size(), 1);
    // The MTU of the writes, less the header.
    QCOMPARE(m_largestFrame, 97);

    say("b002", json("{'type':'notifications','digest':'d','items':["
                     "{'id':'1','app':'A','title':'T','text':'x'}]}"));
    QTRY_COMPARE(m_heard.value("b003").size(), 2);
    QCOMPARE(m_heard.value("b003").last(),
             json("{'type':'ack','of':'notifications','digest':'d',"
                  "'ok':true}"));
    QCOMPARE(m_lipstick->entries.size(), 1);
    say("b002", json("{'type':'sync_complete'}"));
    say("a002", json("{'type':'ack','category':'hr'}"));
    QCOMPARE(m_health->acks, 1);
    QCOMPARE(m_finished->count(), 0);
    say("a002", json("{'type':'sync_complete'}"));
    QTRY_COMPARE(m_finished->count(), 1);
    QCOMPARE(m_finished->first().first().toString(), QStringLiteral("synced"));
    QCOMPARE(m_finished->first().last().toStringList().size(), 2);

    // Next time the digest is known, and both being done ends it at once.
    m_bluez->advertisements.clear();
    m_heard.clear();
    start(QStringLiteral("scheduled"), 20000);
    QTRY_COMPARE(m_bluez->advertisements.size(), 1);
    say("b002", json("{'type':'hello','v':1}"));
    QTRY_COMPARE(m_heard.value("b003").size(), 1);
    QCOMPARE(m_heard.value("b003").first()
                 .value(QStringLiteral("digests")).toObject(),
             json("{'notifications':'d'}"));
    say("b002", json("{'type':'sync_complete'}"));
    say("a002", json("{'type':'sync_complete'}"));
    QTRY_COMPARE(m_finished->count(), 1);
}

void TestSyncService::testPairingOnlyWhenAsked_data()
{
    QTest::addColumn<QString>("reason");
    QTest::addColumn<bool>("opened");
    QTest::addColumn<bool>("before");
    QTest::addColumn<QStringList>("during");
    QTest::addColumn<QStringList>("after");
    const QStringList none;
    const QStringList on{QStringLiteral("Pairable on")};
    const QStringList off{QStringLiteral("Pairable off")};
    // powerd's to open and close.
    QTest::newRow("pairing") << "pairing" << true << false << none << none;
    QTest::newRow("sync now") << "manual" << true << true << off << on;
    QTest::newRow("schedule") << "scheduled" << true << true << off << on;
    // Headphones may be pairing just now.
    QTest::newRow("in use") << "scheduled" << false << true << none << none;
}

void TestSyncService::testPairingOnlyWhenAsked()
{
    QFETCH(QString, reason);
    QFETCH(bool, opened);
    QFETCH(bool, before);
    QFETCH(QStringList, during);
    QFETCH(QStringList, after);
    m_bluez->setPairable(before);
    start(reason, 300, opened);
    QTRY_COMPARE(m_bluez->advertisements.size(), reason == QLatin1String("scheduled") ? 1 : 2);
    QCOMPARE(m_bluez->set, during);
    if (during == QStringList{QStringLiteral("Pairable off")}) {
        // The shell's prompt registers.
        m_bluez->change(kAdapterPath, QStringLiteral("org.bluez.Adapter1"),
                        QStringLiteral("Pairable"), true);
        QTRY_COMPARE(m_bluez->set, during + during);
    }
    m_bluez->set.clear();
    say("b002", json("{'type':'hello','v':1}"));
    say("b002", json("{'type':'sync_complete'}"));
    QTRY_COMPARE(m_finished->count(), 1);
    QCOMPARE(m_bluez->set, after);
    QCOMPARE(m_bluez->calls.contains(QStringLiteral("Disconnect")), opened);
}

void TestSyncService::testHealthIsForOnePhone()
{
    start();
    QTRY_COMPARE(m_bluez->advertisements.size(), 2);
    const QJsonObject request =
        json("{'type':'request_data','category':'hr'}");
    m_bluez->setConnected(kPhone, true);
    say("a002", request);
    QTRY_COMPARE(m_heard.value("a003").size(), 1);
    // BlueZ sends a value to everyone who subscribed.
    m_bluez->setConnected(kOther, true);
    QTest::qWait(20);
    say("a002", request);
    QTRY_COMPARE(m_heard.value("a002").size(), 1);
    QCOMPARE(m_heard.value("a002").first()
                 .value(QStringLiteral("type")).toString(),
             QStringLiteral("error"));
    QCOMPARE(m_heard.value("a003").size(), 1);
    // Something that says it is headphones may do so too.
    m_bluez->setConnected(kOther, false);
    m_bluez->setConnected(kHeadphones, true);
    QTest::qWait(20);
    say("a002", request);
    QTRY_COMPARE(m_heard.value("a002").size(), 2);
    QCOMPARE(m_heard.value("a003").size(), 1);
    // Those that the watch has connected to do not.
    m_service->setConnectedByWatch([](const QString &address) {
        return address == QLatin1String("CC");
    });
    say("a002", request);
    QTRY_COMPARE(m_heard.value("a003").size(), 2);
    // Another phone is none, even if the watch has connected to it.
    m_service->setConnectedByWatch([](const QString &) { return true; });
    m_bluez->setConnected(kOther, true);
    QTest::qWait(20);
    say("a002", request);
    QTRY_COMPARE(m_heard.value("a002").size(), 3);
    QCOMPARE(m_heard.value("a003").size(), 2);
}

void TestSyncService::testSecondPhoneIsRefused()
{
    start();
    QTRY_COMPARE(m_bluez->advertisements.size(), 2);
    say("b002", json("{'type':'hello','v':1}"));
    QCOMPARE(write("b002", QByteArray(1, '\0') + "{}", kOther),
             QStringLiteral("org.bluez.Error.NotPermitted"));
    // Not even once the first is gone; that one may come back.
    m_bluez->setConnected(kPhone, false);
    QTest::qWait(50);
    QCOMPARE(write("b002", QByteArray(1, '\0') + "{}", kOther),
             QStringLiteral("org.bluez.Error.NotPermitted"));
    say("b002", json("{'type':'hello','v':1}"));
}

void TestSyncService::testDisconnectMidMessageThenAgain()
{
    start();
    QTRY_COMPARE(m_bluez->advertisements.size(), 2);
    say("b002", json("{'type':'hello','v':1}"));
    QCOMPARE(write("b002", QByteArray("\x01{\"type\":")), QString());
    m_bluez->setConnected(kPhone, false);
    QTest::qWait(50);
    // The rest of it means nothing now, and the phone must greet again.
    QCOMPARE(write("b002", QByteArray("\x03\"sync_complete\"}")), QString());
    say("b002", json("{'type':'sync_complete'}"));
    QTRY_COMPARE(m_heard.value("b003").size(), 2);
    QCOMPARE(m_heard.value("b003").last()
                 .value(QStringLiteral("error")).toString(),
             QStringLiteral("hello_expected"));
    say("b002", json("{'type':'hello','v':1}"));
    say("b002", json("{'type':'sync_complete'}"));
    QTRY_COMPARE(m_finished->count(), 1);
    QCOMPARE(m_finished->first().first().toString(), QStringLiteral("synced"));
}

void TestSyncService::testBluezGoesAway()
{
    start();
    QTRY_COMPARE(m_bluez->advertisements.size(), 2);
    m_bluezBus.unregisterService(QStringLiteral("org.bluez"));
    QTRY_COMPARE(m_finished->count(), 1);
    QCOMPARE(m_finished->first().first().toString(), QStringLiteral("failed"));
}

void TestSyncService::testLiveGoesOn()
{
    start(QStringLiteral("instant"), 1, false, true);
    QSignalSpy synced(m_service.get(), &SyncService::synced);
    QTRY_COMPARE(m_bluez->advertisements.size(), 1);
    QVERIFY(m_bluez->set.isEmpty());
    m_bluez->setConnected(kPhone, true);
    say("b002", json("{'type':'hello','v':1}"));
    QTRY_COMPARE(m_heard.value("b003").size(), 1);
    QVERIFY(m_heard.value("b003").first()
                .value(QStringLiteral("live")).toBool());
    say("a002", json("{'type':'request_data','category':'hr'}"));
    say("b002", json("{'type':'sync_complete'}"));
    // The other app is still at it.
    QCOMPARE(synced.count(), 0);
    say("a002", json("{'type':'sync_complete'}"));
    QCOMPARE(synced.count(), 1);
    QCOMPARE(m_holds, (QList<int>{30000}));

    // Later sets need no new hello, and vibrate like the first.
    for (const char *id : {"1", "2"}) {
        m_heard.clear();
        m_holds.clear();
        say("b002", {{QStringLiteral("type"), QStringLiteral("notifications")},
                     {QStringLiteral("digest"), QLatin1String(id)},
                     {QStringLiteral("items"), QJsonArray{QJsonObject{
                         {QStringLiteral("id"), QLatin1String(id)},
                         {QStringLiteral("app"), QStringLiteral("A")},
                         {QStringLiteral("title"), QLatin1String(id)},
                         {QStringLiteral("text"), QStringLiteral("x")}}}}});
        QTRY_COMPARE(m_lipstick->titles(), QStringList{QLatin1String(id)});
        QTRY_COMPARE(m_heard.value("b003").size(), 1);
        QCOMPARE(m_lipstick->vibrating(), 1);
        say("b002", json("{'type':'sync_complete'}"));
        // All that powerd hears of it.
        QCOMPARE(m_holds, (QList<int>{30000}));
        QTRY_COMPARE(m_heard.value("b003").size(), 2);
    }
    QCOMPARE(synced.count(), 3);

    // Away, and nobody to tell.
    m_heard.clear();
    m_bluez->setConnected(kPhone, false);
    QTest::qWait(100);
    // Back at once to set the clock. It has nothing new.
    m_lipstick->calls.clear();
    m_bluez->setConnected(kPhone, true);
    say("b002", json("{'type':'hello','v':1}"));
    QTRY_COMPARE(m_heard.value("b003").size(), 1);
    QCOMPARE(m_heard.value("b003").first()
                 .value(QStringLiteral("digests")).toObject(),
             json("{'notifications':'2'}"));
    say("b002", json("{'type':'sync_complete'}"));
    QVERIFY(m_lipstick->calls.isEmpty());
    QVERIFY(!m_heard.contains("a002"));
    QCOMPARE(m_finished->count(), 0);
    m_service->stop();
    QTRY_COMPARE(m_finished->count(), 1);
    QVERIFY(m_bluez->calls.contains(QStringLiteral("Disconnect")));
}

void TestSyncService::testLeavingInstantIsSaid_data()
{
    QTest::addColumn<bool>("live");
    QTest::addColumn<bool>("connected");
    QTest::newRow("left") << false << true;
    QTest::newRow("left, and nobody there") << false << false;
    QTest::newRow("paused") << true << true;
}

void TestSyncService::testLeavingInstantIsSaid()
{
    QFETCH(bool, live);
    QFETCH(bool, connected);
    start(QStringLiteral("instant"), 1, false, true);
    m_service->setLiveCheck(
        [live](std::function<void(bool)> handler) { handler(live); });
    QTRY_COMPARE(m_bluez->advertisements.size(), 1);
    if (connected) {
        m_bluez->setConnected(kPhone, true);
        say("b002", json("{'type':'hello','v':1}"));
        QTRY_COMPARE(m_heard.value("b003").size(), 1);
        m_heard.clear();
    }
    QElapsedTimer taken;
    taken.start();
    m_service->stop();
    if (!live && connected) {
        const QJsonObject goodbye =
            json("{'type':'watch_state','live':false}");
        QTRY_COMPARE(m_heard.value("a002"), QList<QJsonObject>{goodbye});
        QCOMPARE(m_heard.value("b003"), QList<QJsonObject>{goodbye});
        QVERIFY(!m_bluez->calls.contains(QStringLiteral("Disconnect")));
        // The phone hangs up by itself.
        m_bluez->setConnected(kPhone, false);
    }
    QTRY_COMPARE(m_finished->count(), 1);
    QVERIFY(taken.elapsed() < 1000);
    QCOMPARE(m_bluez->calls.contains(QStringLiteral("Disconnect")), live);
    QCOMPARE(m_heard.isEmpty(), live || !connected);
}

void TestSyncService::testSearchingFollowsThePhone()
{
    start(QStringLiteral("instant"), 1, false, true);
    QSignalSpy searching(m_service.get(), &SyncService::searching);
    QTRY_COMPARE(m_bluez->advertisements.size(), 1);
    m_bluez->setConnected(kHeadphones, true);
    m_bluez->setConnected(kHeadphones, false);
    m_bluez->setConnected(kPhone, true);
    QTRY_COMPARE(searching.count(), 1);
    QCOMPARE(searching.takeFirst().first().toBool(), false);
    m_bluez->setConnected(kPhone, false);
    QTRY_COMPARE(searching.count(), 1);
    QCOMPARE(searching.takeFirst().first().toBool(), true);
}

void TestSyncService::testPairingEndsWithTheFirstApp()
{
    // Instant follows, so the phone is told to stay, and let go of.
    start(QStringLiteral("pairing"), 20000, false, true);
    QTRY_COMPARE(m_bluez->advertisements.size(), 2);
    for (const QVariantMap &advertisement : qAsConst(m_bluez->advertisements))
        QCOMPARE(advertisement.value(QStringLiteral("LocalName")).toString(),
                 QSysInfo::machineHostName().left(29));
    say("b002", json("{'type':'hello','v':1}"));
    QTRY_COMPARE(m_heard.value("b003").size(), 1);
    QVERIFY(m_heard.value("b003").first()
                .value(QStringLiteral("live")).toBool());
    say("b002", json("{'type':'sync_complete'}"));
    QTRY_COMPARE(m_finished->count(), 1);
    QCOMPARE(m_finished->first(),
             (QVariantList{QStringLiteral("synced"),
                           QStringList{QStringLiteral("link")}}));
    QVERIFY(m_bluez->calls.contains(QStringLiteral("Disconnect")));
    QVERIFY(m_holds.isEmpty());
}

// What an app that has nothing to send does.
void TestSyncService::syncLink()
{
    m_heard.clear();
    m_bluez->setConnected(kPhone, true);
    say("b002", json("{'type':'hello','v':1}"));
    QTRY_COMPARE(m_heard.value("b003").size(), 1);
    say("b002", json("{'type':'sync_complete'}"));
}

void TestSyncService::testPairingOutlastsAKnownApp()
{
    start();
    QTRY_COMPARE(m_bluez->advertisements.size(), 2);
    syncLink();
    QTRY_COMPARE(m_finished->count(), 1);

    start(QStringLiteral("pairing"), 50, false, true);
    QTRY_COMPARE(m_bluez->advertisements.size(), 4);
    syncLink();
    QTest::qWait(200);
    QCOMPARE(m_finished->count(), 0);
    // The other app of this phone is what this was for.
    say("a002", json("{'type':'sync_complete'}"));
    QTRY_COMPARE(m_finished->count(), 1);
    QCOMPARE(m_finished->first().last().toStringList().size(), 2);
}

void TestSyncService::testOnlyApprovedPhones_data()
{
    QTest::addColumn<QString>("reason");
    QTest::addColumn<bool>("paired");
    QTest::addColumn<bool>("served");
    QTest::newRow("paired in the window") << "pairing" << true << true;
    QTest::newRow("paired long ago") << "pairing" << false << false;
    QTest::newRow("paired outside of it") << "instant" << true << false;
    QTest::newRow("a scheduled sync") << "scheduled" << false << false;
}

void TestSyncService::testOnlyApprovedPhones()
{
    QFETCH(QString, reason);
    QFETCH(bool, paired);
    QFETCH(bool, served);
    m_phonesKnown = false;
    start(reason, 20000, true, reason == QLatin1String("instant"));
    QTRY_VERIFY(!m_bluez->advertisements.isEmpty());
    m_bluez->setConnected(kPhone, true);
    if (paired)
        m_bluez->change(kPhone, kDevice, QStringLiteral("Paired"), true);
    QTest::qWait(50);
    const auto frames = Framer::encode(json("{'type':'hello','v':1}"), 97);
    const QString refused = QStringLiteral("org.bluez.Error.NotPermitted");
    QCOMPARE(write("b002", frames.first()), served ? QString() : refused);
    QCOMPARE(SyncState(m_dir->filePath("state.json")).phones(),
             served ? QStringList{QStringLiteral("AA")} : QStringList());
    if (served) {
        // Known from now on, even if it did not finish.
        start(QStringLiteral("scheduled"));
        QTRY_COMPARE(m_bluez->advertisements.size(), 3);
        QCOMPARE(write("b002", frames.first()), QString());
    }
}

void TestSyncService::listen(bool on)
{
    QDBusMessage call = QDBusMessage::createMethodCall(
        m_bluez->client, m_bluez->characteristics.value(uuid("a002")),
        kCharacteristic,
        on ? QStringLiteral("StartNotify") : QStringLiteral("StopNotify"));
    QDBusPendingCallWatcher watcher(m_bluezBus.asyncCall(call));
    QSignalSpy done(&watcher, &QDBusPendingCallWatcher::finished);
    QVERIFY(done.wait());
}

void TestSyncService::testHealthDataWaitsForMicrocore()
{
    start(QStringLiteral("instant"), 1, false, true);
    QTRY_COMPARE(m_bluez->advertisements.size(), 1);
    const auto told = [this] {
        QTest::qWait(50);
        return m_heard.value("a002").size();
    };
    // SilentPulse alone: nobody to tell, and no reason to stay awake.
    syncLink();
    m_holds.clear();
    m_service->noteHealthData(false);
    m_service->noteHealthData(true);
    QCOMPARE(told(), 0);
    QVERIFY(m_holds.isEmpty());
    // Kept until Microcore listens, and told once.
    listen(true);
    QCOMPARE(told(), 1);
    QCOMPARE(m_heard.value("a002").first(), json("{'type':'data_changed'}"));
    QCOMPARE(m_holds, QList<int>{10000});
    listen(true);
    QCOMPARE(told(), 1);
    // Not again within 15 minutes, unless it is urgent.
    m_service->noteHealthData(false);
    QCOMPARE(told(), 1);
    // Not while it is at it, but afterwards: this is newer than what it got.
    const QJsonObject request =
        json("{'type':'request_data','category':'hr'}");
    const QJsonObject done = json("{'type':'sync_complete'}");
    const QJsonObject ack = json("{'type':'ack','category':'hr'}");
    say("a002", request);
    say("a002", ack);
    m_service->noteHealthData(true);
    QCOMPARE(told(), 1);
    say("a002", done);
    QCOMPARE(told(), 2);
    // Nothing confirmed, or not accepted: still to be told.
    say("a002", request);
    say("a002", done);
    m_service->noteHealthData(true);
    QCOMPARE(told(), 3);
    m_health->accepts = false;
    say("a002", request);
    say("a002", ack);
    say("a002", done);
    m_health->accepts = true;
    QVERIFY(m_service->hasHealthToTell());
    // Cut short after the first confirmation.
    say("a002", request);
    say("a002", ack);
    m_bluez->setConnected(kPhone, false);
    QTest::qWait(20);
    QVERIFY(m_service->hasHealthToTell());
    m_bluez->setConnected(kPhone, true);
    say("a002", request);
    say("a002", ack);
    say("a002", done);
    QVERIFY(!m_service->hasHealthToTell());
    QCOMPARE(told(), 3);

    // It would be refused now, so it is told once the other is gone.
    m_bluez->setConnected(kOther, true);
    QTest::qWait(20);
    m_service->noteHealthData(true);
    QCOMPARE(told(), 3);
    m_bluez->setConnected(kOther, false);
    QTRY_COMPARE(told(), 4);
}

void TestSyncService::testCutTransferIsNoFailure_data()
{
    QTest::addColumn<QString>("reason");
    QTest::newRow("sync now") << "manual";
    QTest::newRow("schedule") << "scheduled";
    QTest::newRow("instant") << "instant";
}

void TestSyncService::testCutTransferIsNoFailure()
{
    QFETCH(QString, reason);
    const bool instant = reason == QLatin1String("instant");
    start(reason, 300, !instant, instant);
    QTRY_COMPARE(m_bluez->advertisements.size(), reason == QLatin1String("manual") ? 2 : 1);
    const auto notifications = [this](const char *digest, const char *text,
                                      int pages) {
        say("b002", {{QStringLiteral("type"), QStringLiteral("notifications")},
                     {QStringLiteral("digest"), QLatin1String(digest)},
                     {QStringLiteral("pages"), pages},
                     {QStringLiteral("items"), QJsonArray{QJsonObject{
                         {QStringLiteral("id"), QStringLiteral("1")},
                         {QStringLiteral("app"), QStringLiteral("A")},
                         {QStringLiteral("title"), QStringLiteral("T")},
                         {QStringLiteral("text"), QLatin1String(text)}}}}});
    };
    m_bluez->setConnected(kPhone, true);
    say("b002", json("{'type':'hello','v':1}"));
    notifications("1", "shown", 1);
    QTRY_COMPARE(m_lipstick->vibrating(), 1);
    QTRY_COMPARE(m_heard.value("b003").size(), 2);
    // The user hides the text while more is on its way.
    notifications("2", "more", 2);
    m_bluez->setConnected(kPhone, false);
    QTest::qWait(600);
    QCOMPARE(m_finished->count(), 0);

    m_heard.clear();
    m_bluez->setConnected(kPhone, true);
    say("b002", json("{'type':'hello','v':1}"));
    QTRY_COMPARE(m_heard.value("b003").size(), 1);
    notifications("3", "", 1);
    QTRY_COMPARE(m_heard.value("b003").size(), 2);
    QVERIFY(m_heard.value("b003").last().value(QStringLiteral("ok")).toBool());
    QCOMPARE(m_lipstick->titles(), QStringList{QStringLiteral("T")});
    QCOMPARE(m_lipstick->vibrating(), 0);
    say("b002", json("{'type':'sync_complete'}"));
    if (instant)
        m_service->stop();
    QTRY_COMPARE(m_finished->count(), 1);
    if (!instant)
        QCOMPARE(m_finished->first().first().toString(),
                 QStringLiteral("synced"));
}

bool TestSyncService::showSnapshot(const QJsonArray &items)
{
    int answers = 0;
    bool ok = false;
    m_sink->replace(items, [&](bool result) {
        ++answers;
        ok = result;
    });
    const bool answered = QTest::qWaitFor([&] { return answers > 0; }, 2000);
    QTest::qWait(20);
    return answered && answers == 1 && ok;
}

static QJsonObject item(const char *id, const QString &title,
                        bool silent = false)
{
    return {{QStringLiteral("id"), QLatin1String(id)},
            {QStringLiteral("app"), QStringLiteral("Chat")},
            {QStringLiteral("title"), title},
            {QStringLiteral("text"), QStringLiteral("t")},
            {QStringLiteral("time_ms"), 1798797875307.0},
            {QStringLiteral("silent"), silent}};
}

void TestSyncService::testNotificationsFollowTheSnapshot()
{
    const QString a = QStringLiteral("A");
    const QString b = QStringLiteral("B");
    const QString c = QStringLiteral("C");
    QVERIFY(showSnapshot({item("c", c, true), item("b", b), item("a", a)}));
    // Oldest first; the newest that is not silent vibrates.
    QCOMPARE(m_lipstick->titles(), (QStringList{a, b, c}));
    QCOMPARE(m_lipstick->vibrating(), 1);
    QVERIFY(m_lipstick->entries.at(1).hints.contains(
        QStringLiteral("x-nemo-feedback")));

    // The same again changes nothing.
    m_lipstick->calls.clear();
    QVERIFY(showSnapshot({item("c", c, true), item("b", b), item("a", a)}));
    QCOMPARE(m_lipstick->calls, QStringList{QStringLiteral("GetNotifications")});

    // One changed, in place and without a vibration, and one gone.
    const uint bId = m_lipstick->entries.at(1).id;
    QVERIFY(showSnapshot(
        {item("c", c, true), item("b", QStringLiteral("B2"))}));
    QCOMPARE(m_lipstick->titles(), (QStringList{c, QStringLiteral("B2")}));
    QCOMPARE(m_lipstick->entries.at(1).id, bId);
    QCOMPARE(m_lipstick->vibrating(), 0);

    QVERIFY(showSnapshot({}));
    QVERIFY(m_lipstick->entries.isEmpty());
}

void TestSyncService::testDismissedStayAway()
{
    const QString a = QStringLiteral("A");
    QVERIFY(showSnapshot({item("a", a)}));
    m_lipstick->entries.clear();
    QVERIFY(showSnapshot({item("a", a)}));
    QVERIFY(m_lipstick->entries.isEmpty());
    // Something new in it brings it back, quietly.
    QVERIFY(showSnapshot({item("a", QStringLiteral("A2"))}));
    QCOMPARE(m_lipstick->entries.size(), 1);
    QCOMPARE(m_lipstick->vibrating(), 0);
}

void TestSyncService::testDismissedWhileReplaced()
{
    QVERIFY(showSnapshot({item("a", QStringLiteral("A"))}));
    m_lipstick->dismissing = m_lipstick->entries.first().id;
    QVERIFY(showSnapshot({item("a", QStringLiteral("A2"))}));
    QCOMPARE(m_lipstick->titles(), QStringList{QStringLiteral("A2")});
}

void TestSyncService::testNotificationsWaitForTheSession()
{
    const QJsonArray items{item("a", QStringLiteral("A"))};
    // No session bus yet, and lipstick comes up later still.
    m_sink.reset(new NotificationSink(QDBusConnection(QStringLiteral("none")),
                                      m_dir->filePath("seen.json")));
    m_lipstick->absent = true;
    QTimer::singleShot(300, this, [this] { m_lipstick->absent = false; });
    QVERIFY(showSnapshot(items));
    QCOMPARE(m_lipstick->titles(), QStringList{QStringLiteral("A")});
}

void TestSyncService::testHungNotificationsGiveUp()
{
    m_sink->setPatience(300);
    m_lipstick->hung = QStringLiteral("Notify");
    QElapsedTimer waited;
    waited.start();
    QVERIFY(!showSnapshot({item("a", QStringLiteral("A"))}));
    QVERIFY(waited.elapsed() < 1500);
}

void TestSyncService::testWithoutASessionTheRestIsSynced()
{
    class AcceptingSink : public SnapshotSink
    {
    public:
        void replace(const QJsonArray &, Done done) override { done(true); }
    } calendar;
    m_lipstick->absent = true;
    m_sink->setPatience(0);
    start(QStringLiteral("scheduled"));
    m_service->link().setSink(QStringLiteral("calendar"), &calendar);
    QTRY_COMPARE(m_bluez->advertisements.size(), 1);
    const auto answer = [this](const char *message) {
        m_heard.remove("b003");
        say("b002", json(message));
        return QTest::qWaitFor([&] { return m_heard.contains("b003"); })
            ? m_heard.value("b003").last() : QJsonObject();
    };
    answer("{'type':'hello','v':1}");
    QCOMPARE(answer("{'type':'notifications','digest':'n','items':[]}")
                 .value(QStringLiteral("error")).toString(),
             QStringLiteral("store_failed"));
    QVERIFY(answer("{'type':'calendar','digest':'c','items':[]}")
                .value(QStringLiteral("ok")).toBool());
    say("a002", json("{'type':'request_data','category':'hr'}"));
    QTRY_COMPARE(m_heard.value("a003").size(), 1);
    // The phone sends what has no digest again.
    QCOMPARE(answer("{'type':'hello','v':1}")
                 .value(QStringLiteral("digests")).toObject(),
             (QJsonObject{{QStringLiteral("calendar"), QStringLiteral("c")}}));
}

void TestSyncService::testNotificationLimits()
{
    QJsonArray items;
    for (int i = 0; i < 60; ++i)
        items.append(item(QByteArray::number(i).constData(),
                          QString::fromUtf8("👍").repeated(300)));
    items.insert(1, item("0", QStringLiteral("same id")));
    items.insert(1, QStringLiteral("not an object"));
    QVERIFY(showSnapshot(items));
    QCOMPARE(m_lipstick->entries.size(), 50);
    QCOMPARE(m_lipstick->vibrating(), 1);
    QCOMPARE(m_lipstick->entries.last().title,
             QString::fromUtf8("👍").repeated(250));
}

void TestSyncService::testNotificationFailureIsReported()
{
    m_lipstick->refused = QStringLiteral("GetNotifications");
    QVERIFY(!showSnapshot({item("a", QStringLiteral("A"))}));
    m_lipstick->refused = QStringLiteral("Notify");
    QVERIFY(!showSnapshot({item("a", QStringLiteral("A"))}));
    m_lipstick->refused.clear();
    QVERIFY(showSnapshot({item("a", QStringLiteral("A"))}));
    QCOMPARE(m_lipstick->entries.size(), 1);
}

QTEST_GUILESS_MAIN(TestSyncService)
#include "tst_syncservice.moc"
