#include "belugapanelstate.h"
#include "dbusinterface.h"
#include "displaycontroller.h"
#include "mcedisplayadapter.h"
#include "monotonic.h"
#include "kernelwakelock.h"
#include "profilemanager.h"
#include "renderdisplaybackend.h"

#include <QDBusMessage>
#include <QDBusPendingReply>
#include <QDBusVirtualObject>
#include <QFile>
#include <QTemporaryDir>
#include <QTimer>
#include <QtTest>
#include <thread>

namespace {

const auto kRenderer = QStringLiteral("org.nemomobile.compositor");
const auto kLegacy = QStringLiteral("com.nokia.mce");

bool writeAttribute(const QString &path, const QByteArray &value)
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly | QIODevice::Truncate) &&
        file.write(value) == value.size();
}

QString readAttribute(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    return QString::fromLatin1(file.read(64)).trimmed();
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
            if (message.signature() != QLatin1String("b") ||
                message.arguments().size() != 1)
                return bus.send(message.createErrorReply(QDBusError::InvalidArgs, "trace flag required"));
            traceWake = message.arguments().first().toBool();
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
        const bool on = message.arguments().first().toBool();
        events.append(on ? QStringLiteral("renderer-on")
                         : QStringLiteral("renderer-off"));
        const QByteArray panelValue = on ? "panel_power_on = 1\n"
                                         : "panel_power_on = 2\n";
        // Real compositors blank the panel while handling the call, so the
        // acknowledgement follows the state change; panelWriteAtReply models
        // a slow call whose blank only lands when the reply is sent.
        if (updatePanel && !panelWriteAtReply &&
            !writeAttribute(panelPath, panelValue))
            return bus.send(message.createErrorReply(QDBusError::Failed, "readback unavailable"));
        if (dropUpdates > 0) {
            --dropUpdates;
            return true;
        }
        if (holdReply) {
            heldRequest = message;
            return true;
        }
        if (replyDelayMs > 0) {
            const QDBusConnection replyBus = bus;
            QTimer::singleShot(
                replyDelayMs, [this, replyBus, message, panelValue]() {
                    if (updatePanel && panelWriteAtReply)
                        writeAttribute(panelPath, panelValue);
                    replyBus.send(message.createReply());
                });
            return true;
        }
        if (updatePanel && panelWriteAtReply)
            writeAttribute(panelPath, panelValue);
        return bus.send(message.createReply());
    }

    QString holder;
    QString panelPath;
    bool offersGrant = true;
    bool updatePanel = true;
    bool panelWriteAtReply = false;
    bool holdReply = false;
    int dropUpdates = 0;
    int replyDelayMs = 0;
    bool traceWake = false;
    int grantRequests = 0;
    int updateRequests = 0;
    int panelControlRequests = 0;
    QString stateBeforePowerdown;
    QStringList events;
    QDBusMessage heldRequest;
};

} // namespace

class TestRendererHandoff : public QObject
{
    Q_OBJECT

private slots:
    void init();
    void cleanup();
    void nativeSelectionNeverFallsBack();
    void deferredStartUsesSharedPowerdConnection();
    void missingRendererWaitsForAppearance();
    void sameOwnerCompatibilityNamePreservesGrant();
    void grantExcludesOtherControllerAndVerifiesReadback();
    void nativeWakeTimingTracksAcknowledgementAndFirstReadback();
    void ownerLossReacquiresNewCompositor();
    void ambiguousUpdateFailsClosed();
    void lostUnblankAcknowledgementIsRetried();
    void unresponsiveCompositorRecoversWithoutRestart();
    void blankFaultIsNotAutoRecovered();
    void slowCompositorBlankAcknowledgementCompletes();
    void timedOutCompositorBlankUsesFramebufferRecovery();
    void legacyOwnerAppearanceRevokesNativeSelection();
    void missingPanelControlFailsStartup();
    void framebufferPowerdownCompletesRendererBlank();
    void nativePhysicalWakeProtectsRenderingAndReleasesOnBlank();
    void missingSuspendHoldRejectsWake();
    void failedSuspendReleaseFaultsAfterPowerdown();
    void panelFirstBlankDoesNotWaitForCompositor();
    void panelFirstBlankRetriesLostAcknowledgement();
    void panelFirstBlankWithDeadCompositorRecovers();
    void panelFirstBlankPanelFailureIsAFault();
    void unblankSupersedesPendingPanelFirstBlank();

private:
    std::unique_ptr<RendererDisplayBackend> native(
        bool traceWake = false, bool start = true, bool panelFirst = false);
    RendererDisplayBackend::PanelControl panelControl();
    QTemporaryDir m_dir;
    QDBusConnection m_server{QStringLiteral("renderer-handoff-fixture")};
    Fixture m_fixture;
};

