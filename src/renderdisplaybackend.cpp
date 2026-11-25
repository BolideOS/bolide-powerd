#include "renderdisplaybackend.h"

#include "belugapanelstate.h"
#include "mcedisplayadapter.h"
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusServiceWatcher>
#include <QDebug>
#include <QTimer>
#include <QUuid>
#include <utility>

namespace {

const auto kLegacyService = QStringLiteral("com.nokia.mce");
const auto kRenderer = QStringLiteral("org.nemomobile.compositor");
const auto kGrantInterface = QStringLiteral("org.bolideos.Compositor.Power1");
constexpr int kReplyDeadlineMs = 1000;

QDBusMessage ownerRequest(const QString &name)
{
    QDBusMessage request = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.DBus"), QStringLiteral("/org/freedesktop/DBus"),
        QStringLiteral("org.freedesktop.DBus"), QStringLiteral("GetNameOwner"));
    return request << name;
}

bool hasNoOwner(const QDBusMessage &reply)
{
    return reply.type() == QDBusMessage::ErrorMessage &&
        reply.errorName() == QLatin1String("org.freedesktop.DBus.Error.NameHasNoOwner");
}

bool fullPanelState(const QString &state)
{
    return state == QLatin1String("on") || state == QLatin1String("off");
}

} // namespace

std::unique_ptr<RendererDisplayBackend> RendererDisplayBackend::prepareBeluga()
{
    return std::make_unique<RendererDisplayBackend>(
        BelugaPanelState::discover(), QDBusConnection::SystemBus);
}

RendererDisplayBackend::RendererDisplayBackend(
    PanelReadback readPanel, QDBusConnection::BusType bus)
    : m_readPanel(std::move(readPanel))
    , m_connectionName(QStringLiteral("bolide-renderer-") + QUuid::createUuid().toString())
    , m_bus(m_readPanel ? QDBusConnection::connectToBus(bus, m_connectionName)
                        : QDBusConnection(m_connectionName))
{
    start();
}

RendererDisplayBackend::~RendererDisplayBackend()
{
    delete m_ownerWatcher;
    QDBusConnection::disconnectFromBus(m_connectionName);
}

bool RendererDisplayBackend::available() const
{
    return m_phase == Phase::Granted && m_bus.isConnected();
}

QString RendererDisplayBackend::unavailableReason() const
{
    return m_phase == Phase::Granted
        ? QStringLiteral("renderer-bus-disconnected") : m_reason;
}

bool RendererDisplayBackend::mayUseLegacy() const
{
    return m_phase == Phase::Unsupported;
}

void RendererDisplayBackend::start()
{
    if (!m_readPanel || !fullPanelState(m_readPanel())) {
        fail(Phase::Unsupported, QStringLiteral("renderer-panel-readback-unavailable"));
        return;
    }
    if (!m_bus.isConnected()) {
        fail(Phase::Fault, QStringLiteral("renderer-bus-disconnected"));
        return;
    }
    m_ownerWatcher = new QDBusServiceWatcher(
        kLegacyService, m_bus, QDBusServiceWatcher::WatchForOwnerChange, this);
    m_ownerWatcher->addWatchedService(kRenderer);
    connect(m_ownerWatcher, &QDBusServiceWatcher::serviceOwnerChanged,
            this, &RendererDisplayBackend::ownerChanged);

    call(ownerRequest(kLegacyService), [this](const QDBusMessage &reply) {
        if (m_phase != Phase::Checking)
            return;
        if (hasNoOwner(reply))
            findRenderer();
        else if (reply.type() == QDBusMessage::ReplyMessage && reply.signature() == QLatin1String("s"))
            fail(Phase::Unsupported, QStringLiteral("renderer-legacy-owner-present"));
        else
            fail(Phase::Fault, QStringLiteral("renderer-legacy-owner-unverified"));
    });
}

void RendererDisplayBackend::findRenderer()
{
    call(ownerRequest(kRenderer), [this](const QDBusMessage &reply) {
        if (m_phase != Phase::Checking)
            return;
        if (hasNoOwner(reply)) {
            fail(Phase::Unsupported, QStringLiteral("renderer-owner-missing"));
        } else if (reply.type() != QDBusMessage::ReplyMessage ||
                   reply.signature() != QLatin1String("s") ||
                   !reply.arguments().first().toString().startsWith(QLatin1Char(':'))) {
            fail(Phase::Fault, QStringLiteral("renderer-owner-unverified"));
        } else {
            m_rendererOwner = reply.arguments().first().toString();
            requestGrant();
        }
    });
}

