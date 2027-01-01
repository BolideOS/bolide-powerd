#include "phonesync.h"

#include "kernelwakelock.h"
#include "radiocontroller.h"
#include "statefile.h"
#include "subsystemcontroller.h"

#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QPointer>
#include <QSysInfo>

namespace {

const QString kBluetooth = QStringLiteral("bluetooth");
const QString kOwner = QStringLiteral("phone-sync");
const QByteArray kWakeLock = QByteArrayLiteral("bolide_phone_sync");
// Slack past the limit, so the lock never lapses before it.
constexpr int kWakeLockMarginMs = 2000;
// For an instant sync to start, before it holds on itself.
constexpr int kGreetingMs = 30 * 1000;
constexpr int kLongestHoldMs = 2 * 60 * 1000;
// Lets the last answer of a batch reach the phone.
constexpr int kSettleMs = 2000;
// An instant sync then waits until the watch is used.
constexpr int kMostFailures = 3;
constexpr int kProbes = 3;
const QString kInstant = QStringLiteral("instant");
const QString kManual = QStringLiteral("manual");
const QString kPairing = QStringLiteral("pairing");
const QString kSynced = QStringLiteral("synced");
const QString kNoPhone = QStringLiteral("no_phone");
const QString kFailed = QStringLiteral("failed");

const QString kPhoneKnown = QStringLiteral("phone_known");
const QString kApps = QStringLiteral("apps");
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
    connect(&m_limit, &QTimer::timeout, this, &PhoneSync::onLimit);
    m_pairing.setSingleShot(true);
    connect(&m_pairing, &QTimer::timeout, this,
            [this] { endPairing(kNoPhone); });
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
        if (isLive() && m_radios->syncSubsystem() == kBluetooth)
            m_radios->syncCompleted();
        if (m_stage != Stage::Idle || !m_subsystems->isActive(kBluetooth))
            return;
        request(QStringLiteral("scheduled"));
        // That window is this sync's too, and ends with it.
        m_opened = !m_radios->bleRequested();
    });
    connect(m_radios, &RadioController::bleSwitched, this, [this](bool on) {
        if (m_handingOver)
            return;
        m_switchedOff = !on;
        if (on)
            m_failures = 0;
        updateLive();
    });
    connect(m_radios, &RadioController::airplaneModeChanged,
            this, &PhoneSync::updateLive);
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
    if (m_radios->airplaneMode())
        return QStringLiteral("airplane");
    const bool pairing = reason == kPairing;
    if (pairing || reason == kManual)
        m_failures = 0;
    if (pairing) {
        if (m_pairing.isActive())
            return QStringLiteral("running");
        m_pairing.start(m_timing.pairingMs);
        if (m_stage != Stage::Idle) {
            stop(QString());
            emit changed();
            return QStringLiteral("started");
        }
    } else if (reason == kManual) {
        updateLive();
        // It is connected already, or waits for the phone.
        if (m_stage == Stage::Live)
            emit healthChanged(true);
    }
    return m_stage == Stage::Idle ? start(reason) : QStringLiteral("running");
}

QString PhoneSync::start(const QString &reason)
{
    m_opened = !m_subsystems->isRequiredByOther(kBluetooth, {kOwner});
    // Before Bluetooth is asked for, which may come up at once.
    m_reason = reason;
    enter(Stage::WaitingForBluetooth, m_timing.bluetoothMs);
    // When the user has just switched it on, it is also theirs to switch off.
    if (reason != kBluetooth && !m_subsystems->requestRequirements(
            kOwner, {kBluetooth}, QStringLiteral("phone sync"))) {
        if (m_stage != Stage::Idle)
            fail("Bluetooth was refused");
        return kFailed;
    }
    if (m_stage == Stage::WaitingForBluetooth &&
        m_subsystems->isActive(kBluetooth))
        startService();
    if (m_stage == Stage::Idle)
        return kFailed;
    emit changed();
    return m_opened ? QStringLiteral("started") : QStringLiteral("already_on");
}

// An empty result is not kept: nobody is to hear of this end.
void PhoneSync::stop(const QString &result)
{
    if (m_stage == Stage::Closing)
        return;
    if (m_stage != Stage::WaitingForBluetooth && m_service.stop)
        m_service.stop();
    end(result);
}

void PhoneSync::cancelPairing()
{
    if (m_pairing.isActive())
        endPairing(QString());
}

void PhoneSync::endPairing(const QString &result)
{
    m_pairing.stop();
    if (m_service.endPairing)
        m_service.endPairing();
    if (m_reason == kPairing && m_stage != Stage::Idle)
        stop(result);
    else
        emit changed();
}

void PhoneSync::setLive(bool wanted)
{
    if (wanted == m_live)
        return;
    m_live = wanted;
    m_switchedOff = false;
    m_failures = 0;
    updateLive();
}

void PhoneSync::setYield(const QString &why)
{
    if (why == m_yield)
        return;
    m_yield = why;
    updateLive();
}

void PhoneSync::wake()
{
    if (m_failures < kMostFailures)
        return;
    m_failures = kMostFailures - 1;
    updateLive();
}

