#include "sensorfwbackend.h"

#include <QDBusConnection>
#include <QDBusError>
#include <QDBusMessage>
#include <QDBusArgument>
#include <QDBusPendingCallWatcher>
#include <QDBusReply>
#include <QDBusVirtualObject>
#include <QElapsedTimer>
#include <QDir>
#include <QLocalServer>
#include <QLocalSocket>
#include <QList>
#include <QTemporaryDir>
#include <QThread>
#include <QtTest>

#include <atomic>
#include <cstring>

namespace {

const auto kService = QStringLiteral("com.nokia.SensorService");
const auto kPath = QStringLiteral("/SensorManager");
const auto kInterface = QStringLiteral("local.SensorManager");

class HeldSensorManager final : public QDBusVirtualObject
{
public:
    QString introspect(const QString &) const override
    {
        ++introspectionRequests;
        return QString();
    }

    bool handleMessage(
        const QDBusMessage &message,
        const QDBusConnection &connection) override
    {
        if (message.path() != kPath ||
            message.interface() != kInterface ||
            message.member() !=
                QLatin1String("availableSensorPlugins")) {
            return false;
        }
        HeldRequest held;
        held.message = message;
        held.connectionName = connection.name();
        heldRequests.append(held);
        ++discoveryRequests;
        return true;
    }

    bool replyWith(const QStringList &plugins)
    {
        if (heldRequests.isEmpty())
            return false;
        const HeldRequest held = heldRequests.takeFirst();
        return QDBusConnection(held.connectionName).send(
            held.message.createReply(
                QVariantList{QVariant::fromValue(plugins)}));
    }

    mutable int introspectionRequests = 0;
    int discoveryRequests = 0;

private:
    struct HeldRequest {
        QDBusMessage message;
        QString connectionName;
    };

    QList<HeldRequest> heldRequests;
};

class LocalSensorPeer final : public QThread
{
public:
    enum class Mode {
        Accept,
        CloseWithoutTag
    };

    LocalSensorPeer(const QString &path, Mode mode = Mode::Accept)
        : m_path(path)
        , m_mode(mode)
    {
    }

    ~LocalSensorPeer() override
    {
        requestInterruption();
        m_dropConnection.store(true);
        if (isRunning())
            wait(2000);
    }

