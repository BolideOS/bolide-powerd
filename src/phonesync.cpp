#include "phonesync.h"

#include "kernelwakelock.h"
#include "radiocontroller.h"
#include "statefile.h"
#include "subsystemcontroller.h"

#include <QDBusConnection>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QJsonDocument>

namespace {

const QString kBluetooth = QStringLiteral("bluetooth");
const QByteArray kWakeLock = QByteArrayLiteral("bolide_phone_sync");
// Slack past the limit, so the lock never lapses before it.
constexpr int kWakeLockMarginMs = 2000;

const QString kPhoneKnown = QStringLiteral("phone_known");
const QString kLastResult = QStringLiteral("last_result");
const QString kLastMs = QStringLiteral("last_ms");
const QString kLastSyncedMs = QStringLiteral("last_synced_ms");

} // namespace

PhoneSync::PhoneSync(RadioController *radios, SubsystemController *subsystems,
                     const QString &statePath, QObject *parent)
    : QObject(parent)
    , m_radios(radios)
    , m_subsystems(subsystems)
    , m_statePath(statePath)
{
    load();
    m_limit.setSingleShot(true);
    connect(&m_limit, &QTimer::timeout, this, [this] {
        qWarning() << "Phone sync: no answer in time, giving up";
        if (m_stage != Stage::WaitingForBluetooth && m_service)
            m_service(QStringLiteral("stop"));
        end(QStringLiteral("failed"));
    });
    m_watcher.setWatchMode(QDBusServiceWatcher::WatchForUnregistration);
    connect(&m_watcher, &QDBusServiceWatcher::serviceUnregistered, this,
            [this] {
        if (active())
            end(QStringLiteral("failed"));
    });
    connect(m_subsystems, &SubsystemController::subsystemStateChanged, this,
            [this](const QString &subsystem, const QString &state,
                   const QString &) {
        if (subsystem == kBluetooth)
            onBluetoothState(state);
    });
    // A power profile can open its own sync window.
    connect(m_radios, &RadioController::syncTriggered, this, [this] {
        if (!active() && m_subsystems->isActive(kBluetooth))
            startService(QStringLiteral("scheduled"));
    });
}

PhoneSync::~PhoneSync()
{
    releaseWakeLock();
}

void PhoneSync::setService(Service service)
{
    m_service = std::move(service);
}

void PhoneSync::setTiming(const Timing &timing)
{
    m_timing = timing;
}

void PhoneSync::setBusConnection(const QDBusConnection &bus)
{
    m_watcher.setConnection(bus);
}

void PhoneSync::setBusyGuard(std::function<bool()> busy)
{
    m_busy = std::move(busy);
}

void PhoneSync::setWakeLockDirectory(const QString &directory)
{
    m_wakeLockDirectory = directory;
}

QString PhoneSync::request(const QString &reason)
{
    if (active())
        return QStringLiteral("running");
    // Before Bluetooth is asked for, which may come up at once.
    enter(Stage::WaitingForBluetooth, m_timing.bluetoothMs);
    m_reason = reason;
    const QString result = m_radios->startScheduledSync(kBluetooth);
    if (result != QLatin1String("started") &&
        result != QLatin1String("already_on")) {
        end(QStringLiteral("failed"));
        return result;
    }
    if (m_stage == Stage::WaitingForBluetooth &&
        m_subsystems->isActive(kBluetooth))
        startService(reason);
    emit changed();
    return result;
}

QJsonObject PhoneSync::begin(const QString &caller)
{
    // Started by hand, or powerd was restarted under it.
    if (!active())
        m_reason = QStringLiteral("manual");
    enter(Stage::Syncing, m_timing.syncMs);
    m_watcher.setWatchedServices({caller});
    emit changed();
    return {{QStringLiteral("reason"), m_reason}};
}

void PhoneSync::finish(const QString &result, bool phoneKnown)
{
    if (m_stage != Stage::Syncing)
        return;
    m_phoneKnown = phoneKnown;
    end(result);
}

QJsonObject PhoneSync::toJson() const
{
    return {
        {QStringLiteral("active"), active()},
        {kPhoneKnown, m_phoneKnown},
        {kLastResult, m_lastResult},
        {kLastMs, static_cast<double>(m_lastMs)},
        {kLastSyncedMs, static_cast<double>(m_lastSyncedMs)},
    };
}

void PhoneSync::load()
{
    QFile file(m_statePath);
    if (!file.open(QIODevice::ReadOnly))
        return;
    const QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
    m_phoneKnown = root.value(kPhoneKnown).toBool();
    m_lastResult = root.value(kLastResult).toString();
    m_lastMs = static_cast<qint64>(root.value(kLastMs).toDouble());
    m_lastSyncedMs =
        static_cast<qint64>(root.value(kLastSyncedMs).toDouble());
}

void PhoneSync::save() const
{
    QJsonObject root = toJson();
    root.remove(QStringLiteral("active"));
    QDir().mkpath(QFileInfo(m_statePath).absolutePath());
    QSaveFile file(m_statePath);
    if (openStateFile(file))
        file.write(QJsonDocument(root).toJson(QJsonDocument::Compact));
    if (!file.commit())
        qWarning() << "Phone sync: cannot save" << m_statePath
                   << file.errorString();
}

void PhoneSync::enter(Stage stage, int limitMs)
{
    m_stage = stage;
    m_limit.start(limitMs);
    holdWakeLock(limitMs);
}

void PhoneSync::startService(const QString &reason)
{
    m_reason = reason;
    enter(Stage::Starting, m_timing.beginMs);
    if (m_service)
        m_service(QStringLiteral("start"));
    emit changed();
}

void PhoneSync::end(const QString &result)
{
    m_stage = Stage::Idle;
    m_limit.stop();
    m_watcher.setWatchedServices({});
    m_lastResult = result;
    m_lastMs = QDateTime::currentMSecsSinceEpoch();
    if (result == QLatin1String("synced"))
        m_lastSyncedMs = m_lastMs;
    save();
    // Warnings are what the watch's journal keeps.
    qWarning() << "Phone sync:" << m_reason << "sync ended," << result;

    m_radios->syncCompleted();
    if (!m_busy || !m_busy())
        m_radios->endScheduledSync(kBluetooth);
    emit finished();
    emit changed();
    releaseWakeLock();
}

void PhoneSync::onBluetoothState(const QString &state)
{
    const bool up = state == QLatin1String("active");
    switch (m_stage) {
    case Stage::WaitingForBluetooth:
        if (up)
            startService(m_reason);
        break;
    case Stage::Idle:
        if (up && m_phoneKnown)
            startService(QStringLiteral("bluetooth"));
        break;
    case Stage::Starting:
    case Stage::Syncing:
        // The service stops along with Bluetooth.
        if (!up)
            end(QStringLiteral("failed"));
        break;
    }
}

void PhoneSync::holdWakeLock(int ms)
{
    if (m_wakeLockDirectory.isEmpty())
        return;
    QString error;
    if (KernelWakeLock::acquire(m_wakeLockDirectory, kWakeLock,
                                ms + kWakeLockMarginMs, &error))
        m_wakeLockHeld = true;
    else
        qWarning().noquote() << "Phone sync wake-lock acquire failed:" << error;
}

void PhoneSync::releaseWakeLock()
{
    if (!m_wakeLockHeld)
        return;
    m_wakeLockHeld = false;
    QString error;
    if (!KernelWakeLock::release(m_wakeLockDirectory, kWakeLock, &error))
        qWarning().noquote() << "Phone sync wake-lock release failed:" << error;
}