void TestRendererHandoff::init()
{
    QVERIFY(m_dir.isValid());
    QDir graphics(m_dir.path());
    QVERIFY(graphics.mkpath(QStringLiteral("fb3")));
    QVERIFY(graphics.mkpath(QStringLiteral("wake")));
    QVERIFY(writeAttribute(m_dir.filePath(QStringLiteral("wake/wake_lock")), {}));
    QVERIFY(writeAttribute(m_dir.filePath(QStringLiteral("wake/wake_unlock")), {}));
    const QString fb = graphics.filePath(QStringLiteral("fb3/"));
    QVERIFY(writeAttribute(fb + QStringLiteral("msm_fb_type"), "mipi dsi cmd panel\n"));
    m_fixture.panelPath = fb + QStringLiteral("show_blank_event");
    QVERIFY(writeAttribute(m_fixture.panelPath, "panel_power_on = 0\n"));
    m_server = QDBusConnection::connectToBus(
        QDBusConnection::SessionBus, QStringLiteral("renderer-handoff-fixture"));
    QVERIFY2(m_server.isConnected(), "Run this test in dbus-run-session");
    QVERIFY(m_server.registerVirtualObject(QStringLiteral("/"), &m_fixture));
    QVERIFY(m_server.registerService(kRenderer));
    QVERIFY(QDBusConnection::sessionBus().registerService(
        QLatin1String(POWERD_SERVICE)));
}

void TestRendererHandoff::cleanup()
{
    QDBusConnection shared = QDBusConnection::sessionBus();
    shared.unregisterService(kLegacy);
    shared.unregisterObject(QLatin1String(POWERD_PATH));
    shared.unregisterService(QLatin1String(POWERD_SERVICE));
    m_server.unregisterService(kRenderer);
    m_server.unregisterService(kLegacy);
    m_server.unregisterObject(QStringLiteral("/"));
    QDBusConnection::disconnectFromBus(m_server.name());
    m_server = QDBusConnection(QStringLiteral("renderer-handoff-fixture"));
    m_fixture.holder.clear();
    m_fixture.offersGrant = true;
    m_fixture.updatePanel = true;
    m_fixture.panelWriteAtReply = false;
    m_fixture.holdReply = false;
    m_fixture.dropUpdates = 0;
    m_fixture.replyDelayMs = 0;
    m_fixture.traceWake = false;
    m_fixture.grantRequests = 0;
    m_fixture.updateRequests = 0;
    m_fixture.panelControlRequests = 0;
    m_fixture.stateBeforePowerdown.clear();
    m_fixture.events.clear();
    m_fixture.heldRequest = {};
}

std::unique_ptr<RendererDisplayBackend> TestRendererHandoff::native(
    bool traceWake, bool start, bool panelFirst)
{
    auto backend = std::make_unique<RendererDisplayBackend>(
        BelugaPanelState::discover(m_dir.path()),
        panelControl(), QDBusConnection::sessionBus(), traceWake,
        m_dir.filePath(QStringLiteral("wake")));
    backend->setPanelFirstOff(panelFirst);
    if (start)
        backend->start();
    return backend;
}

RendererDisplayBackend::PanelControl TestRendererHandoff::panelControl()
{
    return [this](bool on) {
        ++m_fixture.panelControlRequests;
        if (on) {
            m_fixture.events.append(QStringLiteral("framebuffer-unblank"));
        } else {
            m_fixture.stateBeforePowerdown =
                readAttribute(m_fixture.panelPath);
            m_fixture.events.append(QStringLiteral("framebuffer-powerdown"));
        }
        if (!m_fixture.updatePanel)
            return true;
        return writeAttribute(
            m_fixture.panelPath, on ? "panel_power_on = 1\n"
                                    : "panel_power_on = 0\n");
    };
}

void TestRendererHandoff::nativeSelectionNeverFallsBack()
{
    const auto legacyBus = QDBusConnection::sessionBus();
    auto defaults = selectDisplayBackend(nullptr, legacyBus);
    QVERIFY(qobject_cast<DBusMceDisplayAdapter *>(defaults.get()));
    QCOMPARE(m_fixture.grantRequests, 0);

    QVERIFY(writeAttribute(m_fixture.panelPath, "panel_power_on = 2\n"));
    auto unsupported = native();
    QCOMPARE(unsupported->unavailableReason(), QStringLiteral("renderer-panel-readback-unavailable"));
    auto selected = selectDisplayBackend(std::move(unsupported), legacyBus);
    QVERIFY(qobject_cast<RendererDisplayBackend *>(selected.get()));
    QCOMPARE(m_fixture.grantRequests, 0);
    QVERIFY(writeAttribute(m_fixture.panelPath, "panel_power_on = 0\n"));

    QVERIFY(m_server.registerService(kLegacy));
    auto mceActive = native();
    QTRY_COMPARE(mceActive->unavailableReason(),
                 QStringLiteral("renderer-legacy-owner-present"));
    QVERIFY(qobject_cast<RendererDisplayBackend *>(
        selectDisplayBackend(std::move(mceActive), legacyBus).get()));
    QCOMPARE(m_fixture.grantRequests, 0);
    QVERIFY(m_server.unregisterService(kLegacy));

    m_fixture.offersGrant = false;
    auto stockCompositor = native();
    QTRY_COMPARE(stockCompositor->unavailableReason(),
                 QStringLiteral("renderer-grant-not-supported"));
    QVERIFY(qobject_cast<RendererDisplayBackend *>(
        selectDisplayBackend(std::move(stockCompositor), legacyBus).get()));
    QCOMPARE(m_fixture.grantRequests, 1);
    QCOMPARE(m_fixture.updateRequests, 0);
}