    bool ready() const { return m_ready.load(); }
    bool listenFailed() const { return m_listenFailed.load(); }
    int connectionCount() const { return m_connectionCount.load(); }
    bool attached() const { return m_attached.load(); }
    int attachedSessionId() const { return m_sessionId.load(); }
    void dropConnection() { m_dropConnection.store(true); }
    void sendReport() { m_sendReport.store(true); }

protected:
    void run() override
    {
        QLocalServer server;
        if (!server.listen(m_path)) {
            m_listenFailed.store(true);
            m_ready.store(true);
            return;
        }
        m_ready.store(true);
        while (!isInterruptionRequested()) {
            if (!server.waitForNewConnection(50))
                continue;
            QLocalSocket *client = server.nextPendingConnection();
            if (!client)
                continue;
            ++m_connectionCount;
            m_attached.store(false);
            m_sessionId.store(-1);
            if (m_mode == Mode::CloseWithoutTag) {
                QThread::msleep(25);
                client->disconnectFromServer();
                delete client;
                continue;
            }
            client->write("\n", 1);
            client->flush();
            client->waitForBytesWritten(500);

            char bytes[sizeof(int)];
            qint64 received = 0;
            while (received < static_cast<qint64>(sizeof bytes) &&
                   !isInterruptionRequested() &&
                   client->state() == QLocalSocket::ConnectedState) {
                const qint64 amount = client->read(
                    bytes + received,
                    static_cast<qint64>(sizeof bytes) - received);
                if (amount > 0) {
                    received += amount;
                } else if (!client->waitForReadyRead(50)) {
                    continue;
                }
            }
            if (received == static_cast<qint64>(sizeof bytes)) {
                int sessionId = -1;
                std::memcpy(&sessionId, bytes, sizeof sessionId);
                m_sessionId.store(sessionId);
                m_attached.store(true);
            }
            while (!isInterruptionRequested() &&
                   !m_dropConnection.load() &&
                   client->state() == QLocalSocket::ConnectedState) {
                while (client->bytesAvailable() > 0)
                    client->readAll();
                if (m_sendReport.exchange(false)) {
                    client->write(QByteArray(20, '\1'));
                    client->flush();
                }
                client->waitForReadyRead(50);
            }
            m_dropConnection.store(false);
            m_attached.store(false);
            client->disconnectFromServer();
            if (client->state() != QLocalSocket::UnconnectedState)
                client->waitForDisconnected(100);
            delete client;
        }
        server.close();
    }

private:
    QString m_path;
    Mode m_mode;
    std::atomic<bool> m_ready{false};
    std::atomic<bool> m_listenFailed{false};
    std::atomic<bool> m_dropConnection{false};
    std::atomic<bool> m_sendReport{false};
    std::atomic<bool> m_attached{false};
    std::atomic<int> m_connectionCount{0};
    std::atomic<int> m_sessionId{-1};
};

struct AutoSensorManagerState {
    std::atomic<int> sessionRequests{0};
    std::atomic<int> sessionReleases{0};
    std::atomic<int> startRequests{0};
    std::atomic<int> startBeforeAttachment{0};
    std::atomic<int> lastReleasedSessionId{-1};
    std::atomic<bool> releaseSucceeds{true};
    std::atomic<bool> standbyOverride{false};
};

class AutoSensorManager final : public QDBusVirtualObject
{
public:
    AutoSensorManager(
        LocalSensorPeer *peer, AutoSensorManagerState *state)
        : m_peer(peer)
        , m_state(state)
    {
    }

    QString introspect(const QString &) const override
    {
        return QString();
    }

