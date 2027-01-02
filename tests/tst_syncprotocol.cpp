// The parts of bolide-syncd that need neither Bluetooth nor D-Bus.

#include "contactsink.h"
#include "framer.h"
#include "linkchannel.h"
#include "microcorechannel.h"
#include "sessiontracker.h"
#include "syncstate.h"

#include <QFileInfo>
#include <QJsonDocument>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

namespace {

QJsonObject json(const char *text)
{
    return QJsonDocument::fromJson(QByteArray(text).replace('\'', '"'))
        .object();
}

class FakeSink : public SnapshotSink
{
public:
    void replace(const QJsonArray &items, Done done) override
    {
        stored.append(items);
        if (hold)
            held = done;
        else
            done(ok);
    }

    QList<QJsonArray> stored;
    bool ok = true;
    bool hold = false;
    Done held;
};

class FakeHealth : public HealthSource
{
public:
    void request(const QString &category, qint64 sinceMs,
                 Reply reply) override
    {
        requests.append({category, sinceMs});
        last = reply;
    }
    void acknowledge(const QJsonObject &message, Accepted) override
    {
        acks.append(message);
    }

    QList<QPair<QString, qint64>> requests;
    QList<QJsonObject> acks;
    Reply last;
};

// Collects what a channel sends.
struct Link {
    explicit Link(SyncState *state) : channel(state, QStringLiteral("beluga"))
    {
        channel.setSink(QStringLiteral("notifications"), &notifications);
        channel.setSink(QStringLiteral("calendar"), &calendar);
        QObject::connect(&channel, &LinkChannel::send,
                         [this](const QJsonObject &m) { sent.append(m); });
    }
    void greet()
    {
        channel.receive(json("{'type':'hello','v':1,'app':'t'}"));
        sent.clear();
    }

    LinkChannel channel;
    FakeSink notifications;
    FakeSink calendar;
    QList<QJsonObject> sent;
};

} // namespace

class TestSyncProtocol : public QObject
{
    Q_OBJECT

private slots:
    void init() { m_dir.reset(new QTemporaryDir); }

    void testFramesRoundTrip_data();
    void testFramesRoundTrip();
    void testFrameSize();
    void testAssemblerRecovers();
    void testAssemblerLimitsSize();

    void testStateSurvivesRestart();
    void testContactsArePrivateAndLimited();

    void testHelloReportsDigestsAndSetsClock();
    void testUnknownVersionEndsTheSync();
    void testNothingBeforeHello();
    void testSetIsStoredThenAcknowledged();
    void testEmptySet();
    void testPagesAreCollected();
    void testPagesOutOfOrder();
    void testPageZeroRestartsTheSet();
    void testFailedStoreForgetsTheDigest();
    void testCrashInAStoreIsRepaired();
    void testSetsAreLimited();
    void testOneMessageAtATime();
    void testDisconnectDuringStore();
    void testUnknownMessagesAreIgnored();

    void testMicrocoreRequestsAndAcks();
    void testMicrocoreUnknownCategory();
    void testMicrocoreOneRequestAtATime();
    void testMicrocoreWaitsForTheClock();
    void testMicrocoreSharesWithNobodyElse();
    void testMicrocoreInbox();
    void testMicrocoreLateAnswerAfterDisconnect();

    void testTrackerNobodyComes();
    void testTrackerEndsWhenAllExpectedAreDone();
    void testTrackerWaitsForTheOther();
    void testTrackerKeepsWaitingForABusyApp();
    void testTrackerBrokenOff();
    void testTrackerHardLimit();
    void testTrackerComingBackExtendsNothing_data();
    void testTrackerComingBackExtendsNothing();
    void testTrackerWaitsForAnAppThatWasCutOff();
    void testTrackerLetsANewAppIn();

private:
    QString file(const char *name) const
    {
        return m_dir->filePath(QLatin1String(name));
    }

    QScopedPointer<QTemporaryDir> m_dir;
};

void TestSyncProtocol::testFramesRoundTrip_data()
{
    QTest::addColumn<int>("length");
    QTest::addColumn<int>("frameBytes");
    QTest::newRow("single") << 3 << 20;
    // {"t":"..."} is eight bytes around the text.
    QTest::newRow("just fits") << 11 << 20;
    QTest::newRow("one over") << 12 << 20;
    QTest::newRow("whole frames") << 11 + 19 << 20;
    QTest::newRow("large") << 60000 << 512;
}

