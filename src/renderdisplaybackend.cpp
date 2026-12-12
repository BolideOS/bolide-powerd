#include "renderdisplaybackend.h"
#include "kernelwakelock.h"

#include "belugapanelstate.h"
#include "mcedisplayadapter.h"
#include "monotonic.h"
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusServiceWatcher>
#include <QDebug>
#include <QTimer>
#include <utility>

namespace {

const auto kLegacyService = QStringLiteral("com.nokia.mce");
const auto kPowerdService = QStringLiteral("org.bolideos.powerd");
const auto kRenderer = QStringLiteral("org.nemomobile.compositor");
const auto kGrantInterface = QStringLiteral("org.bolideos.Compositor.Power1");
constexpr int kUpdateReplyDeadlineMs = 2500;

qint64 elapsedMicroseconds(qint64 startNs, qint64 endNs)
{
    if (startNs <= 0 || endNs < startNs)
        return -1;
    return (endNs - startNs) / 1000;
}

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

bool knownPanelState(const QString &state)
{
    return fullPanelState(state);
}

constexpr int kAwakeHoldMs = 15000;
constexpr int kAwakeRefreshMs = 5000;

} // namespace

std::unique_ptr<RendererDisplayBackend> RendererDisplayBackend::prepareBeluga(
    const QDBusConnection &bus)
{
    return std::make_unique<RendererDisplayBackend>(
        BelugaPanelState::discover(), BelugaPanelState::discoverControl(), bus,
        qEnvironmentVariableIntValue("BOLIDE_NATIVE_WAKE_TRACE") == 1);
}

RendererDisplayBackend::RendererDisplayBackend(
    PanelReadback readPanel, PanelControl controlPanel,
    const QDBusConnection &bus, bool traceWake,
    const QString &wakeLockDirectory)
    : m_readPanel(std::move(readPanel))
    , m_controlPanel(std::move(controlPanel))
    , m_bus(bus)
    , m_traceWake(traceWake)
    , m_wakeLockDirectory(wakeLockDirectory)
    , m_awakeRefreshTimer(this)
{
    m_awakeRefreshTimer.setInterval(kAwakeRefreshMs);
    connect(&m_awakeRefreshTimer, &QTimer::timeout, this, [this]() {
        acquireAwakeHold(kAwakeHoldMs);
    });
}