    bool handleMessage(
        const QDBusMessage &message,
        const QDBusConnection &connection) override
    {
        if (message.path() == kPath &&
            message.interface() == kInterface) {
            if (message.member() ==
                    QLatin1String("availableSensorPlugins")) {
                return connection.send(message.createReply(
                    QVariantList{
                        QVariant::fromValue(
                            QStringList{
                                QStringLiteral(
                                    "stepcountersensor")})}));
            }
            if (message.member() == QLatin1String("loadPlugin"))
                return connection.send(
                    message.createReply(
                        QVariantList{QVariant::fromValue(true)}));
            if (message.member() == QLatin1String("requestSensor")) {
                const int sessionId = ++m_nextSessionId;
                ++m_state->sessionRequests;
                return connection.send(message.createReply(
                    QVariantList{
                        QVariant::fromValue(sessionId)}));
            }
            if (message.member() == QLatin1String("releaseSensor")) {
                ++m_state->sessionReleases;
                m_state->lastReleasedSessionId.store(
                    message.arguments().value(1).toInt());
                return connection.send(
                    message.createReply(
                        QVariantList{
                            QVariant::fromValue(
                                m_state->releaseSucceeds.load())}));
            }
            return false;
        }
        const bool stepCounter =
            message.path() ==
                QLatin1String("/SensorManager/stepcountersensor") &&
            message.interface() == QLatin1String("local.StepCounterSensor");
        const bool wrist =
            message.path() ==
                QLatin1String("/SensorManager/wristgesturesensor") &&
            message.interface() == QLatin1String("local.WristGestureSensor");
        if (!stepCounter && !wrist)
            return false;
        if (message.member() == QLatin1String("emitStepCounter")) {
            const qulonglong timestamp =
                message.arguments().value(0).toULongLong();
            const quint32 value =
                message.arguments().value(1).toUInt();
            QDBusMessage signal = QDBusMessage::createSignal(
                message.path(), message.interface(),
                QStringLiteral("StepCounterChanged"));
            QDBusArgument step;
            step.beginStructure();
            step << timestamp << value;
            step.endStructure();
            signal << QVariant::fromValue(step);
            return connection.send(message.createReply(
                       QVariantList{QVariant::fromValue(
                           connection.send(signal))}));
        }
        if (message.member() == QLatin1String("start")) {
            const int sessionId =
                message.arguments().value(0).toInt();
            ++m_state->startRequests;
            QElapsedTimer attachedWait;
            attachedWait.start();
            while (m_peer && !m_peer->attached() &&
                   attachedWait.elapsed() < 100)
                QThread::msleep(1);
            const bool attached =
                m_peer && m_peer->attached() &&
                m_peer->attachedSessionId() == sessionId;
            if (!attached) {
                ++m_state->startBeforeAttachment;
                return connection.send(message.createErrorReply(
                    QDBusError::Failed,
                    QStringLiteral(
                        "start arrived before data socket")));
            }
            return connection.send(message.createReply());
        }
        if (message.member() ==
                QLatin1String("setStandbyOverride")) {
            m_state->standbyOverride.store(
                message.arguments().value(1).toBool());
            return connection.send(
                message.createReply(
                    QVariantList{QVariant::fromValue(true)}));
        }
        if (message.member() == QLatin1String("setInterval") ||
            message.member() == QLatin1String("stop")) {
            return connection.send(message.createReply());
        }
        return false;
    }

private:
    LocalSensorPeer *m_peer;
    AutoSensorManagerState *m_state;
    int m_nextSessionId = 40;
};

class ThreadedSensorService final : public QThread
{
public:
    // The virtual D-Bus owner and LocalSensorPeer stay in this process on
    // separate threads, matching SensorFW's D-Bus-owner/socket SO_PEERCRED gate.
    ThreadedSensorService(
        const QString &connectionName, LocalSensorPeer *peer)
        : m_connectionName(connectionName)
        , m_peer(peer)
    {
    }

    ~ThreadedSensorService() override
    {
        m_stopRequested.store(true);
        if (isRunning()) {
            quit();
            wait(2000);
        }
    }

    bool ready() const { return m_ready.load(); }
    bool failed() const { return m_failed.load(); }
    int sessionRequests() const
    {
        return m_state.sessionRequests.load();
    }
    int sessionReleases() const
    {
        return m_state.sessionReleases.load();
    }
    bool standbyOverride() const { return m_state.standbyOverride.load(); }
    int startRequests() const
    {
        return m_state.startRequests.load();
    }
    int startBeforeAttachment() const
    {
        return m_state.startBeforeAttachment.load();
    }
    int lastReleasedSessionId() const
    {
        return m_state.lastReleasedSessionId.load();
    }
    void setReleaseSucceeds(bool succeeds)
    {
        m_state.releaseSucceeds.store(succeeds);
    }

protected:
    void run() override
    {
        AutoSensorManager fixture(m_peer, &m_state);
        QDBusConnection connection =
            QDBusConnection::connectToBus(
                QDBusConnection::SessionBus, m_connectionName);
        if (!connection.isConnected() ||
            !connection.registerVirtualObject(
                kPath, &fixture) ||
            !connection.registerVirtualObject(
                QStringLiteral(
                    "/SensorManager/stepcountersensor"),
                &fixture) ||
            !connection.registerVirtualObject(
                QStringLiteral(
                    "/SensorManager/wristgesturesensor"),
                &fixture) ||
            !connection.registerService(kService)) {
            m_failed.store(true);
            m_ready.store(true);
            QDBusConnection::disconnectFromBus(m_connectionName);
            return;
        }

        m_ready.store(true);
        if (!m_stopRequested.load())
            exec();
        connection.unregisterService(kService);
        connection.unregisterObject(
            QStringLiteral(
                "/SensorManager/stepcountersensor"));
        connection.unregisterObject(
            QStringLiteral(
                "/SensorManager/wristgesturesensor"));
        connection.unregisterObject(kPath);
        QDBusConnection::disconnectFromBus(m_connectionName);
    }

private:
    QString m_connectionName;
    LocalSensorPeer *m_peer;
    AutoSensorManagerState m_state;
    std::atomic<bool> m_ready{false};
    std::atomic<bool> m_failed{false};
    std::atomic<bool> m_stopRequested{false};
};

class ScopedSensorSocketRoot final
{
public:
    ScopedSensorSocketRoot()
        : m_hadPrevious(qEnvironmentVariableIsSet(
              "SENSORFW_SOCKET_PATH"))
        , m_previous(qgetenv("SENSORFW_SOCKET_PATH"))
    {
        QDir().mkpath(m_dir.filePath(QStringLiteral("run")));
        qputenv(
            "SENSORFW_SOCKET_PATH",
            m_dir.path().toLocal8Bit());
    }