void RendererDisplayBackend::requestGrant()
{
    m_phase = Phase::RequestingGrant;
    call(QDBusMessage::createMethodCall(
             m_rendererOwner, QStringLiteral("/"), kGrantInterface,
             QStringLiteral("AcquireDisplayControl")),
         [this](const QDBusMessage &reply) {
        if (m_phase != Phase::RequestingGrant)
            return;
        if (reply.type() == QDBusMessage::ReplyMessage &&
            reply.signature() == QLatin1String("b")) {
            if (reply.arguments().first().toBool()) {
                m_phase = Phase::Granted;
                m_reason.clear();
                emit availabilityChanged(true);
            } else {
                // Denial may mean another native controller holds the grant.
                fail(Phase::Fault, QStringLiteral("renderer-grant-denied"));
            }
        } else if (reply.errorName() == QLatin1String("org.freedesktop.DBus.Error.UnknownMethod") ||
                   reply.errorName() == QLatin1String("org.freedesktop.DBus.Error.UnknownInterface")) {
            fail(Phase::Unsupported, QStringLiteral("renderer-grant-not-supported"));
        } else {
            fail(Phase::Fault, QStringLiteral("renderer-grant-unverified"));
        }
    });
}

void RendererDisplayBackend::ownerChanged(const QString &name, const QString &oldOwner,
                                          const QString &newOwner)
{
    if (m_phase == Phase::Unsupported || m_phase == Phase::Fault)
        return;
    if (name == kLegacyService && !newOwner.isEmpty()) {
        fail(m_phase == Phase::Checking ? Phase::Unsupported : Phase::Fault,
             QStringLiteral("renderer-legacy-owner-present"));
    } else if (name == kRenderer &&
               ((!m_rendererOwner.isEmpty() && newOwner != m_rendererOwner) ||
                (m_phase == Phase::Checking && !oldOwner.isEmpty()))) {
        fail(Phase::Fault, QStringLiteral("renderer-owner-lost"));
    }
}

quint64 RendererDisplayBackend::queryDisplayState()
{
    if (!available())
        return 0;
    const quint64 id = ++m_nextRequest;
    QTimer::singleShot(0, this, [this, id]() {
        const QString state = available() ? m_readPanel() : QString();
        const bool valid = fullPanelState(state);
        emit operationFinished(id, valid, valid ? QVariant(state) : QVariant(),
                               valid ? QString() : QStringLiteral("panel-readback-unavailable"));
    });
    return id;
}

quint64 RendererDisplayBackend::requestDisplayState(const QString &state)
{
    if (!available() || m_requestInFlight || !fullPanelState(state))
        return 0;
    const quint64 id = ++m_nextRequest;
    m_requestInFlight = true;
    QDBusMessage request = QDBusMessage::createMethodCall(
        m_rendererOwner, QStringLiteral("/"), kRenderer, QStringLiteral("setUpdatesEnabled"));
    call(request << (state == QLatin1String("on")),
         [this, id](const QDBusMessage &reply) {
        if (!available())
            return;
        if (reply.type() != QDBusMessage::ReplyMessage || !reply.arguments().isEmpty()) {
            // A timed-out call may already have reached HWC. Do not retry
            // or hand the display back to a second owner.
            fail(Phase::Fault, QStringLiteral("renderer-update-unverified"));
            return;
        }
        m_requestInFlight = false;
        emit operationFinished(id, true, QVariant(), QString());
    });
    return id;
}

void RendererDisplayBackend::fail(Phase phase, const QString &reason)
{
    m_phase = phase;
    m_reason = reason;
    qWarning().noquote() << reason;
    emit availabilityChanged(false);
}

void RendererDisplayBackend::call(
    QDBusMessage request, std::function<void(const QDBusMessage &)> done)
{
    request.setAutoStartService(false);
    auto *watcher = new QDBusPendingCallWatcher(
        m_bus.asyncCall(request, kReplyDeadlineMs), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [watcher, done](QDBusPendingCallWatcher *) {
        const QDBusMessage reply = watcher->reply();
        watcher->deleteLater();
        done(reply);
    });
}

std::unique_ptr<DisplayBackend> selectDisplayBackend(
    std::unique_ptr<RendererDisplayBackend> candidate,
    const QDBusConnection &legacyBus)
{
    if (candidate && !candidate->mayUseLegacy())
        return candidate;
    return std::make_unique<DBusMceDisplayAdapter>(legacyBus, nullptr);
}
