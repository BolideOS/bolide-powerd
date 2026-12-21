#ifndef RENDERDISPLAYBACKEND_H
#define RENDERDISPLAYBACKEND_H

#include "displaybackend.h"

#include <QDBusConnection>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QTimer>
#include <functional>
#include <memory>

class QDBusMessage;
class QDBusServiceWatcher;

class RendererDisplayBackend final : public DisplayBackend
{
    Q_OBJECT

public:
    using PanelReadback = std::function<QString()>;
    using PanelControl = std::function<bool(bool)>;

    static std::unique_ptr<RendererDisplayBackend> prepareBeluga(
        const QDBusConnection &bus = QDBusConnection::systemBus());
    RendererDisplayBackend(
        PanelReadback readPanel, PanelControl controlPanel,
        const QDBusConnection &bus, bool traceWake = false,
        const QString &wakeLockDirectory = QStringLiteral("/sys/power"));
    ~RendererDisplayBackend() override;

    bool available() const override;
    bool supportsInputPolicy() const override { return false; }
    bool supportsDisplayLeases() const override { return true; }
    bool supportsTouchControl() const override { return true; }
    QString errorPrefix() const override { return QStringLiteral("renderer-"); }
    QString unavailableReason() const override;
    QJsonObject wakeTiming() const override;

    quint64 queryDisplayState() override;
    quint64 requestDisplayState(const QString &state) override;
    quint64 requestDisplayState(
        const QString &state, qint64 physicalInputMonotonicNs,
        qint64 lifecycleRequestMonotonicNs) override;
    quint64 getConfig(const QString &) override { return 0; }
    quint64 setConfig(const QString &, const QVariant &) override { return 0; }
    void start();
    // true: blank the panel first and let the renderer acknowledge later
    // (faster, but the compositor's display-off then flashes the panel);
    // false (default): wait for the renderer before touching the panel.
    void setPanelFirstOff(bool enabled) { m_panelFirstOff = enabled; }

private:
    enum class Phase { Pending, Checking, RequestingGrant, Granted, Fault };

    struct WakeTiming {
        quint64 requestId = 0;
        qint64 physicalInputNs = 0;
        qint64 lifecycleRequestNs = 0;
        qint64 dispatchNs = 0;
        qint64 ackNs = 0;
        qint64 readbackNs = 0;
        qint64 firstFrameNs = 0;
        int panelOn = -1;
    };

private slots:
    void onFramePresented(qlonglong monotonicNs);

private:
    void checkPowerdOwner();
    void findLegacy();
    void findRenderer();
    void requestGrant();
    void ownerChanged(const QString &name, const QString &oldOwner,
                      const QString &newOwner);
    void recoverRendererOwner(const QString &reason);
    void recoverPowerdown(quint64 id, int attempt);
    void sendUpdate(
        quint64 id, bool on, quint64 displayGeneration, int attempt,
        bool panelDone = false);
    void noteOffLatency(const char *event, const QString &detail = QString());
    void scheduleUpdateRecovery();
    void probeUpdateRecovery();
    bool acquireAwakeHold(int timeoutMs);
    bool releaseAwakeHold();
    void fail(Phase phase, const QString &reason);
    void call(
        QDBusMessage request,
        std::function<void(const QDBusMessage &)> done,
        int replyDeadlineMs = 1000);

    PanelReadback m_readPanel;
    PanelControl m_controlPanel;
    QDBusConnection m_bus;
    const bool m_traceWake;
    const QString m_wakeLockDirectory;
    QTimer m_awakeRefreshTimer;
    QTimer m_updateRecoveryTimer;
    bool m_updateRecoverable = false;
    int m_updateRecoveryAttempt = 0;
    bool m_awakeHoldIssued = false;
    bool m_powerdownVerificationPending = false;
    bool m_offReadbackVerified = false;
    bool m_panelFirstOff = false;
    bool m_offRendererPending = false;
    QElapsedTimer m_offTimer;
    QDBusServiceWatcher *m_ownerWatcher = nullptr;
    QString m_rendererOwner;
    Phase m_phase = Phase::Pending;
    QString m_reason = QStringLiteral("renderer-handoff-pending");
    bool m_started = false;
    bool m_ownerPreflightComplete = false;
    quint64 m_nextRequest = 0;
    quint64 m_displayGeneration = 0;
    bool m_requestInFlight = false;
    WakeTiming m_wakeTiming;
    QJsonArray m_wakeHistory;
    quint64 m_pendingWakeReadback = 0;
    bool m_frameSignalConnected = false;
};

// A supplied native candidate is authoritative. There is no live backend swap
// or fallback to MCE after powerd selects it.
std::unique_ptr<DisplayBackend> selectDisplayBackend(
    std::unique_ptr<RendererDisplayBackend> candidate = nullptr,
    const QDBusConnection &legacyBus = QDBusConnection::systemBus());

#endif // RENDERDISPLAYBACKEND_H