    ~ScopedSensorSocketRoot()
    {
        if (m_hadPrevious)
            qputenv("SENSORFW_SOCKET_PATH", m_previous);
        else
            qunsetenv("SENSORFW_SOCKET_PATH");
    }

    QString socketPath() const
    {
        return m_dir.filePath(
            QStringLiteral("run/sensord.sock"));
    }

    bool isValid() const { return m_dir.isValid(); }

private:
    QTemporaryDir m_dir;
    bool m_hadPrevious;
    QByteArray m_previous;
};

class ScopedDbusConnection final
{
public:
    explicit ScopedDbusConnection(const QString &connectionName)
        : m_connectionName(connectionName)
        , m_connection(QDBusConnection::connectToBus(
              QDBusConnection::SessionBus, connectionName))
    {
    }

    ~ScopedDbusConnection()
    {
        if (m_serviceRegistered)
            m_connection.unregisterService(m_service);
        for (auto it = m_objectPaths.crbegin();
             it != m_objectPaths.crend(); ++it) {
            m_connection.unregisterObject(*it);
        }
        QDBusConnection::disconnectFromBus(m_connectionName);
    }

    bool isConnected() const { return m_connection.isConnected(); }
    QDBusConnection &connection() { return m_connection; }
    const QDBusConnection &connection() const { return m_connection; }

    bool registerVirtualObject(
        const QString &path, QDBusVirtualObject *object)
    {
        if (!m_connection.registerVirtualObject(path, object))
            return false;
        m_objectPaths.append(path);
        return true;
    }

    bool unregisterObject(const QString &path)
    {
        m_connection.unregisterObject(path);
        m_objectPaths.removeOne(path);
        return true;
    }

    bool registerService(const QString &service)
    {
        if (!m_connection.registerService(service))
            return false;
        m_service = service;
        m_serviceRegistered = true;
        return true;
    }

    bool unregisterService(const QString &service)
    {
        if (!m_connection.unregisterService(service))
            return false;
        if (m_service == service)
            m_serviceRegistered = false;
        return true;
    }

private:
    QString m_connectionName;
    QDBusConnection m_connection;
    QString m_service;
    QStringList m_objectPaths;
    bool m_serviceRegistered = false;
};

} // namespace

class TestSensorFwDbus : public QObject
{
    Q_OBJECT

private slots:
    void nonresponsiveOwnerIsBoundedWithoutIntrospection();
    void replacementOwnerRejectsLateDiscovery();
    void sensorDataSocketAttachesBeforeStartAndReattaches();
    void wristTiltReportsOncePerGesture();
    void stepCounterSignalUsesRegisteredDbusType();
    void unavailableSensorDataSocketReleasesWithoutStart();
    void truncatedSensorDataSocketReleasesWithoutStart();
    void releaseFalsePreventsSecondSession();
};

