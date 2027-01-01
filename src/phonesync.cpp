#include "phonesync.h"

#include "kernelwakelock.h"
#include "radiocontroller.h"
#include "statefile.h"
#include "subsystemcontroller.h"

#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QPointer>

namespace {

const QString kBluetooth = QStringLiteral("bluetooth");
const QString kOwner = QStringLiteral("phone-sync");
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
        if (m_stage == Stage::Closing) {
            qWarning() << "Phone sync: Bluetooth is still on";
            close();
            return;
        }
        if (m_stage != Stage::WaitingForBluetooth && m_service.stop)
            m_service.stop();
        fail("no answer in time");
    });
    m_bluetoothUp = m_subsystems->isActive(kBluetooth);
    connect(m_subsystems, &SubsystemController::subsystemStateChanged, this,
            [this](const QString &subsystem, const QString &state,
                   const QString &) {
        if (subsystem == kBluetooth)
            onBluetoothState(state);
    });
    connect(m_subsystems, &SubsystemController::transitionFailed, this,
            [this](const QString &subsystem, const QString &) {
        if (subsystem == kBluetooth && m_stage == Stage::WaitingForBluetooth)
            fail("Bluetooth did not start");
    });
    // A power profile can open its own sync window.
    connect(m_radios, &RadioController::syncTriggered, this, [this] {
        if (active() || !m_subsystems->isActive(kBluetooth))
            return;
        request(QStringLiteral("scheduled"));
        // That window is this sync's too, and ends with it.
        m_opened = !m_radios->bleRequested();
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

void PhoneSync::setProbe(Probe probe)
{
    m_probe = std::move(probe);
}

void PhoneSync::setWakeLockDirectory(const QString &directory)
{
    m_wakeLockDirectory = directory;
}

QString PhoneSync::request(const QString &reason)
{
    if (active())
        return QStringLiteral("running");
    if (m_radios->airplaneMode())
        return QStringLiteral("airplane");
    m_opened = !m_subsystems->isRequiredByOther(kBluetooth, kOwner);
    // Before Bluetooth is asked for, which may come up at once.
    m_reason = reason;
    enter(Stage::WaitingForBluetooth, m_timing.bluetoothMs);
    // When the user has just switched it on, it is also theirs to switch off.
    if (reason != kBluetooth && !m_subsystems->requestRequirements(
            kOwner, {kBluetooth}, QStringLiteral("phone sync"))) {
        if (active())
            fail("Bluetooth was refused");
        return QStringLiteral("failed");
    }
    if (m_stage == Stage::WaitingForBluetooth &&
        m_subsystems->isActive(kBluetooth))
        startService();
    if (!active())
        return QStringLiteral("failed");
    emit changed();
    return m_opened ? QStringLiteral("started") : QStringLiteral("already_on");
}

QJsonObject PhoneSync::begin(const QString &caller)
{
    if (m_stage != Stage::Starting)
        return {};
    enter(Stage::Syncing, m_timing.syncMs);
    m_caller = caller;
    emit changed();
    return {{QStringLiteral("reason"), m_reason},
            {QStringLiteral("opened"), m_opened}};
}

bool PhoneSync::servedBy(const QString &caller) const
{
    return m_stage == Stage::Syncing && caller == m_caller;
}

void PhoneSync::finish(const QString &caller, const QString &result,
                       bool phoneKnown)
{
    if (!servedBy(caller))
        return;
    static const QStringList results{
        QStringLiteral("synced"), QStringLiteral("incomplete"),
        QStringLiteral("no_phone")};
    m_phoneKnown = phoneKnown;
    end(results.contains(result) ? result : QStringLiteral("failed"));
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

void PhoneSync::startService()
{
    enter(Stage::Starting, m_timing.beginMs);
    const quint64 serial = ++m_serial;
    QPointer<PhoneSync> self(this);
    if (m_service.start)
        m_service.start([self, serial] {
            if (self && serial == self->m_serial &&
                (self->m_stage == Stage::Starting ||
                 self->m_stage == Stage::Syncing))
                self->fail("the sync service ended without a word");
        });
    emit changed();
}

void PhoneSync::fail(const char *why)
{
    qWarning() << "Phone sync:" << why;
    end(QStringLiteral("failed"));
}

void PhoneSync::end(const QString &result)
{
    m_caller.clear();
    m_lastResult = result;
    m_lastMs = QDateTime::currentMSecsSinceEpoch();
    if (result == QLatin1String("synced"))
        m_lastSyncedMs = m_lastMs;
    save();
    // Warnings are what the watch's journal keeps.
    qWarning() << "Phone sync:" << m_reason << "sync ended," << result;

    enter(Stage::Closing, m_timing.closingMs);
    if (m_radios->syncSubsystem() == kBluetooth)
        m_radios->syncCompleted();
    if (!m_probe || !m_subsystems->isActive(kBluetooth) ||
        m_subsystems->isRequiredByOther(kBluetooth, kOwner)) {
        releaseBluetooth(false);
        return;
    }
    const quint64 serial = ++m_serial;
    QPointer<PhoneSync> self(this);
    m_probe([self, serial](HelperProbe::Activity activity) {
        if (self && serial == self->m_serial &&
            self->m_stage == Stage::Closing)
            self->releaseBluetooth(activity != HelperProbe::Activity::Idle);
    });
}

void PhoneSync::releaseBluetooth(bool inUse)
{
    // As if the user had asked for it: the idle shutdown takes over.
    if (inUse)
        m_radios->startScheduledSync(kBluetooth);
    m_subsystems->requestRequirements(
        kOwner, {}, QStringLiteral("phone sync ended"));
    if (m_stage == Stage::Closing &&
        (!m_subsystems->isActive(kBluetooth) ||
         m_subsystems->isRequiredByOther(kBluetooth, kOwner)))
        close();
}

void PhoneSync::close()
{
    m_stage = Stage::Idle;
    m_limit.stop();
    emit finished();
    emit changed();
    releaseWakeLock();
}

void PhoneSync::onBluetoothState(const QString &state)
{
    const bool up = state == QLatin1String("active");
    const bool cameUp = up && !m_bluetoothUp;
    m_bluetoothUp = up;
    switch (m_stage) {
    case Stage::WaitingForBluetooth:
        if (up)
            startService();
        break;
    case Stage::Idle:
        if (cameUp && m_phoneKnown)
            request(kBluetooth);
        break;
    case Stage::Starting:
    case Stage::Syncing:
        // The service stops along with Bluetooth.
        if (!up)
            fail("Bluetooth went off");
        break;
    case Stage::Closing:
        if (!up)
            close();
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