QString PhoneSync::whyPaused() const
{
    return m_radios->airplaneMode() ? QStringLiteral("airplane")
        : m_switchedOff ? QStringLiteral("bluetooth_off")
        : !m_yield.isEmpty() ? m_yield
        : m_failures >= kMostFailures ? kFailed : QString();
}

// After anything that decides whether an instant sync may run.
void PhoneSync::updateLive()
{
    const bool can = canGoLive();
    m_radios->setInstant(can);
    if (can && m_stage == Stage::Idle)
        start(kInstant);
    else if (!can && isLive())
        stop(QString());
    emit changed();
}

bool PhoneSync::active() const
{
    switch (m_stage) {
    case Stage::Idle:
        return false;
    case Stage::Live:
        return m_limit.isActive();
    default:
        return true;
    }
}

bool PhoneSync::isLive() const
{
    return m_stage != Stage::Idle && m_reason == kInstant;
}

void PhoneSync::onLimit()
{
    switch (m_stage) {
    case Stage::Live:
        releaseWakeLock();
        emit changed();
        return;
    case Stage::Closing:
        qWarning() << "Phone sync: slow to end";
        // It may have reported and not ended. systemd kills it in this time.
        if (m_serviceRuns && !m_slowToStop) {
            m_slowToStop = true;
            if (m_service.stop)
                m_service.stop();
            enter(Stage::Closing, m_timing.closingMs);
        } else if (m_serviceRuns)
            serviceEnded();
        else
            close();
        return;
    default:
        break;
    }
    qWarning() << "Phone sync: no answer in time";
    stop(kFailed);
}

QJsonObject PhoneSync::begin(const QString &caller)
{
    if (m_stage != Stage::Starting)
        return {};
    if (isLive())
        enter(Stage::Live, kGreetingMs);
    else
        enter(Stage::Syncing, m_reason == kPairing
                  ? m_pairing.remainingTime() + m_timing.closingMs
                  : m_timing.syncMs);
    m_caller = caller;
    if (m_reason == kPairing && m_service.openPairing) {
        QPointer<PhoneSync> self(this);
        m_service.openPairing(m_pairing.remainingTime() / 1000, [self] {
            if (self && self->m_pairing.isActive())
                self->endPairing(kFailed);
        });
    }
    emit changed();
    return {{QStringLiteral("reason"), m_reason},
            {QStringLiteral("opened"), m_opened},
            {QStringLiteral("live"), canGoLive()}};
}

void PhoneSync::hold(int ms)
{
    if (m_stage != Stage::Live)
        return;
    const bool wasActive = active();
    enter(Stage::Live, qBound(1000, ms, kLongestHoldMs));
    if (!wasActive)
        emit changed();
}

void PhoneSync::noteHealthData(bool urgent)
{
    if (m_stage == Stage::Live)
        emit healthChanged(urgent);
}

bool PhoneSync::servedBy(const QString &caller) const
{
    return (m_stage == Stage::Syncing || m_stage == Stage::Live) &&
        caller == m_caller;
}

void PhoneSync::finish(const QString &caller, const QString &result,
                       const QStringList &apps)
{
    if (!servedBy(caller))
        return;
    static const QStringList results{
        kSynced, QStringLiteral("incomplete"), kNoPhone};
    m_apps = apps;
    m_phoneKnown = !apps.isEmpty();
    if (m_stage == Stage::Live && result == kSynced) {
        m_failures = 0;
        m_lastResult = result;
        m_lastMs = m_lastSyncedMs = QDateTime::currentMSecsSinceEpoch();
        enter(Stage::Live, kSettleMs);
        emit changed();
        return;
    }
    end(results.contains(result) && !isLive() ? result : kFailed);
}