void TestSensorFwDbus::nonresponsiveOwnerIsBoundedWithoutIntrospection()
{
    HeldSensorManager fixture;
    ScopedDbusConnection owner(
        QStringLiteral("sensorfw-hanging-owner"));
    QVERIFY(owner.isConnected());
    QVERIFY(owner.registerVirtualObject(kPath, &fixture));
    QVERIFY(owner.registerService(kService));

    ScopedDbusConnection client(
        QStringLiteral("sensorfw-hanging-client"));
    QVERIFY(client.isConnected());
    QElapsedTimer elapsed;
    elapsed.start();
    SensorFwBackend backend(client.connection());
    QVERIFY2(elapsed.elapsed() < 1000,
             "SensorFW discovery blocked on remote introspection");
    QTRY_COMPARE_WITH_TIMEOUT(fixture.discoveryRequests, 1, 1000);
    QCOMPARE(fixture.introspectionRequests, 0);
    QTRY_COMPARE_WITH_TIMEOUT(
        backend.m_discoveryAttempts, 1, 3500);
    QVERIFY(!backend.isReady());
    QVERIFY(!backend.discoveryComplete());

}

void TestSensorFwDbus::replacementOwnerRejectsLateDiscovery()
{
    HeldSensorManager oldFixture;
    ScopedDbusConnection oldOwner(
        QStringLiteral("sensorfw-old-owner"));
    QVERIFY(oldOwner.isConnected());
    QVERIFY(oldOwner.registerVirtualObject(kPath, &oldFixture));
    QVERIFY(oldOwner.registerService(kService));

    ScopedDbusConnection client(
        QStringLiteral("sensorfw-replacement-client"));
    QVERIFY(client.isConnected());
    SensorFwBackend backend(client.connection());
    QTRY_COMPARE_WITH_TIMEOUT(oldFixture.discoveryRequests, 1, 1000);
    QCOMPARE(oldFixture.introspectionRequests, 0);

    HeldSensorManager newFixture;
    ScopedDbusConnection newOwner(
        QStringLiteral("sensorfw-new-owner"));
    QVERIFY(newOwner.isConnected());
    QVERIFY(newOwner.registerVirtualObject(kPath, &newFixture));

    ScopedDbusConnection *owners[] = {&oldOwner, &newOwner};
    HeldSensorManager *fixtures[] = {&oldFixture, &newFixture};
    int current = 0;
    for (int replacement = 0; replacement < 16; ++replacement) {
        const int next = 1 - current;
        const int expectedRequests = fixtures[next]->discoveryRequests + 1;
        QVERIFY(owners[current]->unregisterService(kService));
        QVERIFY(owners[next]->registerService(kService));
        QTRY_COMPARE_WITH_TIMEOUT(
            fixtures[next]->discoveryRequests, expectedRequests, 1000);
        QTRY_COMPARE_WITH_TIMEOUT(
            backend.findChildren<QDBusPendingCallWatcher *>().size(), 1, 1000);
        QVERIFY(fixtures[current]->replyWith(
            QStringList{QStringLiteral("hrmsensor")}));
        QTest::qWait(50);
        QVERIFY(!backend.isReady());
        current = next;
    }

    QVERIFY(fixtures[current]->replyWith(
        QStringList{QStringLiteral("stepcountersensor")}));
    QTRY_VERIFY_WITH_TIMEOUT(backend.isReady(), 1000);
    QSet<QString> available;
    for (const QString &sensor : backend.availableSensors())
        available.insert(sensor);
    QCOMPARE(available,
             QSet<QString>({QStringLiteral("step_count"),
                            QStringLiteral("heart_rate")}));
    QCOMPARE(oldFixture.introspectionRequests + newFixture.introspectionRequests, 0);
    QTRY_VERIFY_WITH_TIMEOUT(
        backend.findChildren<QDBusPendingCallWatcher *>().isEmpty(), 1000);

}