RendererDisplayBackend::~RendererDisplayBackend()
{
    releaseAwakeHold();
    delete m_ownerWatcher;
    if (m_frameSignalConnected) {
        m_bus.disconnect(
            kRenderer, QStringLiteral("/"), kGrantInterface,
            QStringLiteral("FramePresented"),
            QStringLiteral("x"),
            this, SLOT(onFramePresented(qlonglong)));
    }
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

QJsonObject RendererDisplayBackend::wakeTiming() const
{
    if (m_wakeTiming.requestId == 0)
        return {};
    QJsonObject result{
        {QStringLiteral("renderer_request_id"), QString::number(m_wakeTiming.requestId)}};
    const qint64 originNs = m_wakeTiming.physicalInputNs > 0
        ? m_wakeTiming.physicalInputNs : m_wakeTiming.dispatchNs;
    result[QStringLiteral("timing_origin")] =
        m_wakeTiming.physicalInputNs > 0
            ? QStringLiteral("physical_input")
            : QStringLiteral("renderer_dispatch");
    if (m_wakeTiming.physicalInputNs > 0) {
        result[QStringLiteral("physical_input_monotonic_ns")] =
            QString::number(m_wakeTiming.physicalInputNs);
    } else if (m_wakeTiming.dispatchNs > 0) {
        result[QStringLiteral("renderer_dispatch_monotonic_ns")] =
            QString::number(m_wakeTiming.dispatchNs);
    }
    const qint64 lifecycleUs = elapsedMicroseconds(
        originNs, m_wakeTiming.lifecycleRequestNs);
    if (lifecycleUs >= 0)
        result[QStringLiteral("lifecycle_request_us")] =
            static_cast<double>(lifecycleUs);
    const qint64 dispatchUs = elapsedMicroseconds(
        originNs, m_wakeTiming.dispatchNs);
    if (dispatchUs >= 0)
        result[QStringLiteral("renderer_dispatch_us")] =
            static_cast<double>(dispatchUs);
    const qint64 ackUs = elapsedMicroseconds(originNs, m_wakeTiming.ackNs);
    if (ackUs >= 0)
        result.insert(QStringLiteral("renderer_ack_us"),
                      static_cast<double>(ackUs));
    const qint64 readbackUs = elapsedMicroseconds(
        originNs, m_wakeTiming.readbackNs);
    if (readbackUs >= 0) {
        result.insert(QStringLiteral("panel_readback_us"),
                      static_cast<double>(readbackUs));
        if (m_wakeTiming.panelOn >= 0)
            result.insert(QStringLiteral("panel_on"), m_wakeTiming.panelOn == 1);
    }
    const qint64 firstFrameUs = elapsedMicroseconds(
        originNs, m_wakeTiming.firstFrameNs);
    if (firstFrameUs >= 0)
        result.insert(QStringLiteral("first_frame_us"),
                      static_cast<double>(firstFrameUs));
    if (!m_wakeHistory.isEmpty())
        result[QStringLiteral("previous_wakes")] = m_wakeHistory;
    return result;
}

void RendererDisplayBackend::start()
{
    if (m_started)
        return;
    m_started = true;
    m_phase = Phase::Checking;
    if (!m_readPanel || !knownPanelState(m_readPanel())) {
        fail(Phase::Fault, QStringLiteral("renderer-panel-readback-unavailable"));
        return;
    }
    if (!m_controlPanel) {
        fail(Phase::Fault, QStringLiteral("renderer-panel-control-unavailable"));
        return;
    }
    if (!m_bus.isConnected()) {
        fail(Phase::Fault, QStringLiteral("renderer-bus-disconnected"));
        return;
    }
    m_ownerWatcher = new QDBusServiceWatcher(
        kPowerdService, m_bus, QDBusServiceWatcher::WatchForOwnerChange, this);
    m_ownerWatcher->addWatchedService(kLegacyService);
    m_ownerWatcher->addWatchedService(kRenderer);
    connect(m_ownerWatcher, &QDBusServiceWatcher::serviceOwnerChanged,
            this, &RendererDisplayBackend::ownerChanged);

    checkPowerdOwner();
}

void RendererDisplayBackend::checkPowerdOwner()
{
    call(ownerRequest(kPowerdService), [this](const QDBusMessage &reply) {
        if (m_phase != Phase::Checking)
            return;
        if (reply.type() == QDBusMessage::ReplyMessage &&
            reply.signature() == QLatin1String("s") &&
            reply.arguments().first().toString() == m_bus.baseService()) {
            findLegacy();
        } else if (hasNoOwner(reply)) {
            fail(Phase::Fault, QStringLiteral("renderer-powerd-owner-missing"));
        } else {
            fail(Phase::Fault, QStringLiteral("renderer-powerd-owner-unverified"));
        }
    });
}

void RendererDisplayBackend::findLegacy()
{
    call(ownerRequest(kLegacyService), [this](const QDBusMessage &reply) {
        if (m_phase != Phase::Checking)
            return;
        if (hasNoOwner(reply))
            findRenderer();
        else if (reply.type() == QDBusMessage::ReplyMessage &&
                 reply.signature() == QLatin1String("s") &&
                 reply.arguments().first().toString() == m_bus.baseService())
            findRenderer();
        else if (reply.type() == QDBusMessage::ReplyMessage &&
                 reply.signature() == QLatin1String("s"))
            fail(Phase::Fault, QStringLiteral("renderer-legacy-owner-present"));
        else
            fail(Phase::Fault, QStringLiteral("renderer-legacy-owner-unverified"));
    });
}

void RendererDisplayBackend::findRenderer()
{
    m_ownerPreflightComplete = true;
    call(ownerRequest(kRenderer), [this](const QDBusMessage &reply) {
        if (m_phase != Phase::Checking)
            return;
        if (hasNoOwner(reply)) {
            m_rendererOwner.clear();
            m_reason = QStringLiteral("renderer-owner-missing");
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
    QDBusMessage request = QDBusMessage::createMethodCall(
        m_rendererOwner, QStringLiteral("/"), kGrantInterface,
        QStringLiteral("AcquireDisplayControl"));
    request << m_traceWake;
    call(request,
         [this](const QDBusMessage &reply) {
        if (m_phase != Phase::RequestingGrant)
            return;
        if (reply.type() == QDBusMessage::ReplyMessage &&
            reply.signature() == QLatin1String("b")) {
            if (reply.arguments().first().toBool()) {
                m_phase = Phase::Granted;
                m_reason.clear();
                if (m_traceWake) {
                    m_frameSignalConnected = m_bus.connect(
                        kRenderer, QStringLiteral("/"),
                        kGrantInterface, QStringLiteral("FramePresented"),
                        QStringLiteral("x"),
                        this, SLOT(onFramePresented(qlonglong)));
                    if (!m_frameSignalConnected)
                        qWarning() << "Cannot subscribe to compositor frame timing";
                }
                emit availabilityChanged(true);
            } else {
                // Denial may mean another native controller holds the grant.
                fail(Phase::Fault, QStringLiteral("renderer-grant-denied"));
            }
        } else if (reply.errorName() == QLatin1String("org.freedesktop.DBus.Error.UnknownMethod") ||
                   reply.errorName() == QLatin1String("org.freedesktop.DBus.Error.UnknownInterface")) {
            fail(Phase::Fault, QStringLiteral("renderer-grant-not-supported"));
        } else {
            fail(Phase::Fault, QStringLiteral("renderer-grant-unverified"));
        }
    });
}

void RendererDisplayBackend::ownerChanged(const QString &name, const QString &oldOwner,
                                          const QString &newOwner)
{
    if (m_phase == Phase::Fault && name != kRenderer)
        return;
    if (name == kPowerdService && newOwner != m_bus.baseService()) {
        fail(Phase::Fault, QStringLiteral("renderer-powerd-owner-lost"));
    } else if (name == kLegacyService && !newOwner.isEmpty() &&
               newOwner != m_bus.baseService()) {
        fail(Phase::Fault, QStringLiteral("renderer-legacy-owner-present"));
    } else if (name == kRenderer && !newOwner.isEmpty() &&
               m_rendererOwner.isEmpty() &&
               m_phase == Phase::Checking &&
               newOwner.startsWith(QLatin1Char(':'))) {
        m_rendererOwner = newOwner;
        if (m_ownerPreflightComplete)
            requestGrant();
    } else if (name == kRenderer &&
               (!newOwner.isEmpty() || !oldOwner.isEmpty())) {
        if (!m_rendererOwner.isEmpty() &&
            newOwner != m_rendererOwner) {
            recoverRendererOwner(
                QStringLiteral("renderer-owner-lost"));
        } else if (m_phase == Phase::Checking &&
                   m_rendererOwner.isEmpty() &&
                   newOwner.startsWith(QLatin1Char(':'))) {
            m_rendererOwner = newOwner;
            if (m_ownerPreflightComplete)
                requestGrant();
        }
    }
}

void RendererDisplayBackend::recoverRendererOwner(const QString &reason)
{
    releaseAwakeHold();
    const bool wasAvailable = available();
    if (m_frameSignalConnected) {
        m_bus.disconnect(
            kRenderer, QStringLiteral("/"), kGrantInterface,
            QStringLiteral("FramePresented"),
            QStringLiteral("x"),
            this, SLOT(onFramePresented(qlonglong)));
        m_frameSignalConnected = false;
    }
    ++m_displayGeneration;
    m_rendererOwner.clear();
    m_requestInFlight = false;
    m_pendingWakeReadback = 0;
    m_ownerPreflightComplete = false;
    m_phase = Phase::Checking;
    m_reason = reason;
    if (wasAvailable)
        emit availabilityChanged(false);
    checkPowerdOwner();
}

quint64 RendererDisplayBackend::queryDisplayState()
{
    if (!available())
        return 0;
    const quint64 id = ++m_nextRequest;
    const quint64 traceId = m_pendingWakeReadback;
    QTimer::singleShot(0, this, [this, id, traceId]() {
        const bool granted = available();
        const QString state = granted ? m_readPanel() : QString();
        const bool valid = fullPanelState(state);
        if (valid && state == QLatin1String("on")) {
            if (!acquireAwakeHold(kAwakeHoldMs)) {
                emit operationFinished(id, false, QVariant(), m_reason);
                return;
            }
            m_awakeRefreshTimer.start();
        } else if (valid) {
            m_offReadbackVerified = true;
            m_awakeRefreshTimer.stop();
            if (!m_powerdownVerificationPending && !releaseAwakeHold()) {
                fail(Phase::Fault, QStringLiteral("renderer-suspend-release-failed"));
                emit operationFinished(id, false, QVariant(), m_reason);
                return;
            }
        }
        if (granted && traceId != 0 && traceId == m_pendingWakeReadback) {
            m_pendingWakeReadback = 0;
            m_wakeTiming.readbackNs = monotonicNanoseconds();
            if (valid)
                m_wakeTiming.panelOn = state == QLatin1String("on") ? 1 : 0;
        }
        emit operationFinished(id, valid, valid ? QVariant(state) : QVariant(),
                               valid ? QString() : QStringLiteral("panel-readback-unavailable"));
    });
    return id;
}

quint64 RendererDisplayBackend::requestDisplayState(const QString &state)
{
    return requestDisplayState(state, 0, 0);
}

quint64 RendererDisplayBackend::requestDisplayState(
    const QString &state, qint64 physicalInputMonotonicNs,
    qint64 lifecycleRequestMonotonicNs)
{
    if (!available() || m_requestInFlight || !fullPanelState(state))
        return 0;
    const bool on = state == QLatin1String("on");
    m_powerdownVerificationPending = false;
    m_offReadbackVerified = false;
    if (!acquireAwakeHold(kAwakeHoldMs))
        return 0;
    if (on && !m_controlPanel(true)) {
        fail(Phase::Fault, QStringLiteral("renderer-panel-unblank-failed"));
        return 0;
    }
    if (on)
        m_awakeRefreshTimer.start();
    const quint64 id = ++m_nextRequest;
    ++m_displayGeneration;
    const quint64 displayGeneration = m_displayGeneration;
    m_requestInFlight = true;
    QDBusMessage request = QDBusMessage::createMethodCall(
        m_rendererOwner, QStringLiteral("/"), kRenderer, QStringLiteral("setUpdatesEnabled"));
    if (m_traceWake) {
        m_pendingWakeReadback = 0;
        if (on) {
            if (m_wakeTiming.requestId != 0) {
                QJsonObject previous = wakeTiming();
                previous.remove(QStringLiteral("previous_wakes"));
                if (m_wakeHistory.size() == 4)
                    m_wakeHistory.removeAt(0);
                m_wakeHistory.append(previous);
            }
            m_wakeTiming = {};
            m_wakeTiming.requestId = id;
            m_wakeTiming.physicalInputNs = physicalInputMonotonicNs;
            m_wakeTiming.lifecycleRequestNs =
                lifecycleRequestMonotonicNs;
            m_wakeTiming.dispatchNs = monotonicNanoseconds();
        }
    }
    call(request << on,
         [this, id, on, displayGeneration](const QDBusMessage &reply) {
        if (displayGeneration != m_displayGeneration)
            return;
        if (!available())
            return;
        if (reply.type() != QDBusMessage::ReplyMessage ||
            !reply.arguments().isEmpty()) {
            if (!on) {
                recoverPowerdown(id, 0);
                return;
            }
            m_requestInFlight = false;
            fail(
                Phase::Fault,
                QStringLiteral("renderer-update-unverified"));
            return;
        }
        if (!on && !m_controlPanel(false)) {
            m_requestInFlight = false;
            fail(Phase::Fault, QStringLiteral("renderer-panel-powerdown-failed"));
            return;
        }
        if (!on)
            m_awakeRefreshTimer.stop();
        if (m_wakeTiming.requestId == id) {
            m_wakeTiming.ackNs = monotonicNanoseconds();
            m_pendingWakeReadback = id;
        }
        m_requestInFlight = false;
        emit operationFinished(id, true, QVariant(), QString());
    }, kUpdateReplyDeadlineMs);
    return id;
}

void RendererDisplayBackend::recoverPowerdown(
    quint64 id, int attempt)
{
    if (!available() ||
        id > m_nextRequest ||
        m_displayGeneration == 0) {
        return;
    }
    const QString panelState = m_readPanel();
    if (panelState == QLatin1String("off")) {
        m_awakeRefreshTimer.stop();
        m_requestInFlight = false;
        emit operationFinished(id, true, QVariant(), QString());
        return;
    }
    if (panelState == QLatin1String("lpm") || attempt >= 2) {
        if (!m_controlPanel(false)) {
            m_requestInFlight = false;
            fail(
                Phase::Fault,
                QStringLiteral("renderer-panel-powerdown-failed"));
            return;
        }
        if (m_readPanel() == QLatin1String("off")) {
            m_awakeRefreshTimer.stop();
            m_powerdownVerificationPending = true;
            m_requestInFlight = false;
            emit operationFinished(id, true, QVariant(), QString());
            const quint64 generation = m_displayGeneration;
            QTimer::singleShot(500, this, [this, generation]() {
                if (!available() || generation != m_displayGeneration)
                    return;
                m_powerdownVerificationPending = false;
                if (m_readPanel() != QLatin1String("off") &&
                    (!m_controlPanel(false) ||
                     m_readPanel() != QLatin1String("off"))) {
                    fail(
                        Phase::Fault,
                        QStringLiteral(
                            "renderer-panel-powerdown-unverified"));
                    return;
                }
                if (m_offReadbackVerified && !releaseAwakeHold())
                    fail(Phase::Fault, QStringLiteral("renderer-suspend-release-failed"));
            });
            return;
        }
    }
    if (attempt >= 4) {
        m_requestInFlight = false;
        fail(
            Phase::Fault,
            QStringLiteral("renderer-update-unverified"));
        return;
    }
    QTimer::singleShot(250, this, [this, id, attempt]() {
        recoverPowerdown(id, attempt + 1);
    });
}

void RendererDisplayBackend::onFramePresented(qlonglong monotonicNs)
{
    if (!m_traceWake || m_wakeTiming.requestId == 0 ||
        m_wakeTiming.firstFrameNs != 0)
        return;
    const qint64 observedNs = static_cast<qint64>(monotonicNs);
    const qint64 originNs = m_wakeTiming.physicalInputNs > 0
        ? m_wakeTiming.physicalInputNs : m_wakeTiming.dispatchNs;
    if (observedNs >= originNs)
        m_wakeTiming.firstFrameNs = observedNs;
}

void RendererDisplayBackend::fail(Phase phase, const QString &reason)
{
    releaseAwakeHold();
    m_phase = phase;
    m_reason = reason;
    m_pendingWakeReadback = 0;
    qWarning().noquote() << reason;
    emit availabilityChanged(false);
}

bool RendererDisplayBackend::acquireAwakeHold(int timeoutMs)
{
    QString error;
    if (!KernelWakeLock::acquire(
            m_wakeLockDirectory, QByteArrayLiteral("bolide_native_display"),
            timeoutMs, &error)) {
        fail(Phase::Fault, QStringLiteral("renderer-suspend-hold-failed: ") + error);
        return false;
    }
    m_awakeHoldIssued = true;
    return true;
}

bool RendererDisplayBackend::releaseAwakeHold()
{
    m_awakeRefreshTimer.stop();
    if (!m_awakeHoldIssued)
        return true;
    QString error;
    if (!KernelWakeLock::release(
            m_wakeLockDirectory, QByteArrayLiteral("bolide_native_display"),
            &error)) {
        qWarning() << "Native display wake lock will expire in the kernel:" << error;
        return false;
    }
    m_awakeHoldIssued = false;
    return true;
}

void RendererDisplayBackend::call(
    QDBusMessage request, std::function<void(const QDBusMessage &)> done,
    int replyDeadlineMs)
{
    request.setAutoStartService(false);
    auto *watcher = new QDBusPendingCallWatcher(
        m_bus.asyncCall(request, replyDeadlineMs), this);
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
    if (candidate)
        return candidate;
    return std::make_unique<DBusMceDisplayAdapter>(legacyBus, nullptr);
}