void TestRendererHandoff::deferredStartUsesSharedPowerdConnection()
{
    QDBusConnection shared = QDBusConnection::sessionBus();
    QVERIFY(shared.unregisterService(QLatin1String(POWERD_SERVICE)));
    auto backend = native(false, false);
    QCOMPARE(backend->unavailableReason(),
             QStringLiteral("renderer-handoff-pending"));
    QCOMPARE(m_fixture.grantRequests, 0);

    QVERIFY(shared.registerService(QLatin1String(POWERD_SERVICE)));
    backend->start();
    QTRY_VERIFY(backend->available());
    QCOMPARE(m_fixture.grantRequests, 1);
    QCOMPARE(m_fixture.holder, shared.baseService());
}

void TestRendererHandoff::missingRendererWaitsForAppearance()
{
    QVERIFY(m_server.unregisterService(kRenderer));
    auto backend = native();
    QTRY_COMPARE(backend->unavailableReason(),
                 QStringLiteral("renderer-owner-missing"));
    QCOMPARE(m_fixture.grantRequests, 0);

    QVERIFY(m_server.registerService(kRenderer));
    QTRY_VERIFY(backend->available());
    QCOMPARE(m_fixture.grantRequests, 1);
}

void TestRendererHandoff::sameOwnerCompatibilityNamePreservesGrant()
{
    auto backend = native();
    QTRY_VERIFY(backend->available());
    QDBusConnection shared = QDBusConnection::sessionBus();
    QVERIFY(shared.registerService(kLegacy));

    QSignalSpy operations(backend.get(), &DisplayBackend::operationFinished);
    const quint64 request =
        backend->requestDisplayState(QStringLiteral("on"));
    QVERIFY(request != 0);
    QTRY_COMPARE(operations.size(), 1);
    QVERIFY(operations.first().at(1).toBool());
    QVERIFY(backend->available());
    QCOMPARE(m_fixture.updateRequests, 1);
}