void TestSensorFwDbus::sensorDataSocketAttachesBeforeStartAndReattaches()
{
    ScopedSensorSocketRoot socketRoot;
    QVERIFY(socketRoot.isValid());
    LocalSensorPeer peer(socketRoot.socketPath());
    peer.start();
    QTRY_VERIFY_WITH_TIMEOUT(peer.ready(), 1000);
    QVERIFY(!peer.listenFailed());

    ThreadedSensorService service(
        QStringLiteral("sensorfw-data-owner"), &peer);
    service.start();
    QTRY_VERIFY_WITH_TIMEOUT(service.ready(), 1000);
    QVERIFY(!service.failed());

    ScopedDbusConnection client(
        QStringLiteral("sensorfw-data-client"));
    QVERIFY(client.isConnected());
    SensorFwBackend backend(client.connection());
    QTRY_VERIFY_WITH_TIMEOUT(backend.isReady(), 1000);

    QVERIFY(backend.setSensorInterval(
        QStringLiteral("step_count"), 300000));
    QTRY_COMPARE_WITH_TIMEOUT(service.startRequests(), 1, 1000);
    QTRY_VERIFY_WITH_TIMEOUT(peer.attached(), 1000);
    QCOMPARE(service.startBeforeAttachment(), 0);
    QCOMPARE(service.sessionRequests(), 1);
    QCOMPARE(backend.appliedIntervalMs(
                 QStringLiteral("step_count")), 300000);

    peer.dropConnection();
    QTRY_COMPARE_WITH_TIMEOUT(service.sessionRequests(), 2, 2000);
    QTRY_COMPARE_WITH_TIMEOUT(service.startRequests(), 2, 2000);
    QTRY_COMPARE_WITH_TIMEOUT(peer.connectionCount(), 2, 2000);
    QTRY_VERIFY_WITH_TIMEOUT(peer.attached(), 2000);
    QCOMPARE(service.startBeforeAttachment(), 0);
    QCOMPARE(service.sessionReleases(), 1);
    QCOMPARE(service.lastReleasedSessionId(), 41);
    QCOMPARE(backend.appliedIntervalMs(
                 QStringLiteral("step_count")), 300000);
    QVERIFY(!backend.m_socketAttachBlocked.contains(
        SensorFwBackend::sensorIdFor(
            QStringLiteral("step_count"))));

    QTest::qWait(100);
    QCOMPARE(service.sessionRequests(), 2);
    QCOMPARE(service.startRequests(), 2);

}

void TestSensorFwDbus::wristTiltReportsOncePerGesture()
{
    ScopedSensorSocketRoot socketRoot;
    QVERIFY(socketRoot.isValid());
    LocalSensorPeer peer(socketRoot.socketPath());
    peer.start();
    QTRY_VERIFY_WITH_TIMEOUT(peer.ready(), 1000);
    QVERIFY(!peer.listenFailed());

    ThreadedSensorService service(
        QStringLiteral("sensorfw-wrist-owner"), &peer);
    service.start();
    QTRY_VERIFY_WITH_TIMEOUT(service.ready(), 1000);
    QVERIFY(!service.failed());

    ScopedDbusConnection client(QStringLiteral("sensorfw-wrist-client"));
    QVERIFY(client.isConnected());
    SensorFwBackend backend(client.connection());
    QTRY_VERIFY_WITH_TIMEOUT(backend.isReady(), 1000);
    QSignalSpy tilted(&backend, &SensorController::wristTilted);

    QVERIFY(backend.setWristTilt(true));
    QTRY_COMPARE_WITH_TIMEOUT(service.startRequests(), 1, 1000);
    QTRY_VERIFY_WITH_TIMEOUT(peer.attached(), 1000);
    // Without the override the sensor would stop with the panel dark.
    QTRY_VERIFY_WITH_TIMEOUT(service.standbyOverride(), 1000);
    QTest::qWait(100);
    QCOMPARE(tilted.count(), 0);

    peer.sendReport();
    QTRY_COMPARE_WITH_TIMEOUT(tilted.count(), 1, 1000);
    // Asking again keeps the running session.
    QVERIFY(backend.setWristTilt(true));
    peer.sendReport();
    QTRY_COMPARE_WITH_TIMEOUT(tilted.count(), 2, 1000);
    QCOMPARE(service.sessionRequests(), 1);

    QVERIFY(backend.setWristTilt(false));
    QVERIFY(!backend.m_activeSensors
                 .value(QStringLiteral("wristgesturesensor")).running);
}