void TestSyncProtocol::testFramesRoundTrip()
{
    QFETCH(int, length);
    QFETCH(int, frameBytes);
    const QJsonObject message{
        {QStringLiteral("t"), QString(length, QLatin1Char('x'))}};
    const QList<QByteArray> frames = Framer::encode(message, frameBytes);
    FrameAssembler assembler;
    for (int i = 0; i < frames.size(); ++i) {
        QVERIFY(frames.at(i).size() <= frameBytes);
        const QJsonObject result = assembler.add(frames.at(i));
        QCOMPARE(result, i == frames.size() - 1 ? message : QJsonObject());
    }

    // Emoji and right-to-left text are cut anywhere and still come through.
    const QJsonObject text{
        {QStringLiteral("t"), QString::fromUtf8("שלום 👩‍👩‍👧 مرحبا")}};
    QJsonObject result;
    for (const QByteArray &frame : Framer::encode(text, 20))
        result = assembler.add(frame);
    QCOMPARE(result, text);
}

void TestSyncProtocol::testFrameSize()
{
    QCOMPARE(Framer::frameBytes(0), 20);
    QCOMPARE(Framer::frameBytes(23), 20);
    QCOMPARE(Framer::frameBytes(185), 182);
    QCOMPARE(Framer::frameBytes(517), 512);
}

void TestSyncProtocol::testAssemblerRecovers()
{
    FrameAssembler assembler;
    const QByteArray good = QByteArray(1, '\0') + "{\"a\":1}";
    QVERIFY(assembler.add(QByteArray()).isEmpty());
    // An end without a start, an unknown header, broken JSON.
    QVERIFY(assembler.add(QByteArray("\x03}")).isEmpty());
    QVERIFY(assembler.add(QByteArray("\x09{}")).isEmpty());
    QVERIFY(assembler.add(QByteArray(1, '\0') + "{\"a\":").isEmpty());
    QVERIFY(assembler.add(QByteArray(1, '\0') + "[1]").isEmpty());
    // A start in the middle of another message begins afresh.
    QVERIFY(assembler.add(QByteArray("\x01{\"b\":")).isEmpty());
    QVERIFY(assembler.add(QByteArray("\x01{\"a\":")).isEmpty());
    QCOMPARE(assembler.add(QByteArray("\x03" "1}")), json("{'a':1}"));
    // So does a whole message, and what is left of the old one is dropped.
    QVERIFY(assembler.add(QByteArray("\x01{\"b\":")).isEmpty());
    QCOMPARE(assembler.add(good), json("{'a':1}"));
    QVERIFY(assembler.add(QByteArray("\x03" "1}")).isEmpty());
}

void TestSyncProtocol::testAssemblerLimitsSize()
{
    FrameAssembler assembler;
    assembler.add(QByteArray("\x01{\"a\":\""));
    for (int i = 0; i < 130; ++i)
        QVERIFY(assembler.add('\x02' + QByteArray(511, 'x')).isEmpty());
    QVERIFY(assembler.add(QByteArray("\x03\"}")).isEmpty());
    QCOMPARE(assembler.add(QByteArray(1, '\0') + "{\"a\":1}"),
             json("{'a':1}"));
}

void TestSyncProtocol::testStateSurvivesRestart()
{
    {
        SyncState state(file("state.json"));
        QVERIFY(state.digests().isEmpty());
        QVERIFY(state.setDigest(QStringLiteral("calendar"),
                                QStringLiteral("aa")));
        state.addPhone(QStringLiteral("11:22"));
        state.addPhone(QStringLiteral("11:22"));
        QVERIFY(state.noteCompleted(QStringLiteral("link")));
        QVERIFY(!state.noteCompleted(QStringLiteral("link")));
    }
    SyncState state(file("state.json"));
    QCOMPARE(state.digests(), json("{'calendar':'aa'}"));
    QCOMPARE(state.channels(), QSet<QString>{QStringLiteral("link")});
    QCOMPARE(state.phones(), QStringList{QStringLiteral("11:22")});
    state.forgetPhone(QStringLiteral("11:22"));
    QVERIFY(state.channels().isEmpty());
    QVERIFY(SyncState(file("state.json")).phones().isEmpty());

    QFile broken(file("state.json"));
    QVERIFY(broken.open(QIODevice::WriteOnly));
    broken.write("{\"digests\":");
    broken.close();
    QVERIFY(SyncState(file("state.json")).digests().isEmpty());
}

