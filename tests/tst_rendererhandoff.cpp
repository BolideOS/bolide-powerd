#include "belugapanelstate.h"
#include "dbusinterface.h"
#include "displaycontroller.h"
#include "mcedisplayadapter.h"
#include "profilemanager.h"
#include "renderdisplaybackend.h"

#include <QDBusMessage>
#include <QDBusPendingReply>
#include <QDBusVirtualObject>
#include <QFile>
#include <QTemporaryDir>
#include <QtTest>

namespace {

const auto kRenderer = QStringLiteral("org.nemomobile.compositor");
const auto kLegacy = QStringLiteral("com.nokia.mce");

bool writeAttribute(const QString &path, const QByteArray &value)
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly | QIODevice::Truncate) &&
        file.write(value) == value.size();
}

class Fixture : public QDBusVirtualObject
{
public:
    QString introspect(const QString &) const override { return {}; }

    bool handleMessage(const QDBusMessage &message, const QDBusConnection &bus) override
    {
        if (message.interface() == QLatin1String("org.bolideos.Compositor.Power1") &&
            message.member() == QLatin1String("AcquireDisplayControl")) {
            ++grantRequests;
            if (!offersGrant)
                return bus.send(message.createErrorReply(QDBusError::UnknownMethod, "no grant API"));
            const bool grant = holder.isEmpty();
            if (grant)
                holder = message.service();
            return bus.send(message.createReply(QVariantList{grant}));
        }
        if (message.interface() != kRenderer ||
            message.member() != QLatin1String("setUpdatesEnabled"))
            return false;
        if (holder.isEmpty() || holder != message.service() ||
            message.signature() != QLatin1String("b"))
            return bus.send(message.createErrorReply(QDBusError::AccessDenied, "grant required"));
        ++updateRequests;
        if (updatePanel &&
            !writeAttribute(panelPath, message.arguments().first().toBool()
                ? "panel_power_on = 1\n" : "panel_power_on = 0\n"))
            return bus.send(message.createErrorReply(QDBusError::Failed, "readback unavailable"));
        if (holdReply) {
            heldRequest = message;
            return true;
        }
        return bus.send(message.createReply());
    }

    QString holder;
    QString panelPath;
    bool offersGrant = true;
    bool updatePanel = true;
    bool holdReply = false;
    int grantRequests = 0;
    int updateRequests = 0;
    QDBusMessage heldRequest;
};

} // namespace

class TestRendererHandoff : public QObject
{
    Q_OBJECT

private slots:
    void init();
    void cleanup();
    void defaultsAndPreflightFallback();
    void grantExcludesOtherControllerAndVerifiesReadback();
    void ownerLossDiscardsPendingCompletionWithoutFallback();
    void ambiguousUpdateFailsClosed();
    void legacyOwnerAppearanceRevokesNativeSelection();

private:
    std::unique_ptr<RendererDisplayBackend> native();
    QTemporaryDir m_dir;
    QDBusConnection m_server{QStringLiteral("renderer-handoff-fixture")};
    Fixture m_fixture;
};

void TestRendererHandoff::init()
{
    QVERIFY(m_dir.isValid());
    QDir graphics(m_dir.path());
    QVERIFY(graphics.mkpath(QStringLiteral("fb3")));
    const QString fb = graphics.filePath(QStringLiteral("fb3/"));
    QVERIFY(writeAttribute(fb + QStringLiteral("msm_fb_type"), "mipi dsi cmd panel\n"));
    m_fixture.panelPath = fb + QStringLiteral("show_blank_event");
    QVERIFY(writeAttribute(m_fixture.panelPath, "panel_power_on = 0\n"));
    m_server = QDBusConnection::connectToBus(
        QDBusConnection::SessionBus, QStringLiteral("renderer-handoff-fixture"));
    QVERIFY2(m_server.isConnected(), "Run this test in dbus-run-session");
    QVERIFY(m_server.registerVirtualObject(QStringLiteral("/"), &m_fixture));
    QVERIFY(m_server.registerService(kRenderer));
}

void TestRendererHandoff::cleanup()
{
    m_server.unregisterService(kRenderer);
    m_server.unregisterService(kLegacy);
    m_server.unregisterService(QLatin1String(POWERD_SERVICE));
    m_server.unregisterObject(QStringLiteral("/"));
    QDBusConnection::disconnectFromBus(m_server.name());
    m_server = QDBusConnection(QStringLiteral("renderer-handoff-fixture"));
    m_fixture.holder.clear();
    m_fixture.offersGrant = true;
    m_fixture.updatePanel = true;
    m_fixture.holdReply = false;
    m_fixture.grantRequests = 0;
    m_fixture.updateRequests = 0;
    m_fixture.heldRequest = {};
}