void TestSensorFwDbus::stepCounterSignalUsesRegisteredDbusType()
{
    ScopedSensorSocketRoot socketRoot;
    QVERIFY(socketRoot.isValid());
    LocalSensorPeer peer(socketRoot.socketPath());
    peer.start();
    QTRY_VERIFY_WITH_TIMEOUT(peer.ready(), 1000);
    QVERIFY(!peer.listenFailed());

    ThreadedSensorService service(
        QStringLiteral("sensorfw-step-signal-owner"), &peer);
    service.start();
    QTRY_VERIFY_WITH_TIMEOUT(service.ready(), 1000);
    QVERIFY(!service.failed());

    ScopedDbusConnection client(
        QStringLiteral("sensorfw-step-signal-client"));
    QVERIFY(client.isConnected());
    SensorFwBackend backend(client.connection());
    QTRY_VERIFY_WITH_TIMEOUT(backend.isReady(), 1000);
    QVERIFY(backend.setSensorInterval(
        QStringLiteral("step_count"), 300000));
    QTRY_VERIFY_WITH_TIMEOUT(peer.attached(), 1000);

    QList<SensorController::SensorReading> readings;
    connect(
        &backend, &SensorController::stepCountReadingAvailable,
        [&readings](const SensorController::SensorReading &reading) {
            readings.append(reading);
        });
    QDBusMessage request = QDBusMessage::createMethodCall(
        kService,
        QStringLiteral("/SensorManager/stepcountersensor"),
        QStringLiteral("local.StepCounterSensor"),
        QStringLiteral("emitStepCounter"));
    request << qulonglong(123456789) << quint32(42);
    const QDBusReply<bool> reply = client.connection().call(request);
    QVERIFY2(reply.isValid(), qPrintable(reply.error().message()));
    QVERIFY(reply.value());

    QTRY_VERIFY_WITH_TIMEOUT(!readings.isEmpty(), 1000);
    const SensorController::SensorReading reading = readings.first();
    QVERIFY(reading.valid);
    QVERIFY(reading.fresh);
    QCOMPARE(reading.value, 42.0);
    QVERIFY(reading.sourceTimestampMs > 0);
    QVERIFY(QDateTime::currentMSecsSinceEpoch() -
                reading.sourceTimestampMs < 1000);
    QCOMPARE(reading.timestampOrigin,
             QStringLiteral("sensorfw_signal_observation"));
}