void TestSyncProtocol::testContactsArePrivateAndLimited()
{
    ContactSink sink(file("contacts.json"));
    QJsonArray items;
    for (int i = 0; i < 2100; ++i)
        items.append(QJsonObject{
            {QStringLiteral("name"), QStringLiteral("N%1").arg(i)},
            {QStringLiteral("numbers"), QJsonArray{QStringLiteral("1")}}});
    bool ok = false;
    sink.replace(items, [&ok](bool result) { ok = result; });
    QVERIFY(ok);
    QCOMPARE(QFileInfo(file("contacts.json")).permissions() &
                 ~(QFile::ReadUser | QFile::WriteUser),
             QFile::ReadOwner | QFile::WriteOwner);
    QFile saved(file("contacts.json"));
    QVERIFY(saved.open(QIODevice::ReadOnly));
    QCOMPARE(QJsonDocument::fromJson(saved.readAll()).object()
                 .value(QStringLiteral("contacts")).toArray().size(), 2000);

    // A file that cannot be written is reported.
    ContactSink nowhere(QStringLiteral("/proc/none/contacts.json"));
    nowhere.replace({}, [&ok](bool result) { ok = result; });
    QVERIFY(!ok);
}

void TestSyncProtocol::testHelloReportsDigestsAndSetsClock()
{
    SyncState state(file("state.json"));
    state.setDigest(QStringLiteral("contacts"), QStringLiteral("cc"));
    Link link(&state);
    link.channel.setBattery(81);
    qint64 time = 0;
    QString zone;
    std::function<void()> clockSet;
    link.channel.setClock([&](qint64 ms, const QString &tz,
                              std::function<void()> done) {
        time = ms;
        zone = tz;
        clockSet = done;
    });
    QSignalSpy busy(&link.channel, &LinkChannel::clockBusy);
    link.channel.receive(json("{'type':'hello','v':1,'app':'SilentPulse',"
                              "'time_ms':1798797875307,'tz':'Europe/Rome',"
                              "'later':true}"));
    QCOMPARE(time, qint64(1798797875307));
    QCOMPARE(zone, QStringLiteral("Europe/Rome"));
    // The answer says that the clock is right.
    QVERIFY(link.sent.isEmpty());
    QCOMPARE(busy.takeFirst(), QVariantList{true});
    clockSet();
    QCOMPARE(busy.takeFirst(), QVariantList{false});
    QCOMPARE(link.sent, QList<QJsonObject>{json(
        "{'type':'hello_ack','v':1,'name':'beluga','battery':81,"
        "'digests':{'contacts':'cc'}}")});
}

void TestSyncProtocol::testUnknownVersionEndsTheSync()
{
    SyncState state(file("state.json"));
    Link link(&state);
    bool clockSet = false;
    link.channel.setClock([&](qint64, const QString &, std::function<void()>) {
        clockSet = true;
    });
    link.channel.receive(json("{'type':'hello','v':2,'time_ms':5}"));
    QVERIFY(!clockSet);
    QCOMPARE(link.sent, QList<QJsonObject>{json(
        "{'type':'ack','of':'hello','ok':false,"
        "'error':'unsupported_version'}")});
    link.channel.receive(
        json("{'type':'notifications','digest':'d','items':[]}"));
    QVERIFY(link.notifications.stored.isEmpty());
}

void TestSyncProtocol::testNothingBeforeHello()
{
    SyncState state(file("state.json"));
    Link link(&state);
    QSignalSpy completed(&link.channel, &LinkChannel::completed);
    link.channel.receive(
        json("{'type':'notifications','digest':'d','items':[]}"));
    link.channel.receive(json("{'type':'sync_complete'}"));
    QCOMPARE(link.sent.size(), 2);
    QCOMPARE(link.sent.first(), json(
        "{'type':'ack','of':'notifications','digest':'d','ok':false,"
        "'error':'hello_expected'}"));
    QCOMPARE(completed.count(), 0);
}