void TestRendererHandoff::grantExcludesOtherControllerAndVerifiesReadback()
{
    auto renderer = native();
    QTRY_VERIFY(renderer->available());
    auto backend = selectDisplayBackend(std::move(renderer), QDBusConnection::sessionBus());
    const QString connectionName =
        QStringLiteral("renderer-handoff-competitor");
    QDBusConnection competitorBus = QDBusConnection::connectToBus(
        QDBusConnection::SessionBus, connectionName);
    QVERIFY(competitorBus.isConnected());
    auto competitor = std::make_unique<RendererDisplayBackend>(
        BelugaPanelState::discover(m_dir.path()), panelControl(),
        competitorBus);
    competitor->start();
    QTRY_COMPARE(competitor->unavailableReason(),
                 QStringLiteral("renderer-powerd-owner-unverified"));
    QCOMPARE(competitor->requestDisplayState(QStringLiteral("on")), quint64(0));
    competitor.reset();
    QDBusConnection::disconnectFromBus(connectionName);
    QCOMPARE(m_fixture.grantRequests, 1);
    QCOMPARE(m_fixture.updateRequests, 0);

    DisplayController controller(backend.get(), nullptr);
    ProfileManager profiles(m_dir.path());
    DBusInterface api(&profiles, nullptr, nullptr, nullptr, nullptr,
                      nullptr, nullptr, nullptr, &controller);
    QVERIFY(QDBusConnection::sessionBus().registerObject(
        QLatin1String(POWERD_PATH), &profiles,
        QDBusConnection::ExportAdaptors));
    QDBusConnection caller = QDBusConnection::connectToBus(
        QDBusConnection::SessionBus,
        QStringLiteral("renderer-handoff-api-client"));
    QVERIFY(caller.isConnected());
    auto callPowerd = [&caller](const QString &method,
                                const QVariantList &args = {}) {
        QDBusMessage request = QDBusMessage::createMethodCall(
            QLatin1String(POWERD_SERVICE), QLatin1String(POWERD_PATH),
            QLatin1String(POWERD_INTERFACE), method);
        request.setArguments(args);
        return QDBusPendingReply<QString>(caller.asyncCall(request));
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
    QVERIFY(!controller.diagnostics().contains(QStringLiteral("native_wake_timing")));
    auto state = callPowerd(QStringLiteral("GetDisplayState"));
    QTRY_VERIFY(state.isFinished());
    QVERIFY2(!state.isError(), qPrintable(state.error().message()));
    QVERIFY(QJsonDocument::fromJson(state.value().toUtf8())
                .object().value(QStringLiteral("display_on")).toBool());
    QDBusConnection::disconnectFromBus(caller.name());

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
    int applied = 0;
    int rejected = 0;
    for (const auto &operation : operations) {
        const QString outcome =
            operation.at(1).toJsonObject().value(
                QStringLiteral("outcome")).toString();
        applied += outcome == QLatin1String("applied");
        rejected += outcome == QLatin1String("rejected");
    }
    QCOMPARE(applied, 1);
    QCOMPARE(rejected, 1);
    QCOMPARE(controller.state().value(QStringLiteral("lease_count")).toInt(), 1);
    QCOMPARE(m_fixture.updateRequests, 4);
}

void TestRendererHandoff::nativeWakeTimingTracksAcknowledgementAndFirstReadback()
{
    const auto timingKey = QStringLiteral("native_wake_timing");
    auto backend = native(true);
    QTRY_VERIFY(backend->available());
    DisplayController controller(backend.get(), nullptr);
    QSignalSpy operations(&controller, &DisplayController::operationFinished);
    controller.start();
    QTRY_COMPARE(controller.displayState(), QStringLiteral("off"));
    QVERIFY(!controller.diagnostics().contains(timingKey));

    m_fixture.holdReply = true;
    const qint64 inputNs = monotonicNanoseconds() - 5 * 1000 * 1000;
    const qint64 lifecycleNs =
        monotonicNanoseconds() - 2 * 1000 * 1000;
    controller.notePhysicalWakeInput(inputNs, lifecycleNs);
    QTRY_COMPARE(m_fixture.updateRequests, 1);
    const auto pending = controller.diagnostics().value(timingKey).toObject();
    QVERIFY(!pending.value(QStringLiteral("renderer_request_id")).toString().isEmpty());
    QCOMPARE(pending.value(QStringLiteral("timing_origin")).toString(),
             QStringLiteral("physical_input"));
    QCOMPARE(pending.value(QStringLiteral("physical_input_monotonic_ns")).toString(),
             QString::number(inputNs));
    QVERIFY(!pending.contains(QStringLiteral("renderer_ack_us")));
    QVERIFY(!pending.contains(QStringLiteral("panel_readback_us")));
    QVERIFY(!pending.contains(QStringLiteral("first_frame_us")));

    QSignalSpy readbacks(backend.get(), &DisplayBackend::operationFinished);
    QVERIFY(backend->queryDisplayState() != 0);
    QTRY_COMPARE(readbacks.size(), 1);
    QCOMPARE(controller.diagnostics().value(timingKey).toObject(), pending);

    QVERIFY(m_server.send(m_fixture.heldRequest.createReply()));
    QTRY_COMPARE(operations.size(), 1);
    const auto applied = operations.first().at(1).toJsonObject();
    QCOMPARE(applied.value(QStringLiteral("outcome")).toString(), QStringLiteral("applied"));
    const auto observed = controller.diagnostics().value(timingKey).toObject();
    QCOMPARE(observed.value(QStringLiteral("renderer_request_id")),
             pending.value(QStringLiteral("renderer_request_id")));
    const double ack = observed.value(QStringLiteral("renderer_ack_us")).toDouble(-1);
    QVERIFY(ack >= 0);
    QVERIFY(observed.value(QStringLiteral("panel_readback_us")).toDouble(-1) >= ack);
    QVERIFY(observed.value(QStringLiteral("lifecycle_request_us")).toDouble(-1) >= 0);
    QVERIFY(observed.value(QStringLiteral("renderer_dispatch_us")).toDouble(-1) >=
            observed.value(QStringLiteral("lifecycle_request_us")).toDouble(-1));
    QVERIFY(observed.value(QStringLiteral("panel_on")).toBool());
    QCOMPARE(m_fixture.updateRequests, 1);

    QDBusMessage frame = QDBusMessage::createSignal(
        QStringLiteral("/"), QStringLiteral("org.bolideos.Compositor.Power1"),
        QStringLiteral("FramePresented"));
    frame << static_cast<qlonglong>(monotonicNanoseconds());
    QVERIFY(m_server.send(frame));
    QTRY_VERIFY(controller.diagnostics().value(timingKey).toObject()
                    .contains(QStringLiteral("first_frame_us")));
    QVERIFY(controller.diagnostics().value(timingKey).toObject()
                .value(QStringLiteral("first_frame_us")).toDouble(-1) >= ack);
    const auto framed = controller.diagnostics().value(timingKey).toObject();

    readbacks.clear();
    QVERIFY(writeAttribute(m_fixture.panelPath, "panel_power_on = 0\n"));
    QVERIFY(backend->queryDisplayState() != 0);
    QTRY_COMPARE(readbacks.size(), 1);
    QCOMPARE(controller.diagnostics().value(timingKey).toObject(), framed);

    m_fixture.holdReply = false;
    readbacks.clear();
    QVERIFY(backend->requestDisplayState(QStringLiteral("on")) != 0);
    QTRY_COMPARE(readbacks.size(), 1);
    const auto softwareWake = backend->wakeTiming();
    QCOMPARE(softwareWake.value(QStringLiteral("timing_origin")).toString(),
             QStringLiteral("renderer_dispatch"));
    QCOMPARE(softwareWake.value(QStringLiteral("previous_wakes"))
                 .toArray().first().toObject(), framed);
}

void TestRendererHandoff::ownerLossReacquiresNewCompositor()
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
    m_fixture.holder.clear();
    QTRY_COMPARE(operations.size(), 1);
    QCOMPARE(controller.displayState(), QStringLiteral("unknown"));
    QTRY_COMPARE(backend->unavailableReason(),
                 QStringLiteral("renderer-owner-missing"));
    QVERIFY(m_server.send(m_fixture.heldRequest.createReply()));
    QVERIFY(m_server.registerService(kRenderer));
    QTRY_VERIFY(backend->available());
    QCOMPARE(m_fixture.grantRequests, 2);
    QTRY_COMPARE(controller.displayState(), QStringLiteral("on"));
    controller.requestDisplayState(false);
    QTRY_COMPARE(operations.size(), 2);
    QCOMPARE(m_fixture.updateRequests, 2);
    QVERIFY(backend->available());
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
    QTRY_COMPARE_WITH_TIMEOUT(operations.size(), 1, 11000);
    QCOMPARE(controller.displayState(), QStringLiteral("unknown"));
    QCOMPARE(backend->unavailableReason(), QStringLiteral("renderer-update-unverified"));
    QCOMPARE(m_fixture.updateRequests, 3);
}