std::unique_ptr<RendererDisplayBackend> TestRendererHandoff::native()
{
    return std::make_unique<RendererDisplayBackend>(
        BelugaPanelState::discover(m_dir.path()), QDBusConnection::SessionBus);
}

void TestRendererHandoff::defaultsAndPreflightFallback()
{
    const auto legacyBus = QDBusConnection::sessionBus();
    auto defaults = selectDisplayBackend(nullptr, legacyBus);
    QVERIFY(qobject_cast<DBusMceDisplayAdapter *>(defaults.get()));
    QCOMPARE(m_fixture.grantRequests, 0);

    QVERIFY(writeAttribute(m_fixture.panelPath, "panel_power_on = 2\n"));
    auto unsupported = native();
    QVERIFY(unsupported->mayUseLegacy());
    QCOMPARE(unsupported->unavailableReason(), QStringLiteral("renderer-panel-readback-unavailable"));
    auto fallback = selectDisplayBackend(std::move(unsupported), legacyBus);
    QVERIFY(qobject_cast<DBusMceDisplayAdapter *>(fallback.get()));
    QCOMPARE(m_fixture.grantRequests, 0);
    QVERIFY(writeAttribute(m_fixture.panelPath, "panel_power_on = 0\n"));

    QVERIFY(m_server.registerService(kLegacy));
    auto mceActive = native();
    QTRY_VERIFY(mceActive->mayUseLegacy());
    QCOMPARE(mceActive->unavailableReason(), QStringLiteral("renderer-legacy-owner-present"));
    auto mceFallback = selectDisplayBackend(std::move(mceActive), legacyBus);
    QTRY_VERIFY(mceFallback->available());
    QCOMPARE(m_fixture.grantRequests, 0);
    QVERIFY(m_server.unregisterService(kLegacy));

    m_fixture.offersGrant = false;
    auto stockCompositor = native();
    QTRY_VERIFY(stockCompositor->mayUseLegacy());
    QCOMPARE(stockCompositor->unavailableReason(), QStringLiteral("renderer-grant-not-supported"));
    QVERIFY(qobject_cast<DBusMceDisplayAdapter *>(
        selectDisplayBackend(std::move(stockCompositor), legacyBus).get()));
    QCOMPARE(m_fixture.grantRequests, 1);
    QCOMPARE(m_fixture.updateRequests, 0);
}

void TestRendererHandoff::grantExcludesOtherControllerAndVerifiesReadback()
{
    auto renderer = native();
    QTRY_VERIFY(renderer->available());
    auto backend = selectDisplayBackend(std::move(renderer), QDBusConnection::sessionBus());
    auto competitor = native();
    QTRY_COMPARE(competitor->unavailableReason(), QStringLiteral("renderer-grant-denied"));
    QCOMPARE(competitor->requestDisplayState(QStringLiteral("on")), quint64(0));
    QVERIFY(!selectDisplayBackend(std::move(competitor), QDBusConnection::sessionBus())->available());
    QCOMPARE(m_fixture.updateRequests, 0);

    DisplayController controller(backend.get(), nullptr);
    ProfileManager profiles(m_dir.path());
    DBusInterface api(&profiles, nullptr, nullptr, nullptr, nullptr,
                      nullptr, nullptr, nullptr, &controller);
    QVERIFY(m_server.registerObject(QLatin1String(POWERD_PATH), &profiles,
                                    QDBusConnection::ExportAdaptors));
    QVERIFY(m_server.registerService(QLatin1String(POWERD_SERVICE)));
    auto callPowerd = [](const QString &method, const QVariantList &args = {}) {
        QDBusMessage request = QDBusMessage::createMethodCall(
            QLatin1String(POWERD_SERVICE), QLatin1String(POWERD_PATH),
            QLatin1String(POWERD_INTERFACE), method);
        request.setArguments(args);
        return QDBusPendingReply<QString>(QDBusConnection::sessionBus().asyncCall(request));
    };
    QSignalSpy operations(&controller, &DisplayController::operationFinished);
    controller.start();
    QTRY_COMPARE(controller.displayState(), QStringLiteral("off"));
    auto wake = callPowerd(QStringLiteral("RequestDisplayState"), {true});
    QTRY_VERIFY(wake.isFinished());
    QVERIFY2(!wake.isError(), qPrintable(wake.error().message()));
    QTRY_COMPARE(operations.size(), 1);
    auto result = operations.takeFirst().at(1).toJsonObject();
    QCOMPARE(result.value(QStringLiteral("outcome")).toString(), QStringLiteral("applied"));
    QCOMPARE(m_fixture.updateRequests, 1);
    auto state = callPowerd(QStringLiteral("GetDisplayState"));
    QTRY_VERIFY(state.isFinished());
    QVERIFY2(!state.isError(), qPrintable(state.error().message()));
    QVERIFY(QJsonDocument::fromJson(state.value().toUtf8())
                .object().value(QStringLiteral("display_on")).toBool());

    m_fixture.updatePanel = false;
    controller.requestDisplayState(false);
    QTRY_COMPARE(operations.size(), 1);
    result = operations.takeFirst().at(1).toJsonObject();
    QCOMPARE(result.value(QStringLiteral("error")).toString(),
             QStringLiteral("renderer-display-readback-mismatch"));
    QCOMPARE(result.value(QStringLiteral("outcome")).toString(), QStringLiteral("unknown"));
    QCOMPARE(controller.displayState(), QStringLiteral("on"));
    QCOMPARE(m_fixture.updateRequests, 2);

    m_fixture.updatePanel = true;
    controller.requestDisplayState(false);
    QTRY_COMPARE(operations.size(), 1);
    result = operations.takeFirst().at(1).toJsonObject();
    QCOMPARE(result.value(QStringLiteral("outcome")).toString(), QStringLiteral("applied"));
    QCOMPARE(controller.displayState(), QStringLiteral("off"));
    QCOMPARE(m_fixture.updateRequests, 3);

    controller.acquireInputLease(QStringLiteral(":1.1"), QStringLiteral("touch"), 3000);
    controller.setPolicy(QJsonObject{{QStringLiteral("aod_enabled"), true}});
    QTRY_COMPARE(operations.size(), 2);
    for (const auto &operation : operations)
        QCOMPARE(operation.at(1).toJsonObject().value(QStringLiteral("outcome")).toString(),
                 QStringLiteral("rejected"));
    QCOMPARE(m_fixture.updateRequests, 3);
}