void TestSyncProtocol::testSetIsStoredThenAcknowledged()
{
    SyncState state(file("state.json"));
    Link link(&state);
    link.greet();
    QSignalSpy completed(&link.channel, &LinkChannel::completed);
    link.channel.receive(json(
        "{'type':'notifications','digest':'d1','items':[{'id':'a'}]}"));
    QCOMPARE(link.notifications.stored.size(), 1);
    QCOMPARE(state.digests(), json("{'notifications':'d1'}"));
    link.channel.receive(json("{'type':'sync_complete'}"));
    QCOMPARE(link.sent, (QList<QJsonObject>{
        json("{'type':'ack','of':'notifications','digest':'d1','ok':true}"),
        json("{'type':'ack','of':'sync_complete','ok':true}")}));
    QCOMPARE(completed.count(), 1);
}

void TestSyncProtocol::testEmptySet()
{
    SyncState state(file("state.json"));
    Link link(&state);
    link.greet();
    link.channel.receive(json("{'type':'calendar','digest':'e','page':0,"
                              "'pages':1,'items':[]}"));
    QCOMPARE(link.calendar.stored, QList<QJsonArray>{QJsonArray()});
    QVERIFY(link.sent.last().value(QStringLiteral("ok")).toBool());
}

void TestSyncProtocol::testPagesAreCollected()
{
    SyncState state(file("state.json"));
    Link link(&state);
    link.greet();
    link.channel.receive(json("{'type':'calendar','digest':'c','page':0,"
                              "'pages':2,'items':[{'id':'1'}]}"));
    // Another set in between does no harm.
    link.channel.receive(
        json("{'type':'notifications','digest':'n','items':[]}"));
    QVERIFY(link.calendar.stored.isEmpty());
    QCOMPARE(link.sent.size(), 1);
    link.channel.receive(json("{'type':'calendar','digest':'c','page':1,"
                              "'pages':2,'items':[{'id':'2'}]}"));
    QCOMPARE(link.calendar.stored.size(), 1);
    QCOMPARE(link.calendar.stored.first().size(), 2);
    QCOMPARE(link.sent.size(), 2);
}

void TestSyncProtocol::testPagesOutOfOrder()
{
    SyncState state(file("state.json"));
    Link link(&state);
    link.greet();
    link.channel.receive(json("{'type':'calendar','digest':'c','page':0,"
                              "'pages':4,'items':[]}"));
    link.channel.receive(json("{'type':'calendar','digest':'c','page':2,"
                              "'pages':4,'items':[]}"));
    link.channel.receive(json("{'type':'calendar','digest':'c','page':3,"
                              "'pages':4,'items':[]}"));
    QCOMPARE(link.sent, QList<QJsonObject>{json(
        "{'type':'ack','of':'calendar','digest':'c','ok':false,"
        "'error':'page_order'}")});
    QVERIFY(link.calendar.stored.isEmpty());
    // Too many pages, no items, no digest.
    for (const char *bad :
         {"{'type':'calendar','digest':'c','pages':1000000,'items':[]}",
          "{'type':'calendar','digest':'c'}",
          "{'type':'calendar','items':[]}"}) {
        link.sent.clear();
        link.channel.receive(json(bad));
        QCOMPARE(link.sent.size(), 1);
        QCOMPARE(link.sent.first().value(QStringLiteral("error")).toString(),
                 QStringLiteral("bad_message"));
    }
}

void TestSyncProtocol::testPageZeroRestartsTheSet()
{
    SyncState state(file("state.json"));
    Link link(&state);
    link.greet();
    link.channel.receive(json("{'type':'calendar','digest':'c','page':0,"
                              "'pages':2,'items':[{'id':'1'}]}"));
    link.channel.receive(json("{'type':'calendar','digest':'d','page':0,"
                              "'pages':1,'items':[{'id':'2'}]}"));
    QCOMPARE(link.calendar.stored,
             (QList<QJsonArray>{QJsonArray{json("{'id':'2'}")}}));
    QCOMPARE(state.digests(), json("{'calendar':'d'}"));
}

void TestSyncProtocol::testFailedStoreForgetsTheDigest()
{
    SyncState state(file("state.json"));
    state.setDigest(QStringLiteral("calendar"), QStringLiteral("old"));
    Link link(&state);
    link.greet();
    link.calendar.ok = false;
    link.channel.receive(
        json("{'type':'calendar','digest':'new','items':[]}"));
    QCOMPARE(link.sent, QList<QJsonObject>{json(
        "{'type':'ack','of':'calendar','digest':'new','ok':false,"
        "'error':'store_failed'}")});
    QVERIFY(SyncState(file("state.json")).digests().isEmpty());
}