void TestRendererHandoff::lostUnblankAcknowledgementIsRetried()
{
    auto backend = native();
    QTRY_VERIFY(backend->available());
    DisplayController controller(backend.get(), nullptr);
    QSignalSpy operations(&controller, &DisplayController::operationFinished);
    QSignalSpy availability(backend.get(), &DisplayBackend::availabilityChanged);
    controller.start();
    QTRY_COMPARE(controller.displayState(), QStringLiteral("off"));
    availability.clear();

    controller.requestDisplayState(true);
    QTRY_COMPARE(operations.size(), 1);
    QCOMPARE(operations.takeFirst().at(1).toJsonObject()
                 .value(QStringLiteral("outcome")).toString(),
             QStringLiteral("applied"));
    QCOMPARE(m_fixture.updateRequests, 1);
    QCOMPARE(m_fixture.events,
             QStringList({QStringLiteral("framebuffer-unblank"),
                          QStringLiteral("renderer-on")}));

    controller.requestDisplayState(false);
    QTRY_COMPARE(operations.size(), 1);
    operations.clear();
    m_fixture.updateRequests = 0;
    m_fixture.dropUpdates = 1;
    controller.requestDisplayState(true);
    QTRY_COMPARE_WITH_TIMEOUT(operations.size(), 1, 8000);
    QCOMPARE(operations.first().at(1).toJsonObject()
                 .value(QStringLiteral("outcome")).toString(),
             QStringLiteral("applied"));
    QCOMPARE(m_fixture.updateRequests, 2);
    QCOMPARE(controller.displayState(), QStringLiteral("on"));
    QVERIFY(backend->available());
    QVERIFY(availability.isEmpty());
}

void TestRendererHandoff::unresponsiveCompositorRecoversWithoutRestart()
{
    auto backend = native();
    QTRY_VERIFY(backend->available());
    DisplayController controller(backend.get(), nullptr);
    QSignalSpy operations(&controller, &DisplayController::operationFinished);
    controller.start();
    QTRY_COMPARE(controller.displayState(), QStringLiteral("off"));

    m_fixture.holdReply = true;
    controller.requestDisplayState(true);
    QTRY_COMPARE_WITH_TIMEOUT(operations.size(), 1, 11000);
    QCOMPARE(controller.displayState(), QStringLiteral("unknown"));
    QCOMPARE(backend->unavailableReason(),
             QStringLiteral("renderer-update-unverified"));
    operations.clear();

    // The compositor answers again: no shell restart is needed.
    m_fixture.holdReply = false;
    QTRY_VERIFY_WITH_TIMEOUT(backend->available(), 5000);
    QTRY_COMPARE(controller.displayState(), QStringLiteral("on"));
    QCOMPARE(m_fixture.grantRequests, 1);
    QTRY_COMPARE(readAttribute(m_dir.filePath(QStringLiteral("wake/wake_lock"))),
                 QStringLiteral("bolide_native_display 15000000000"));

    controller.requestDisplayState(false);
    QTRY_COMPARE(operations.size(), 1);
    QCOMPARE(operations.first().at(1).toJsonObject()
                 .value(QStringLiteral("outcome")).toString(),
             QStringLiteral("applied"));
    QCOMPARE(controller.displayState(), QStringLiteral("off"));
    QCOMPARE(readAttribute(m_fixture.panelPath),
             QStringLiteral("panel_power_on = 0"));
}

void TestRendererHandoff::blankFaultIsNotAutoRecovered()
{
    auto backend = native();
    QTRY_VERIFY(backend->available());
    DisplayController controller(backend.get(), nullptr);
    QSignalSpy operations(&controller, &DisplayController::operationFinished);
    controller.start();
    QTRY_COMPARE(controller.displayState(), QStringLiteral("off"));
    controller.requestDisplayState(true);
    QTRY_COMPARE(operations.size(), 1);
    operations.clear();

    // The panel cannot be powered down: that is a hardware fault, not a slow
    // compositor, so nothing may quietly clear it.
    m_fixture.updatePanel = false;
    m_fixture.holdReply = true;
    controller.requestDisplayState(false);
    QTRY_COMPARE_WITH_TIMEOUT(
        backend->unavailableReason(),
        QStringLiteral("renderer-update-unverified"), 8000);
    const int requests = m_fixture.updateRequests;
    m_fixture.holdReply = false;
    QTest::qWait(2500);
    QVERIFY(!backend->available());
    QCOMPARE(m_fixture.updateRequests, requests);
}