QJsonObject PhoneSync::toJson() const
{
    const bool pairing = m_pairing.isActive();
    return {
        {QStringLiteral("active"), active()},
        // Why an instant sync cannot run now.
        {QStringLiteral("paused"), m_live ? whyPaused() : QString()},
        {QStringLiteral("airplane"), m_radios->airplaneMode()},
        {QStringLiteral("pairing"), pairing},
        // Bluetooth is still coming up for it.
        {QStringLiteral("starting"), m_stage == Stage::WaitingForBluetooth ||
                                         m_stage == Stage::Starting ||
                                         (pairing && m_reason != kPairing)},
        // What the phone shows when it looks for the watch.
        {QStringLiteral("name"), QSysInfo::machineHostName()},
        {kPhoneKnown, m_phoneKnown},
        {kApps, QJsonArray::fromStringList(m_apps)},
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
    for (const QJsonValue &app : root.value(kApps).toArray())
        m_apps.append(app.toString());
    m_lastResult = root.value(kLastResult).toString();
    m_lastMs = static_cast<qint64>(root.value(kLastMs).toDouble());
    m_lastSyncedMs =
        static_cast<qint64>(root.value(kLastSyncedMs).toDouble());
}

void PhoneSync::save() const
{
    QJsonObject root = toJson();
    for (const char *passing : {"active", "paused", "airplane", "pairing",
                                "starting", "name"})
        root.remove(QLatin1String(passing));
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
    m_serviceRuns = true;
    m_slowToStop = false;
    QPointer<PhoneSync> self(this);
    if (m_service.start)
        m_service.start([self, serial] {
            if (!self || serial != self->m_serial || !self->m_serviceRuns)
                return;
            if (self->m_stage == Stage::Closing) {
                self->serviceEnded();
                return;
            }
            self->m_serviceRuns = false;
            if (self->m_stage != Stage::Idle)
                self->fail("the sync service ended without a word");
        });
    emit changed();
}

void PhoneSync::fail(const char *why)
{
    qWarning() << "Phone sync:" << why;
    end(kFailed);
}

void PhoneSync::record(const QString &result)
{
    m_lastResult = result;
    m_lastMs = QDateTime::currentMSecsSinceEpoch();
    if (result == kSynced)
        m_lastSyncedMs = m_lastMs;
    save();
}

void PhoneSync::end(const QString &result)
{
    m_caller.clear();
    const bool live = isLive();
    enter(Stage::Closing, m_timing.closingMs);
    if (!result.isEmpty()) {
        record(result);
        // Warnings are what the watch's journal keeps.
        qWarning() << "Phone sync:" << m_reason << "sync ended," << result;
    }
    if (m_reason == kPairing && m_pairing.isActive())
        endPairing(QString());
    if (live && result == kFailed)
        ++m_failures;
    if (m_radios->syncSubsystem() == kBluetooth)
        m_radios->syncCompleted();
    m_failed = result == kFailed;
    if (!m_serviceRuns)
        serviceEnded();
}

void PhoneSync::serviceEnded()
{
    m_serviceRuns = false;
    enter(Stage::Closing, m_timing.closingMs);
    // After a failure the radio starts afresh as well.
    if (m_pairing.isActive() || (canGoLive() && !m_failed)) {
        close();
        return;
    }
    // The service has let go of the phone, unless it crashed. Where Bluetooth is
    // on for something else, only an instant sync ends the connection.
    if (!m_service.disconnect || !m_subsystems->isActive(kBluetooth) ||
        (!m_opened && !isLive() &&
         m_subsystems->isRequiredByOther(kBluetooth, {kOwner}))) {
        letGo();
        return;
    }
    const quint64 serial = ++m_serial;
    QPointer<PhoneSync> self(this);
    m_service.disconnect([self, serial] {
        if (self && serial == self->m_serial &&
            self->m_stage == Stage::Closing)
            self->letGo();
    });
}

// What is still connected is something else than the phone, such as headphones.
void PhoneSync::letGo()
{
    if (!m_probe || !m_subsystems->isActive(kBluetooth) ||
        m_subsystems->isRequiredByOther(kBluetooth, {kOwner}) ||
        (isLive() && m_switchedOff))
        releaseBluetooth(false);
    else
        probe(kProbes);
}

void PhoneSync::probe(int triesLeft)
{
    const quint64 serial = ++m_serial;
    QPointer<PhoneSync> self(this);
    m_probe([self, serial, triesLeft](HelperProbe::Activity activity) {
        const auto current = [self, serial] {
            return self && serial == self->m_serial &&
                self->m_stage == Stage::Closing;
        };
        if (!current())
            return;
        if (activity != HelperProbe::Activity::Unknown || triesLeft == 1)
            self->releaseBluetooth(activity == HelperProbe::Activity::Active);
        else
            QTimer::singleShot(self->m_timing.probeMs, self,
                               [self, current, triesLeft] {
                if (current())
                    self->probe(triesLeft - 1);
            });
    });
}

void PhoneSync::releaseBluetooth(bool inUse)
{
    // As if the user had asked for it: the idle shutdown takes over. It is not
    // the user's word for an instant sync, though.
    if (inUse) {
        m_handingOver = true;
        m_radios->startScheduledSync(kBluetooth);
        m_handingOver = false;
    }
    m_subsystems->requestRequirements(
        kOwner, {}, QStringLiteral("phone sync ended"));
    if (m_stage == Stage::Closing &&
        (!m_subsystems->isActive(kBluetooth) ||
         m_subsystems->isRequiredByOther(kBluetooth, {kOwner})))
        close();
}

void PhoneSync::close()
{
    // Not after every batch, for the sake of the flash.
    if (isLive())
        save();
    m_stage = Stage::Idle;
    m_limit.stop();
    emit finished();
    emit changed();
    releaseWakeLock();
    if (m_pairing.isActive() && !m_radios->airplaneMode())
        start(kPairing);
    else
        updateLive();
    // Kept for a sync that is not wanted any more.
    if (m_stage == Stage::Idle)
        m_subsystems->requestRequirements(
            kOwner, {}, QStringLiteral("phone sync ended"));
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
        if (cameUp && m_live)
            wake();
        else if (cameUp && m_phoneKnown)
            request(kBluetooth);
        break;
    case Stage::Starting:
    case Stage::Syncing:
    case Stage::Live:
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