void TestSyncProtocol::testCrashInAStoreIsRepaired()
{
    SyncState state(file("state.json"));
    state.setDigest(QStringLiteral("calendar"), QStringLiteral("old"));
    Link link(&state);
    link.greet();
    link.calendar.hold = true;
    link.channel.receive(
        json("{'type':'calendar','digest':'new','items':[]}"));
    // Half written. What starts after the crash asks for the set again.
    QVERIFY(SyncState(file("state.json")).digests().isEmpty());

    // Without a way to note that, nothing is changed at all.
    SyncState readOnly(QStringLiteral("/proc/none/state.json"));
    Link other(&readOnly);
    other.greet();
    other.channel.receive(
        json("{'type':'calendar','digest':'new','items':[]}"));
    QVERIFY(other.calendar.stored.isEmpty());
    QCOMPARE(other.sent.last().value(QStringLiteral("error")).toString(),
             QStringLiteral("store_failed"));
}

void TestSyncProtocol::testSetsAreLimited()
{
    SyncState state(file("state.json"));
    Link link(&state);
    link.greet();
    QJsonArray items;
    for (int i = 0; i < 2600; ++i)
        items.append(QJsonObject());
    QJsonObject page{{QStringLiteral("type"), QStringLiteral("calendar")},
                     {QStringLiteral("digest"), QStringLiteral("d")},
                     {QStringLiteral("pages"), 3},
                     {QStringLiteral("items"), items}};
    for (int i = 0; i < 3; ++i) {
        page[QStringLiteral("page")] = i;
        link.channel.receive(page);
    }
    QCOMPARE(link.sent.size(), 1);
    QCOMPARE(link.sent.first().value(QStringLiteral("error")).toString(),
             QStringLiteral("too_large"));
    QVERIFY(link.calendar.stored.isEmpty());
}

void TestSyncProtocol::testOneMessageAtATime()
{
    SyncState state(file("state.json"));
    Link link(&state);
    link.greet();
    QSignalSpy completed(&link.channel, &LinkChannel::completed);
    link.calendar.hold = true;
    link.channel.receive(json("{'type':'calendar','digest':'c','items':[]}"));
    link.channel.receive(json("{'type':'sync_complete'}"));
    QCOMPARE(link.sent, QList<QJsonObject>{json(
        "{'type':'ack','of':'sync_complete','ok':false,'error':'busy'}")});
    QCOMPARE(completed.count(), 0);
    link.calendar.held(true);
    QCOMPARE(link.sent.last(), json(
        "{'type':'ack','of':'calendar','digest':'c','ok':true}"));
    link.channel.receive(json("{'type':'sync_complete'}"));
    QCOMPARE(completed.count(), 1);
}

void TestSyncProtocol::testDisconnectDuringStore()
{
    SyncState state(file("state.json"));
    Link link(&state);
    link.greet();
    link.calendar.hold = true;
    link.channel.receive(json("{'type':'calendar','digest':'c','items':[]}"));
    link.channel.reset();
    link.calendar.held(true);
    // The old answer is not for a new connection, but the set is stored.
    QVERIFY(link.sent.isEmpty());
    link.channel.receive(json("{'type':'hello','v':1}"));
    QCOMPARE(link.sent.size(), 1);
    QCOMPARE(link.sent.first().value(QStringLiteral("digests")).toObject(),
             json("{'calendar':'c'}"));
}

void TestSyncProtocol::testUnknownMessagesAreIgnored()
{
    SyncState state(file("state.json"));
    Link link(&state);
    link.greet();
    link.channel.receive(json("{'type':'photos','items':[]}"));
    link.channel.receive(json("{'no_type':1}"));
    QVERIFY(link.sent.isEmpty());
}