void TestRendererHandoff::slowCompositorBlankAcknowledgementCompletes()
{
    auto backend = native();
    QTRY_VERIFY(backend->available());
    DisplayController controller(backend.get(), nullptr);
    QSignalSpy operations(
        &controller, &DisplayController::operationFinished);
    controller.start();
    QTRY_COMPARE(controller.displayState(), QStringLiteral("off"));

    controller.requestDisplayState(true);
    QTRY_COMPARE(operations.size(), 1);
    operations.clear();
    m_fixture.replyDelayMs = 1500;
    controller.requestDisplayState(false);
    QTRY_COMPARE_WITH_TIMEOUT(operations.size(), 1, 4000);
    QCOMPARE(operations.first().at(1).toJsonObject()
                 .value(QStringLiteral("outcome")).toString(),
             QStringLiteral("applied"));
    QCOMPARE(controller.displayState(), QStringLiteral("off"));
    QCOMPARE(readAttribute(m_fixture.panelPath),
             QStringLiteral("panel_power_on = 0"));
    QVERIFY(backend->available());
}

void TestRendererHandoff::timedOutCompositorBlankUsesFramebufferRecovery()
{
    auto backend = native();
    QTRY_VERIFY(backend->available());
    DisplayController controller(backend.get(), nullptr);
    QSignalSpy operations(
        &controller, &DisplayController::operationFinished);
    controller.start();
    QTRY_COMPARE(controller.displayState(), QStringLiteral("off"));

    controller.requestDisplayState(true);
    QTRY_COMPARE(operations.size(), 1);
    operations.clear();
    m_fixture.holdReply = true;
    controller.requestDisplayState(false);
    QTRY_COMPARE_WITH_TIMEOUT(operations.size(), 1, 5000);
    QCOMPARE(operations.first().at(1).toJsonObject()
                 .value(QStringLiteral("outcome")).toString(),
             QStringLiteral("applied"));
    QCOMPARE(controller.displayState(), QStringLiteral("off"));
    QCOMPARE(readAttribute(m_fixture.panelPath),
             QStringLiteral("panel_power_on = 0"));
    QTRY_COMPARE(readAttribute(m_dir.filePath(QStringLiteral("wake/wake_unlock"))),
                 QStringLiteral("bolide_native_display"));
    QVERIFY(backend->available());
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
    controller.requestDisplayState(true);
    QTRY_COMPARE(operations.size(), 1);
    QCOMPARE(operations.first().at(1).toJsonObject().value(QStringLiteral("error")).toString(),
             QStringLiteral("renderer-legacy-owner-present"));
    QCOMPARE(m_fixture.updateRequests, 0);
}

void TestRendererHandoff::missingPanelControlFailsStartup()
{
    auto backend = std::make_unique<RendererDisplayBackend>(
        BelugaPanelState::discover(m_dir.path()),
        RendererDisplayBackend::PanelControl(),
        QDBusConnection::sessionBus());
    backend->start();
    QCOMPARE(backend->unavailableReason(),
             QStringLiteral("renderer-panel-control-unavailable"));
    QCOMPARE(m_fixture.grantRequests, 0);
}

void TestRendererHandoff::framebufferPowerdownCompletesRendererBlank()
{
    auto backend = native();
    QTRY_VERIFY(backend->available());
    DisplayController controller(backend.get(), nullptr);
    controller.start();
    QTRY_COMPARE(controller.displayState(), QStringLiteral("off"));

    QSignalSpy operations(&controller, &DisplayController::operationFinished);
    controller.requestDisplayState(true);
    QTRY_COMPARE(operations.size(), 1);
    QCOMPARE(operations.takeFirst().at(1).toJsonObject()
                 .value(QStringLiteral("outcome")).toString(),
             QStringLiteral("applied"));
    QCOMPARE(controller.displayState(), QStringLiteral("on"));

    controller.requestDisplayState(false);
    QTRY_COMPARE(operations.size(), 1);
    QCOMPARE(operations.takeFirst().at(1).toJsonObject()
                 .value(QStringLiteral("outcome")).toString(),
             QStringLiteral("applied"));
    QCOMPARE(controller.displayState(), QStringLiteral("off"));
    QCOMPARE(readAttribute(m_fixture.panelPath),
             QStringLiteral("panel_power_on = 0"));
    QCOMPARE(m_fixture.stateBeforePowerdown,
             QStringLiteral("panel_power_on = 2"));
    QCOMPARE(m_fixture.events,
             QStringList({QStringLiteral("framebuffer-unblank"),
                          QStringLiteral("renderer-on"),
                          QStringLiteral("renderer-off"),
                          QStringLiteral("framebuffer-powerdown")}));
}