void TestRendererHandoff::ownerLossDiscardsPendingCompletionWithoutFallback()
{
    auto backend = native();
    QTRY_VERIFY(backend->available());
    DisplayController controller(backend.get(), nullptr);
    QSignalSpy operations(&controller, &DisplayController::operationFinished);
    controller.start();
    QTRY_COMPARE(controller.displayState(), QStringLiteral("off"));
    m_fixture.holdReply = true;
    controller.requestDisplayState(true);
    QTRY_COMPARE(m_fixture.updateRequests, 1);
    QVERIFY(m_server.unregisterService(kRenderer));
    QTRY_COMPARE(operations.size(), 1);
    QCOMPARE(controller.displayState(), QStringLiteral("unknown"));
    QCOMPARE(backend->unavailableReason(), QStringLiteral("renderer-owner-lost"));
    QVERIFY(m_server.send(m_fixture.heldRequest.createReply()));
    QVERIFY(m_server.registerService(kRenderer));
    controller.requestDisplayState(true);
    QTRY_COMPARE(operations.size(), 2);
    QCOMPARE(m_fixture.updateRequests, 1);
    QVERIFY(!backend->mayUseLegacy());
    QVERIFY(!backend->available());
}

void TestRendererHandoff::ambiguousUpdateFailsClosed()
{
    auto backend = native();
    QTRY_VERIFY(backend->available());
    DisplayController controller(backend.get(), nullptr);
    QSignalSpy operations(&controller, &DisplayController::operationFinished);
    controller.start();
    QTRY_COMPARE(controller.displayState(), QStringLiteral("off"));
    m_fixture.holdReply = true; // State changed, but HWC acknowledgement was lost.
    controller.requestDisplayState(true);
    QTRY_COMPARE(operations.size(), 1);
    QCOMPARE(controller.displayState(), QStringLiteral("unknown"));
    QCOMPARE(backend->unavailableReason(), QStringLiteral("renderer-update-unverified"));
    QCOMPARE(m_fixture.updateRequests, 1);
    QVERIFY(!backend->mayUseLegacy());
}

void TestRendererHandoff::legacyOwnerAppearanceRevokesNativeSelection()
{
    auto backend = native();
    QTRY_VERIFY(backend->available());
    DisplayController controller(backend.get(), nullptr);
    QSignalSpy operations(&controller, &DisplayController::operationFinished);
    controller.start();
    QTRY_COMPARE(controller.displayState(), QStringLiteral("off"));

    QVERIFY(m_server.registerService(kLegacy));
    QTRY_COMPARE(controller.displayState(), QStringLiteral("unknown"));
    QVERIFY(!backend->mayUseLegacy());
    controller.requestDisplayState(true);
    QTRY_COMPARE(operations.size(), 1);
    QCOMPARE(operations.first().at(1).toJsonObject().value(QStringLiteral("error")).toString(),
             QStringLiteral("renderer-legacy-owner-present"));
    QCOMPARE(m_fixture.updateRequests, 0);
}

QTEST_GUILESS_MAIN(TestRendererHandoff)
#include "tst_rendererhandoff.moc"