void TestSyncProtocol::testMicrocoreRequestsAndAcks()
{
    FakeHealth health;
    MicrocoreChannel channel(&health, file("inbox"));
    QSignalSpy data(&channel, &MicrocoreChannel::sendData);
    QSignalSpy control(&channel, &MicrocoreChannel::sendControl);
    QSignalSpy completed(&channel, &MicrocoreChannel::completed);

    channel.receiveControl(json("{'type':'sync_start'}"));
    QCOMPARE(control.takeFirst().first().toJsonObject(),
             json("{'type':'sync_ready'}"));
    channel.receiveControl(json("{'type':'request_data','category':'hr',"
                                "'since':'1970-01-01T00:00:05Z'}"));
    QCOMPARE(health.requests.last(),
             qMakePair(QStringLiteral("hr"), qint64(5000)));
    health.last(json("{'type':'data_hr'}"));
    QCOMPARE(data.takeFirst().first().toJsonObject(),
             json("{'type':'data_hr'}"));
    channel.receiveControl(json("{'type':'request_data','category':'hr'}"));
    QCOMPARE(health.requests.last().second, qint64(0));

    channel.receiveControl(json("{'type':'ack','category':'hr'}"));
    QCOMPARE(health.acks.size(), 1);
    channel.receiveControl(json("{'type':'sync_complete'}"));
    QCOMPARE(completed.count(), 1);

    channel.setBattery(55);
    const QJsonObject state =
        QJsonDocument::fromJson(channel.watchState()).object();
    QVERIFY(!state.contains(QStringLiteral("live")));
    channel.setLive(true);
    QVERIFY(QJsonDocument::fromJson(channel.watchState()).object()
                .value(QStringLiteral("live")).toBool());
    QCOMPARE(state.value(QStringLiteral("bat")).toInt(), 55);
}

void TestSyncProtocol::testMicrocoreUnknownCategory()
{
    FakeHealth health;
    MicrocoreChannel channel(&health, file("inbox"));
    QSignalSpy control(&channel, &MicrocoreChannel::sendControl);
    channel.receiveControl(json("{'type':'request_data','category':'x'}"));
    health.last({});
    QCOMPARE(control.takeFirst().first().toJsonObject(),
             json("{'type':'error','category':'x','reason':'unavailable'}"));
}

void TestSyncProtocol::testMicrocoreOneRequestAtATime()
{
    FakeHealth health;
    MicrocoreChannel channel(&health, file("inbox"));
    QSignalSpy data(&channel, &MicrocoreChannel::sendData);
    QSignalSpy control(&channel, &MicrocoreChannel::sendControl);
    channel.receiveControl(json("{'type':'request_data','category':'hr'}"));
    channel.receiveControl(json("{'type':'request_data','category':'steps'}"));
    QCOMPARE(health.requests.size(), 1);
    QCOMPARE(control.takeFirst().first().toJsonObject(),
             json("{'type':'error','category':'steps','reason':'busy'}"));
    health.last(json("{'type':'data_hr'}"));
    channel.receiveControl(json("{'type':'request_data','category':'steps'}"));
    QCOMPARE(health.requests.size(), 2);
    QCOMPARE(data.count(), 1);
}

void TestSyncProtocol::testMicrocoreWaitsForTheClock()
{
    FakeHealth health;
    MicrocoreChannel channel(&health, file("inbox"));
    channel.hold(true);
    channel.receiveControl(json("{'type':'request_data','category':'hr'}"));
    QVERIFY(health.requests.isEmpty());
    channel.hold(false);
    QCOMPARE(health.requests.size(), 1);
    health.last(json("{'type':'data_hr'}"));
    // Not for the next connection.
    channel.hold(true);
    channel.receiveControl(json("{'type':'request_data','category':'hr'}"));
    channel.reset();
    channel.hold(false);
    QCOMPARE(health.requests.size(), 1);
}

void TestSyncProtocol::testMicrocoreSharesWithNobodyElse()
{
    FakeHealth health;
    MicrocoreChannel channel(&health, file("inbox"));
    QSignalSpy data(&channel, &MicrocoreChannel::sendData);
    QSignalSpy control(&channel, &MicrocoreChannel::sendControl);
    channel.setPrivacy([] { return false; });
    channel.receiveControl(json("{'type':'request_data','category':'hr'}"));
    health.last(json("{'type':'data_hr'}"));
    QCOMPARE(data.count(), 0);
    QCOMPARE(control.count(), 1);
}