void TestRendererHandoff::nativePhysicalWakeProtectsRenderingAndReleasesOnBlank()
{
    auto backend = native();
    QTRY_VERIFY(backend->available());
    DisplayController controller(backend.get(), nullptr);
    controller.start();
    QTRY_COMPARE(controller.displayState(), QStringLiteral("off"));

    bool held = false;
    bool queued = false;
    std::thread input([&]() {
        QString error;
        held = KernelWakeLock::acquire(
            m_dir.filePath(QStringLiteral("wake")),
            QByteArrayLiteral("bolide_native_input"), 2000, &error);
        const qint64 timestamp = monotonicNanoseconds();
        queued = QMetaObject::invokeMethod(
            &controller, [&controller, timestamp]() {
                controller.handlePhysicalButtonInput(timestamp);
            }, Qt::QueuedConnection);
    });
    input.join();
    QVERIFY(held);
    QVERIFY(queued);
    QCOMPARE(readAttribute(m_dir.filePath(QStringLiteral("wake/wake_lock"))),
             QStringLiteral("bolide_native_input 2000000000"));
    QTRY_COMPARE(controller.displayState(), QStringLiteral("on"));
    const QString wakeLockPath = m_dir.filePath(QStringLiteral("wake/wake_lock"));
    const QString displayHold = readAttribute(wakeLockPath);
    QVERIFY(displayHold.startsWith(QLatin1String("bolide_native_display ")));
    QVERIFY(displayHold.section(QLatin1Char(' '), 1).toLongLong() > 7000000000LL);

    QVERIFY(writeAttribute(wakeLockPath, {}));
    QTRY_VERIFY_WITH_TIMEOUT(!readAttribute(wakeLockPath).isEmpty(), 6000);
    QCOMPARE(controller.displayState(), QStringLiteral("on"));
    QVERIFY(!controller.handlePhysicalButtonInput(monotonicNanoseconds()));
    QTRY_COMPARE(controller.displayState(), QStringLiteral("off"));
    QCOMPARE(readAttribute(m_fixture.panelPath), QStringLiteral("panel_power_on = 0"));
    QCOMPARE(readAttribute(m_dir.filePath(QStringLiteral("wake/wake_unlock"))),
             QStringLiteral("bolide_native_display"));
    QVERIFY(writeAttribute(wakeLockPath, {}));
    QTest::qWait(5200);
    QVERIFY(readAttribute(wakeLockPath).isEmpty());
}

void TestRendererHandoff::missingSuspendHoldRejectsWake()
{
    auto backend = native();
    QTRY_VERIFY(backend->available());
    DisplayController controller(backend.get(), nullptr);
    controller.start();
    QTRY_COMPARE(controller.displayState(), QStringLiteral("off"));
    QVERIFY(QFile::remove(m_dir.filePath(QStringLiteral("wake/wake_lock"))));
    controller.requestDisplayState(true);
    QTRY_VERIFY(!backend->available());
    QVERIFY(backend->unavailableReason().startsWith(
        QLatin1String("renderer-suspend-hold-failed: ")));
    QCOMPARE(m_fixture.panelControlRequests, 0);
    QCOMPARE(m_fixture.updateRequests, 0);
    QCOMPARE(readAttribute(m_fixture.panelPath), QStringLiteral("panel_power_on = 0"));
}

void TestRendererHandoff::failedSuspendReleaseFaultsAfterPowerdown()
{
    auto backend = native();
    QTRY_VERIFY(backend->available());
    DisplayController controller(backend.get(), nullptr);
    controller.start();
    QTRY_COMPARE(controller.displayState(), QStringLiteral("off"));
    controller.requestDisplayState(true);
    QTRY_COMPARE(controller.displayState(), QStringLiteral("on"));
    QVERIFY(QFile::remove(m_dir.filePath(QStringLiteral("wake/wake_unlock"))));
    controller.requestDisplayState(false);
    QTRY_VERIFY(!backend->available());
    QCOMPARE(backend->unavailableReason(),
             QStringLiteral("renderer-suspend-release-failed"));
    QCOMPARE(readAttribute(m_fixture.panelPath), QStringLiteral("panel_power_on = 0"));
}

void TestRendererHandoff::panelFirstBlankDoesNotWaitForCompositor()
{
    auto backend = native(false, true, true);
    QTRY_VERIFY(backend->available());
    DisplayController controller(backend.get(), nullptr);
    QSignalSpy operations(&controller, &DisplayController::operationFinished);
    controller.start();
    QTRY_COMPARE(controller.displayState(), QStringLiteral("off"));
    controller.requestDisplayState(true);
    QTRY_COMPARE(operations.size(), 1);
    operations.clear();

    m_fixture.panelWriteAtReply = true;
    m_fixture.replyDelayMs = 1500;
    m_fixture.events.clear();
    controller.requestDisplayState(false);
    // The panel is dark and the operation done long before the compositor
    // answers, and the suspend hold is kept for the pending blank.
    QTRY_COMPARE_WITH_TIMEOUT(operations.size(), 1, 600);
    QCOMPARE(operations.first().at(1).toJsonObject()
                 .value(QStringLiteral("outcome")).toString(),
             QStringLiteral("applied"));
    QTRY_COMPARE(controller.displayState(), QStringLiteral("off"));
    QCOMPARE(readAttribute(m_fixture.panelPath),
             QStringLiteral("panel_power_on = 0"));
    QVERIFY(readAttribute(m_dir.filePath(QStringLiteral("wake/wake_unlock")))
                .isEmpty());

    // The late blank leaves the panel in a low-power state: it is powered
    // down again before the hold is released.
    QTRY_COMPARE_WITH_TIMEOUT(
        readAttribute(m_dir.filePath(QStringLiteral("wake/wake_unlock"))),
        QStringLiteral("bolide_native_display"), 3000);
    QCOMPARE(readAttribute(m_fixture.panelPath),
             QStringLiteral("panel_power_on = 0"));
    QCOMPARE(m_fixture.events,
             QStringList({QStringLiteral("framebuffer-powerdown"),
                          QStringLiteral("renderer-off"),
                          QStringLiteral("framebuffer-powerdown")}));
    QVERIFY(backend->available());
}

