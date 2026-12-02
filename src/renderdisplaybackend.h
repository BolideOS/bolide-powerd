#ifndef RENDERDISPLAYBACKEND_H
#define RENDERDISPLAYBACKEND_H

#include "displaybackend.h"

#include <QDBusConnection>
#include <functional>
#include <memory>

class QDBusMessage;
class QDBusServiceWatcher;

class RendererDisplayBackend final : public DisplayBackend
{
public:
    using PanelReadback = std::function<QString()>;

    static std::unique_ptr<RendererDisplayBackend> prepareBeluga();
    RendererDisplayBackend(PanelReadback readPanel, QDBusConnection::BusType bus);
    ~RendererDisplayBackend() override;

    bool available() const override;
    bool supportsInputPolicy() const override { return false; }
    QString errorPrefix() const override { return QStringLiteral("renderer-"); }
    QString unavailableReason() const override;
    bool mayUseLegacy() const;

    quint64 queryDisplayState() override;
    quint64 requestDisplayState(const QString &state) override;
    quint64 getConfig(const QString &) override { return 0; }
    quint64 setConfig(const QString &, const QVariant &) override { return 0; }

private:
    enum class Phase { Checking, RequestingGrant, Granted, Unsupported, Fault };

    void start();
    void findRenderer();
    void requestGrant();
    void ownerChanged(const QString &name, const QString &oldOwner,
                      const QString &newOwner);
    void fail(Phase phase, const QString &reason);
    void call(QDBusMessage request, std::function<void(const QDBusMessage &)> done);

    PanelReadback m_readPanel;
    const QString m_connectionName;
    QDBusConnection m_bus;
    QDBusServiceWatcher *m_ownerWatcher = nullptr;
    QString m_rendererOwner;
    Phase m_phase = Phase::Checking;
    QString m_reason = QStringLiteral("renderer-handoff-pending");
    quint64 m_nextRequest = 0;
    bool m_requestInFlight = false;
};

// For a preflighted boot-time candidate only. Never fall back after a grant
// may have been made. There is no live backend swap.
std::unique_ptr<DisplayBackend> selectDisplayBackend(
    std::unique_ptr<RendererDisplayBackend> candidate = nullptr,
    const QDBusConnection &legacyBus = QDBusConnection::systemBus());

#endif // RENDERDISPLAYBACKEND_H