void TestSyncProtocol::testMicrocoreInbox()
{
    FakeHealth health;
    MicrocoreChannel channel(&health, file("inbox"));
    QSignalSpy data(&channel, &MicrocoreChannel::sendData);
    QSignalSpy control(&channel, &MicrocoreChannel::sendControl);
    channel.receiveControl(json("{'type':'push_weather','t':1}"));
    channel.receiveControl(json("{'type':'push_profile','t':2}"));
    channel.receiveData(json("{'type':'push_workouts','t':3}"));
    QCOMPARE(control.count(), 2);
    QCOMPARE(control.first().first().toJsonObject()
                 .value(QStringLiteral("of")).toString(),
             QStringLiteral("push_weather"));
    QCOMPARE(data.first().first().toJsonObject()
                 .value(QStringLiteral("type")).toString(),
             QStringLiteral("watch_ack"));
    for (const char *name : {"inbox/weather.json", "inbox/profile.json",
                             "inbox/workouts.json"})
        QVERIFY(QFile::exists(file(name)));
}

void TestSyncProtocol::testMicrocoreLateAnswerAfterDisconnect()
{
    FakeHealth health;
    MicrocoreChannel channel(&health, file("inbox"));
    QSignalSpy data(&channel, &MicrocoreChannel::sendData);
    channel.receiveControl(json("{'type':'request_data','category':'hr'}"));
    channel.reset();
    health.last(json("{'type':'data_hr'}"));
    QCOMPARE(data.count(), 0);
}

namespace {

const SessionTracker::Timing kQuick{400, 120, 20, 3000};
const QString kLink = QStringLiteral("link");
const QString kMicrocore = QStringLiteral("microcore");

QString result(const QSignalSpy &finished)
{
    return finished.value(0).value(0).toString();
}

} // namespace

void TestSyncProtocol::testTrackerNobodyComes()
{
    SessionTracker tracker({kLink});
    tracker.setTiming(kQuick);
    QSignalSpy finished(&tracker, &SessionTracker::finished);
    tracker.start();
    QTest::qWait(200);
    QCOMPARE(finished.count(), 0);
    QTRY_COMPARE(result(finished), QStringLiteral("no_phone"));
}

void TestSyncProtocol::testTrackerEndsWhenAllExpectedAreDone()
{
    SessionTracker tracker({kLink, kMicrocore});
    tracker.setTiming({5000, 5000, 20, 9000});
    QSignalSpy finished(&tracker, &SessionTracker::finished);
    tracker.start();
    tracker.noteTraffic(kLink);
    tracker.noteCompleted(kLink);
    QTest::qWait(60);
    QCOMPARE(finished.count(), 0);
    tracker.noteTraffic(kMicrocore);
    tracker.noteCompleted(kMicrocore);
    QTRY_COMPARE_WITH_TIMEOUT(result(finished), QStringLiteral("synced"),
                              1000);
}

void TestSyncProtocol::testTrackerWaitsForTheOther()
{
    // Nothing expected, as in a first sync: the other gets its time.
    SessionTracker tracker({});
    tracker.setTiming({5000, 200, 20, 9000});
    QSignalSpy finished(&tracker, &SessionTracker::finished);
    tracker.start();
    tracker.noteTraffic(kLink);
    tracker.noteCompleted(kLink);
    QTest::qWait(80);
    QCOMPARE(finished.count(), 0);
    QTRY_COMPARE_WITH_TIMEOUT(result(finished), QStringLiteral("synced"),
                              1000);
}

void TestSyncProtocol::testTrackerComingBackExtendsNothing_data()
{
    QTest::addColumn<bool>("bothDone");
    QTest::addColumn<bool>("otherStalls");
    QTest::addColumn<int>("atLeastMs");
    QTest::newRow("both are done") << true << false << 100;
    // The phone could be bringing it each time.
    QTest::newRow("the other never came") << false << false << 800;
    QTest::newRow("the other went quiet") << false << true << 800;
}

void TestSyncProtocol::testTrackerComingBackExtendsNothing()
{
    QFETCH(bool, bothDone);
    QFETCH(bool, otherStalls);
    QFETCH(int, atLeastMs);
    SessionTracker tracker({kLink, kMicrocore});
    tracker.setTiming({600, 300, 100, 9000, 800});
    QSignalSpy finished(&tracker, &SessionTracker::finished);
    tracker.start();
    tracker.noteTraffic(kMicrocore);
    tracker.noteCompleted(kMicrocore);
    if (bothDone || otherStalls)
        tracker.noteTraffic(kLink);
    if (bothDone)
        tracker.noteCompleted(kLink);
    QElapsedTimer taken;
    taken.start();
    QTimer again;
    connect(&again, &QTimer::timeout, &tracker, [&] {
        if (!otherStalls)
            tracker.noteDisconnection();
        tracker.noteConnection();
        tracker.noteTraffic(kMicrocore);
    });
    again.start(20);
    QVERIFY(finished.wait(2000));
    // Qt's timers may be 5% early.
    QVERIFY(taken.elapsed() >= atLeastMs * 9 / 10);
    QVERIFY(taken.elapsed() < atLeastMs + 150);
    QCOMPARE(finished.first().first().toString(),
             otherStalls ? QStringLiteral("incomplete")
                         : QStringLiteral("synced"));
}