void TestRendererHandoff::panelFirstBlankRetriesLostAcknowledgement()
{
    auto backend = native(false, true, true);
    QTRY_VERIFY(backend->available());
    DisplayController controller(backend.get(), nullptr);
    QSignalSpy operations(&controller, &DisplayController::operationFinished);
    controller.start();
    QTRY_COMPARE(controller.displayState(), QStringLiteral("off"));
    controller.requestDisplayState(true);
    QTRY_COMPARE(operations.size(), 1);
    operations.clear();

    m_fixture.updateRequests = 0;
    m_fixture.dropUpdates = 1;
    controller.requestDisplayState(false);
    QTRY_COMPARE_WITH_TIMEOUT(operations.size(), 1, 600);
    QTRY_COMPARE(controller.displayState(), QStringLiteral("off"));
    QTRY_COMPARE_WITH_TIMEOUT(
        readAttribute(m_dir.filePath(QStringLiteral("wake/wake_unlock"))),
        QStringLiteral("bolide_native_display"), 8000);
    QCOMPARE(m_fixture.updateRequests, 2);
    QVERIFY(backend->available());
    QCOMPARE(controller.displayState(), QStringLiteral("off"));
}

void TestRendererHandoff::panelFirstBlankWithDeadCompositorRecovers()
{
    auto backend = native(false, true, true);
    QTRY_VERIFY(backend->available());
    DisplayController controller(backend.get(), nullptr);
    QSignalSpy operations(&controller, &DisplayController::operationFinished);
    controller.start();
    QTRY_COMPARE(controller.displayState(), QStringLiteral("off"));
    controller.requestDisplayState(true);
    QTRY_COMPARE(operations.size(), 1);
    operations.clear();

    m_fixture.holdReply = true;
    controller.requestDisplayState(false);
    QTRY_COMPARE_WITH_TIMEOUT(operations.size(), 1, 600);
    // The panel stays dark while the unanswered blank is retried, then the
    // fault is raised and released without touching the panel again.
    QTRY_COMPARE_WITH_TIMEOUT(
        backend->unavailableReason(),
        QStringLiteral("renderer-update-unverified"), 11000);
    QCOMPARE(readAttribute(m_fixture.panelPath),
             QStringLiteral("panel_power_on = 0"));
    QTRY_COMPARE(
        readAttribute(m_dir.filePath(QStringLiteral("wake/wake_unlock"))),
        QStringLiteral("bolide_native_display"));

    m_fixture.holdReply = false;
    QTRY_VERIFY_WITH_TIMEOUT(backend->available(), 5000);
    QTRY_COMPARE(controller.displayState(), QStringLiteral("off"));
    QCOMPARE(readAttribute(m_fixture.panelPath),
             QStringLiteral("panel_power_on = 0"));
    QCOMPARE(m_fixture.grantRequests, 1);
}

void TestRendererHandoff::panelFirstBlankPanelFailureIsAFault()
{
    auto control = panelControl();
    auto backend = std::make_unique<RendererDisplayBackend>(
        BelugaPanelState::discover(m_dir.path()),
        [control](bool on) { return on && control(true); },
        QDBusConnection::sessionBus(), false,
        m_dir.filePath(QStringLiteral("wake")));
    backend->setPanelFirstOff(true);
    backend->start();
    QTRY_VERIFY(backend->available());
    DisplayController controller(backend.get(), nullptr);
    QSignalSpy operations(&controller, &DisplayController::operationFinished);
    controller.start();
    QTRY_COMPARE(controller.displayState(), QStringLiteral("off"));
    controller.requestDisplayState(true);
    QTRY_COMPARE(operations.size(), 1);
    operations.clear();

    m_fixture.updateRequests = 0;
    controller.requestDisplayState(false);
    QTRY_VERIFY(!backend->available());
    QCOMPARE(backend->unavailableReason(),
             QStringLiteral("renderer-panel-powerdown-failed"));
    QCOMPARE(m_fixture.updateRequests, 0);
}

void TestRendererHandoff::unblankSupersedesPendingPanelFirstBlank()
{
    auto backend = native(false, true, true);
    QTRY_VERIFY(backend->available());
    DisplayController controller(backend.get(), nullptr);
    QSignalSpy operations(&controller, &DisplayController::operationFinished);
    controller.start();
    QTRY_COMPARE(controller.displayState(), QStringLiteral("off"));
    controller.requestDisplayState(true);
    QTRY_COMPARE(operations.size(), 1);
    operations.clear();

    m_fixture.panelWriteAtReply = true;
    m_fixture.replyDelayMs = 1000;
    controller.requestDisplayState(false);
    QTRY_COMPARE_WITH_TIMEOUT(operations.size(), 1, 600);
    controller.requestDisplayState(true);
    QTRY_COMPARE_WITH_TIMEOUT(operations.size(), 2, 4000);
    QTRY_COMPARE(controller.displayState(), QStringLiteral("on"));

    // The stale blank acknowledgement must neither fault the wake nor release
    // the hold or power the panel down again.
    QTest::qWait(1500);
    QVERIFY(backend->available());
    QCOMPARE(controller.displayState(), QStringLiteral("on"));
    QCOMPARE(readAttribute(m_fixture.panelPath),
             QStringLiteral("panel_power_on = 1"));
    QVERIFY(readAttribute(m_dir.filePath(QStringLiteral("wake/wake_unlock")))
                .isEmpty());
}

QTEST_GUILESS_MAIN(TestRendererHandoff)
#include "tst_rendererhandoff.moc"