void TestSensorFwDbus::unavailableSensorDataSocketReleasesWithoutStart()
{
    ScopedSensorSocketRoot socketRoot;
    QVERIFY(socketRoot.isValid());
    ThreadedSensorService service(
        QStringLiteral("sensorfw-no-data-owner"), nullptr);
    service.start();
    QTRY_VERIFY_WITH_TIMEOUT(service.ready(), 1000);
    QVERIFY(!service.failed());

    ScopedDbusConnection client(
        QStringLiteral("sensorfw-no-data-client"));
    QVERIFY(client.isConnected());
    SensorFwBackend backend(client.connection());
    QTRY_VERIFY_WITH_TIMEOUT(backend.isReady(), 1000);

    QVERIFY(!backend.setSensorInterval(
        QStringLiteral("step_count"), 300000));
    QCOMPARE(service.sessionRequests(), 1);
    QCOMPARE(service.sessionReleases(), 1);
    QCOMPARE(service.startRequests(), 0);
    QCOMPARE(backend.appliedIntervalMs(
                 QStringLiteral("step_count")), 0);
    const QString sensorId = SensorFwBackend::sensorIdFor(
        QStringLiteral("step_count"));
    QVERIFY(backend.m_socketAttachBlocked.contains(sensorId));
    QVERIFY(backend.m_activeSensors.constFind(sensorId) ==
            backend.m_activeSensors.constEnd());

    QVERIFY(!backend.setSensorInterval(
        QStringLiteral("step_count"), 300000));
    QCOMPARE(service.sessionRequests(), 1);
    QCOMPARE(service.sessionReleases(), 1);
    QCOMPARE(service.startRequests(), 0);

}

void TestSensorFwDbus::truncatedSensorDataSocketReleasesWithoutStart()
{
    ScopedSensorSocketRoot socketRoot;
    QVERIFY(socketRoot.isValid());
    LocalSensorPeer peer(
        socketRoot.socketPath(),
        LocalSensorPeer::Mode::CloseWithoutTag);
    peer.start();
    QTRY_VERIFY_WITH_TIMEOUT(peer.ready(), 1000);
    QVERIFY(!peer.listenFailed());

    ThreadedSensorService service(
        QStringLiteral("sensorfw-truncated-data-owner"), &peer);
    service.start();
    QTRY_VERIFY_WITH_TIMEOUT(service.ready(), 1000);
    QVERIFY(!service.failed());

    ScopedDbusConnection client(
        QStringLiteral("sensorfw-truncated-data-client"));
    QVERIFY(client.isConnected());
    SensorFwBackend backend(client.connection());
    QTRY_VERIFY_WITH_TIMEOUT(backend.isReady(), 1000);

    QVERIFY(!backend.setSensorInterval(
        QStringLiteral("step_count"), 300000));
    QCOMPARE(service.sessionRequests(), 1);
    QCOMPARE(service.sessionReleases(), 1);
    QCOMPARE(service.startRequests(), 0);
    QCOMPARE(service.startBeforeAttachment(), 0);
    QCOMPARE(backend.appliedIntervalMs(
                 QStringLiteral("step_count")), 0);

}

void TestSensorFwDbus::releaseFalsePreventsSecondSession()
{
    ScopedSensorSocketRoot socketRoot;
    QVERIFY(socketRoot.isValid());
    LocalSensorPeer peer(socketRoot.socketPath());
    peer.start();
    QTRY_VERIFY_WITH_TIMEOUT(peer.ready(), 1000);
    QVERIFY(!peer.listenFailed());

    ThreadedSensorService service(
        QStringLiteral("sensorfw-false-release-owner"), &peer);
    service.start();
    QTRY_VERIFY_WITH_TIMEOUT(service.ready(), 1000);
    QVERIFY(!service.failed());

    ScopedDbusConnection client(
        QStringLiteral("sensorfw-false-release-client"));
    QVERIFY(client.isConnected());
    SensorFwBackend backend(client.connection());
    QTRY_VERIFY_WITH_TIMEOUT(backend.isReady(), 1000);
    QVERIFY(backend.setSensorInterval(
        QStringLiteral("step_count"), 300000));
    QTRY_COMPARE_WITH_TIMEOUT(service.startRequests(), 1, 1000);

    service.setReleaseSucceeds(false);
    peer.dropConnection();
    QTRY_COMPARE_WITH_TIMEOUT(service.sessionReleases(), 1, 1000);
    QTest::qWait(250);
    QCOMPARE(service.sessionRequests(), 1);
    QCOMPARE(service.startRequests(), 1);

}

QTEST_MAIN(TestSensorFwDbus)

#include "tst_sensorfwdbus.moc"