// As on the watch, 50 times as fast: SilentPulse was done at 0 s, the link dropped
// at 10.5 s and was back at 18 s, and 20 s was the end of it.
void TestSyncProtocol::testTrackerWaitsForAnAppThatWasCutOff()
{
    SessionTracker tracker({kLink, kMicrocore});
    tracker.setTiming({2400, 400, 60, 12000, 2400});
    QSignalSpy finished(&tracker, &SessionTracker::finished);
    tracker.start();
    tracker.noteConnection();
    tracker.noteTraffic(kMicrocore);
    tracker.noteTraffic(kLink);
    tracker.noteCompleted(kLink);
    QTest::qWait(210);
    tracker.noteDisconnection();
    QTest::qWait(150);
    tracker.noteConnection();
    // Subscribing is not seen.
    QTest::qWait(200);
    QCOMPARE(finished.count(), 0);
    tracker.noteTraffic(kMicrocore);
    QTest::qWait(500);
    QCOMPARE(finished.count(), 0);
    tracker.noteCompleted(kMicrocore);
    // Now nobody is missing.
    tracker.noteDisconnection();
    tracker.noteConnection();
    QVERIFY(finished.wait(200));
    QCOMPARE(finished.first().first().toString(), QStringLiteral("synced"));
}

// Only one app is known, and the other one has just been set up.
void TestSyncProtocol::testTrackerLetsANewAppIn()
{
    SessionTracker tracker({kLink});
    tracker.setTiming({5000, 5000, 50, 9000});
    QSignalSpy finished(&tracker, &SessionTracker::finished);
    tracker.start();
    tracker.noteTraffic(kLink);
    tracker.noteCompleted(kLink);
    tracker.noteTraffic(kMicrocore);
    QTest::qWait(150);
    QCOMPARE(finished.count(), 0);
    tracker.noteCompleted(kMicrocore);
    QVERIFY(finished.wait(1000));
    QCOMPARE(finished.first().first().toString(), QStringLiteral("synced"));
}

void TestSyncProtocol::testTrackerKeepsWaitingForABusyApp()
{
    SessionTracker tracker({kLink});
    tracker.setTiming({5000, 40, 20, 9000});
    QSignalSpy finished(&tracker, &SessionTracker::finished);
    tracker.start();
    tracker.noteTraffic(kMicrocore);
    tracker.noteTraffic(kLink);
    tracker.noteCompleted(kLink);
    QTest::qWait(150);
    QCOMPARE(finished.count(), 0);
    // Until it is gone. One of two is not a whole sync.
    tracker.noteDisconnection();
    QTRY_COMPARE_WITH_TIMEOUT(result(finished), QStringLiteral("incomplete"),
                              1000);
}

void TestSyncProtocol::testTrackerBrokenOff()
{
    SessionTracker tracker({kLink});
    tracker.setTiming(kQuick);
    QSignalSpy finished(&tracker, &SessionTracker::finished);
    tracker.start();
    tracker.noteConnection();
    tracker.noteTraffic(kLink);
    tracker.noteDisconnection();
    QTRY_COMPARE(result(finished), QStringLiteral("incomplete"));
}

void TestSyncProtocol::testTrackerHardLimit()
{
    SessionTracker tracker({kLink});
    tracker.setTiming({200, 200, 20, 400});
    QSignalSpy finished(&tracker, &SessionTracker::finished);
    tracker.start();
    QElapsedTimer clock;
    clock.start();
    while (finished.isEmpty() && clock.elapsed() < 2000) {
        tracker.noteTraffic(kLink);
        QTest::qWait(20);
    }
    QVERIFY(clock.elapsed() >= 380 && clock.elapsed() < 1500);
    QCOMPARE(result(finished), QStringLiteral("incomplete"));
}

QTEST_GUILESS_MAIN(TestSyncProtocol)
#include "tst_syncprotocol.moc"
