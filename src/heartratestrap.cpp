#include "heartratestrap.h"

#include "statefile.h"
#include "subsystemcontroller.h"

#include <QDBusArgument>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QDBusPendingCallWatcher>
#include <QDBusServiceWatcher>
#include <QDBusVariant>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSaveFile>

#include <limits>

namespace {

const QString kOwner = QStringLiteral("heart-rate-strap");
const QString kService = QStringLiteral("org.bluez");
const QString kRoot = QStringLiteral("/");
const QString kObjectManager =
    QStringLiteral("org.freedesktop.DBus.ObjectManager");
const QString kProperties = QStringLiteral("org.freedesktop.DBus.Properties");
const QString kAdapter = QStringLiteral("org.bluez.Adapter1");
const QString kDevice = QStringLiteral("org.bluez.Device1");
const QString kCharacteristic =
    QStringLiteral("org.bluez.GattCharacteristic1");
const QString kHeartRateService =
    QStringLiteral("0000180d-0000-1000-8000-00805f9b34fb");
const QString kMeasurementUuid =
    QStringLiteral("00002a37-0000-1000-8000-00805f9b34fb");

const int kCallTimeoutMs = 10000;
// For calls that must not be given up on: BlueZ answers them, or leaves the bus.
const int kNoTimeout = std::numeric_limits<int>::max();
// BlueZ waits for the strap to advertise before it gives up.
const int kConnectTimeoutMs = 45000;

const QString kNone = QStringLiteral("none");
const QString kIdle = QStringLiteral("idle");
const QString kStarting = QStringLiteral("starting");
const QString kSearching = QStringLiteral("searching");
const QString kConnecting = QStringLiteral("connecting");
const QString kConnected = QStringLiteral("connected");
const QString kUnavailable = QStringLiteral("unavailable");

// Upper case, or empty when it isn't an address.
QString normalAddress(const QString &address)
{
    static const QRegularExpression valid(
        QStringLiteral("^([0-9A-F]{2}:){5}[0-9A-F]{2}$"));
    const QString upper = address.trimmed().toUpper();
    return valid.match(upper).hasMatch() ? upper : QString();
}

bool isInProgress(const QDBusMessage &reply)
{
    return reply.errorName() == QLatin1String("org.bluez.Error.InProgress");
}

} // namespace

HeartRateStrap::HeartRateStrap(SubsystemController *subsystems,
                               const QString &settingsPath,
                               const QDBusConnection &bus, QObject *parent)
    : QObject(parent)
    , m_subsystems(subsystems)
    , m_settingsPath(settingsPath)
    , m_bus(bus)
    , m_watcher(new QDBusServiceWatcher(
          kService, m_bus,
          QDBusServiceWatcher::WatchForRegistration |
              QDBusServiceWatcher::WatchForUnregistration))
{
    qDBusRegisterMetaType<StrapInterfaces>();
    qDBusRegisterMetaType<StrapObjects>();

    for (QTimer *timer : {&m_checkTimer, &m_pauseTimer, &m_startTimer,
                          &m_searchTimer, &m_retryTimer, &m_readingTimer})
        timer->setSingleShot(true);
    setTiming(Timing());

    connect(&m_checkTimer, &QTimer::timeout, this, [this] {
        if (m_lastCheck.isEmpty())
            m_lastCheck = QStringLiteral("failed");
        advance();
        emit changed();
    });
    for (QTimer *timer : {&m_pauseTimer, &m_startTimer, &m_retryTimer})
        connect(timer, &QTimer::timeout, this, &HeartRateStrap::advance);
    connect(&m_searchTimer, &QTimer::timeout, this, [this] {
        stopSearch();
        retryLater();
    });
    connect(&m_readingTimer, &QTimer::timeout,
            this, &HeartRateStrap::onSilence);
    connect(m_watcher.get(), &QDBusServiceWatcher::serviceRegistered,
            this, [this] {
        if (m_following)
            load();
    });
    connect(m_watcher.get(), &QDBusServiceWatcher::serviceUnregistered,
            this, [this] {
        if (!m_following)
            return;
        forgetBluez();
        advance();
    });

    restore();
    m_status = m_address.isEmpty() ? kNone : kIdle;
}

// BlueZ ends our discovery and notifications when the bus connection closes.
HeartRateStrap::~HeartRateStrap() = default;

void HeartRateStrap::setTiming(const Timing &timing)
{
    m_timing = timing;
    m_checkTimer.setInterval(timing.checkMs);
    m_pauseTimer.setInterval(timing.pauseMs);
    m_startTimer.setInterval(timing.startMs);
    m_searchTimer.setInterval(timing.searchMs);
    m_readingTimer.setInterval(timing.readingMs);
}

bool HeartRateStrap::setStrap(const QString &address, const QString &name)
{
    const QString wantedAddress = normalAddress(address);
    if (wantedAddress.isEmpty() && !address.trimmed().isEmpty())
        return false;
    const QString wantedName = wantedAddress.isEmpty()
        ? QString() : name.simplified().left(64);
    if (wantedAddress != m_address || wantedName != m_name) {
        if (!save(wantedAddress, wantedName))
            return false;
        if (wantedAddress != m_address)
            release();
        m_address = wantedAddress;
        m_name = wantedName;
        m_lastCheck.clear();
    }
    if (m_address.isEmpty()) {
        m_checkTimer.stop();
        advance();
        emit changed();
        return true;
    }
    return check();
}

bool HeartRateStrap::check()
{
    if (m_address.isEmpty())
        return false;
    m_lastCheck = m_bpm > 0 ? QStringLiteral("ok") : QString();
    m_checkTimer.start();
    tryNow();
    emit changed();
    return true;
}

void HeartRateStrap::setWorkout(Workout workout)
{
    if (workout == m_workout)
        return;
    const Workout before = m_workout;
    m_workout = workout;
    if (workout == Workout::Paused && before == Workout::Running)
        m_pauseTimer.start();
    else
        m_pauseTimer.stop();
    if (workout == Workout::Running)
        tryNow();
    else
        advance();
}

QJsonObject HeartRateStrap::state() const
{
    return {
        {QStringLiteral("address"), m_address},
        {QStringLiteral("name"), m_name},
        {QStringLiteral("state"), m_status},
        {QStringLiteral("bpm"), m_bpm},
        {QStringLiteral("last_check"), m_lastCheck},
    };
}

int HeartRateStrap::parseMeasurement(const QByteArray &value)
{
    if (value.size() < 2)
        return 0;
    const quint8 flags = static_cast<quint8>(value.at(0));
    const bool wide = flags & 0x01;
    const bool reportsContact = flags & 0x04;
    const bool contact = flags & 0x02;
    if ((wide && value.size() < 3) || (reportsContact && !contact))
        return 0;
    int bpm = static_cast<quint8>(value.at(1));
    if (wide)
        bpm |= static_cast<quint8>(value.at(2)) << 8;
    return bpm >= 30 && bpm <= 240 ? bpm : 0;
}

bool HeartRateStrap::wanted() const
{
    return !m_address.isEmpty() &&
        (m_workout == Workout::Running || m_pauseTimer.isActive() ||
         m_checkTimer.isActive());
}

// Someone is waiting: don't sit out a delay meant for an absent strap.
void HeartRateStrap::tryNow()
{
    m_retryTimer.stop();
    m_retryMs = 0;
    advance();
}

void HeartRateStrap::advance()
{
    if (!wanted()) {
        release();
        return;
    }
    if (!m_following)
        follow();
    if (m_busy)
        return;

    const QString adapter = findObject(kAdapter);
    if (adapter.isEmpty()) {
        setStatus(m_startTimer.isActive() ? kStarting : kUnavailable);
        return;
    }
    if (m_retryTimer.isActive())
        return;
    if (!property(adapter, kAdapter, QStringLiteral("Powered")).toBool()) {
        setStatus(m_startTimer.isActive() ? kStarting : kUnavailable);
        call(adapter, kProperties, QStringLiteral("Set"),
             {kAdapter, QStringLiteral("Powered"),
              QVariant::fromValue(QDBusVariant(true))},
             kCallTimeoutMs, [this, adapter](bool ok, const QDBusMessage &) {
            if (ok)
                setProperty(adapter, kAdapter, QStringLiteral("Powered"));
            else
                retryLater();
        });
        return;
    }

    const QString device = findDevice();
    if (device.isEmpty()) {
        setStatus(kSearching);
        if (!m_searching)
            startSearch(adapter);
        return;
    }
    // Connecting while scanning fails on some controllers.
    if (m_searching)
        stopSearch();

    if (!property(device, kDevice, QStringLiteral("Connected")).toBool()) {
        m_notifying.clear();
        m_readingTimer.stop();
        setBpm(0);
        setStatus(kConnecting);
        call(device, kDevice, QStringLiteral("Connect"), {},
             kConnectTimeoutMs, [this, device](bool ok, const QDBusMessage &) {
            if (ok)
                setProperty(device, kDevice, QStringLiteral("Connected"));
            else
                retryLater();
        });
        return;
    }

    const QString measurement = findMeasurement(device);
    if (measurement.isEmpty()) {
        setStatus(kConnecting);
        // BlueZ lists every characteristic before it says it is done, so this
        // isn't a strap, or its service list was read wrong.
        if (property(device, kDevice,
                     QStringLiteral("ServicesResolved")).toBool())
            disconnectAndRetry(device);
        return;
    }
    if (m_notifying != measurement) {
        setStatus(kConnecting);
        // Set first: a reading can overtake the reply.
        m_notifying = measurement;
        m_readingTimer.start();
        call(measurement, kCharacteristic, QStringLiteral("StartNotify"), {},
             kCallTimeoutMs, [this](bool ok, const QDBusMessage &reply) {
            // BlueZ keeps a subscription across a lost link and then says so.
            if (ok || isInProgress(reply))
                return;
            m_notifying.clear();
            m_readingTimer.stop();
            retryLater();
        });
        return;
    }
    setStatus(kConnected);
}

void HeartRateStrap::follow()
{
    m_following = true;
    setStatus(kStarting);
    m_startTimer.start();
    subscribe(true);
    if (m_subsystems)
        m_subsystems->requestRequirements(
            kOwner, {QStringLiteral("bluetooth")},
            QStringLiteral("heart rate strap"));
    load();
}

void HeartRateStrap::release()
{
    if (m_following) {
        const QString device = findDevice();
        if (m_searching)
            stopSearch();
        // BlueZ would subscribe again whenever the strap comes back.
        send(m_notifying, kCharacteristic, QStringLiteral("StopNotify"));
        // Also ends a connection attempt.
        if (!device.isEmpty() &&
            (m_status == kConnecting ||
             property(device, kDevice, QStringLiteral("Connected")).toBool()))
            send(device, kDevice, QStringLiteral("Disconnect"));
        m_following = false;
        subscribe(false);
        forgetBluez();
        m_startTimer.stop();
        m_retryTimer.stop();
        m_retryMs = 0;
        if (m_subsystems)
            m_subsystems->clearRequirements(
                kOwner, QStringLiteral("heart rate strap not used"));
    }
    setStatus(m_address.isEmpty() ? kNone : kIdle);
}

void HeartRateStrap::load()
{
    forgetBluez();
    call(kRoot, kObjectManager, QStringLiteral("GetManagedObjects"), {},
         kNoTimeout, [this](bool ok, const QDBusMessage &reply) {
        // Not running yet: its arrival on the bus loads it again.
        if (!ok || reply.arguments().isEmpty())
            return;
        const StrapObjects objects =
            qdbus_cast<StrapObjects>(reply.arguments().constFirst());
        for (auto it = objects.constBegin(); it != objects.constEnd(); ++it)
            addObject(it.key().path(), it.value());
    });
}

void HeartRateStrap::forgetBluez()
{
    ++m_generation;
    m_busy = false;
    m_searching = false;
    m_searchTimer.stop();
    m_readingTimer.stop();
    m_objects.clear();
    m_notifying.clear();
    setBpm(0);
}

void HeartRateStrap::retryLater()
{
    m_retryMs = m_retryMs > 0
        ? qMin(m_retryMs * 2, m_timing.retryMaxMs) : m_timing.retryMinMs;
    m_retryTimer.start(m_retryMs);
}

void HeartRateStrap::startSearch(const QString &adapter)
{
    const QVariantMap filter{
        {QStringLiteral("UUIDs"), QStringList{kHeartRateService}},
        {QStringLiteral("Transport"), QStringLiteral("le")},
    };
    m_searching = true;
    m_searchTimer.start();
    call(adapter, kAdapter, QStringLiteral("SetDiscoveryFilter"), {filter},
         kCallTimeoutMs, [this, adapter](bool, const QDBusMessage &) {
        if (!m_searching)
            return;
        // A scan BlueZ refused to stop while it was still starting.
        const auto late = [this, adapter] {
            if (!m_searching)
                send(adapter, kAdapter, QStringLiteral("StopDiscovery"));
        };
        call(adapter, kAdapter, QStringLiteral("StartDiscovery"), {},
             kNoTimeout, [this, late](bool ok, const QDBusMessage &reply) {
            // In progress: such a scan of ours is still there.
            if (ok || isInProgress(reply)) {
                late();
                return;
            }
            m_searching = false;
            m_searchTimer.stop();
            retryLater();
        }, late);
    });
}

void HeartRateStrap::stopSearch()
{
    m_searching = false;
    m_searchTimer.stop();
    send(findObject(kAdapter), kAdapter, QStringLiteral("StopDiscovery"));
}

void HeartRateStrap::disconnectAndRetry(const QString &device)
{
    m_notifying.clear();
    m_readingTimer.stop();
    call(device, kDevice, QStringLiteral("Disconnect"), {}, kCallTimeoutMs,
         [this](bool, const QDBusMessage &) { retryLater(); });
}

// The link is up but nothing comes: start over.
void HeartRateStrap::onSilence()
{
    setBpm(0);
    const QString device = findDevice();
    if (m_busy || device.isEmpty()) {
        m_readingTimer.start();
        return;
    }
    setStatus(kConnecting);
    disconnectAndRetry(device);
}

void HeartRateStrap::onMeasurement(const QByteArray &value)
{
    m_readingTimer.start();
    m_retryMs = 0;
    const int bpm = parseMeasurement(value);
    if (bpm > 0)
        m_lastCheck = QStringLiteral("ok");
    setBpm(bpm);
    if (bpm > 0)
        emit reading(bpm, QDateTime::currentMSecsSinceEpoch());
}

void HeartRateStrap::setStatus(const QString &status)
{
    if (status == m_status)
        return;
    m_status = status;
    emit changed();
}

void HeartRateStrap::setBpm(int bpm)
{
    if (bpm == m_bpm)
        return;
    m_bpm = bpm;
    emit changed();
}

void HeartRateStrap::subscribe(bool on)
{
    const struct {
        QString path;
        QString interface;
        QString name;
        const char *slot;
    } signalList[] = {
        {QString(), kProperties, QStringLiteral("PropertiesChanged"),
         SLOT(onPropertiesChanged(QDBusMessage))},
        {kRoot, kObjectManager, QStringLiteral("InterfacesAdded"),
         SLOT(onInterfacesAdded(QDBusMessage))},
        {kRoot, kObjectManager, QStringLiteral("InterfacesRemoved"),
         SLOT(onInterfacesRemoved(QDBusMessage))},
    };
    for (const auto &entry : signalList) {
        const bool ok = on
            ? m_bus.connect(kService, entry.path, entry.interface, entry.name,
                            this, entry.slot)
            : m_bus.disconnect(kService, entry.path, entry.interface,
                               entry.name, this, entry.slot);
        if (!ok)
            qWarning() << "Heart rate strap: cannot"
                       << (on ? "follow" : "leave") << entry.name;
    }
}

void HeartRateStrap::onPropertiesChanged(const QDBusMessage &message)
{
    const QVariantList arguments = message.arguments();
    if (!m_following || arguments.size() < 2)
        return;
    const QString interface = arguments.at(0).toString();
    const QVariantMap properties =
        qdbus_cast<QVariantMap>(arguments.at(1));
    if (interface == kCharacteristic) {
        const auto value = properties.constFind(QStringLiteral("Value"));
        if (value != properties.constEnd() &&
            !m_notifying.isEmpty() && message.path() == m_notifying)
            onMeasurement(value->toByteArray());
        return;
    }
    const auto object = m_objects.find(message.path());
    if (object == m_objects.end() || !object->contains(interface))
        return;
    // Signal strength and the like change all the time while scanning.
    bool relevant = false;
    for (const QString &name : {QStringLiteral("Powered"),
                                QStringLiteral("Connected"),
                                QStringLiteral("ServicesResolved")}) {
        const auto value = properties.constFind(name);
        if (value == properties.constEnd())
            continue;
        (*object)[interface][name] = *value;
        relevant = true;
    }
    if (relevant)
        advance();
}

void HeartRateStrap::onInterfacesAdded(const QDBusMessage &message)
{
    const QVariantList arguments = message.arguments();
    if (!m_following || arguments.size() < 2)
        return;
    addObject(arguments.at(0).value<QDBusObjectPath>().path(),
              qdbus_cast<StrapInterfaces>(arguments.at(1)));
    advance();
}

void HeartRateStrap::onInterfacesRemoved(const QDBusMessage &message)
{
    const QVariantList arguments = message.arguments();
    if (!m_following || arguments.size() < 2)
        return;
    const QString path = arguments.at(0).value<QDBusObjectPath>().path();
    const auto object = m_objects.find(path);
    if (object == m_objects.end())
        return;
    for (const QString &interface : qdbus_cast<QStringList>(arguments.at(1)))
        object->remove(interface);
    if (object->isEmpty())
        m_objects.erase(object);
    if (path == m_notifying) {
        m_notifying.clear();
        m_readingTimer.stop();
        setBpm(0);
    }
    advance();
}

void HeartRateStrap::addObject(const QString &path,
                               const StrapInterfaces &interfaces)
{
    for (const QString &interface : {kAdapter, kDevice, kCharacteristic}) {
        const auto it = interfaces.constFind(interface);
        if (it != interfaces.constEnd())
            m_objects[path][interface] = *it;
    }
}

QString HeartRateStrap::findObject(const QString &interface) const
{
    for (auto it = m_objects.constBegin(); it != m_objects.constEnd(); ++it) {
        if (it->contains(interface))
            return it.key();
    }
    return QString();
}

QString HeartRateStrap::findDevice() const
{
    for (auto it = m_objects.constBegin(); it != m_objects.constEnd(); ++it) {
        if (it->value(kDevice).value(QStringLiteral("Address")).toString()
                .compare(m_address, Qt::CaseInsensitive) == 0)
            return it.key();
    }
    return QString();
}

QString HeartRateStrap::findMeasurement(const QString &device) const
{
    const QString prefix = device + QLatin1Char('/');
    for (auto it = m_objects.lowerBound(prefix);
         it != m_objects.constEnd() && it.key().startsWith(prefix); ++it) {
        if (it->value(kCharacteristic).value(QStringLiteral("UUID"))
                .toString().compare(kMeasurementUuid,
                                    Qt::CaseInsensitive) == 0)
            return it.key();
    }
    return QString();
}

QVariant HeartRateStrap::property(const QString &path,
                                  const QString &interface,
                                  const QString &name) const
{
    return m_objects.value(path).value(interface).value(name);
}

// A successful call says so before the property's own signal arrives.
void HeartRateStrap::setProperty(const QString &path,
                                 const QString &interface, const QString &name)
{
    const auto object = m_objects.find(path);
    if (object != m_objects.end() && object->contains(interface))
        (*object)[interface][name] = true;
}

void HeartRateStrap::call(const QString &path, const QString &interface,
                          const QString &method,
                          const QVariantList &arguments, int timeoutMs,
                          Done done, std::function<void()> late)
{
    QDBusMessage message =
        QDBusMessage::createMethodCall(kService, path, interface, method);
    message.setArguments(arguments);
    // powerd starts BlueZ with the Bluetooth subsystem, never the bus.
    message.setAutoStartService(false);
    m_busy = true;
    const quint64 generation = m_generation;
    auto *watcher = new QDBusPendingCallWatcher(
        m_bus.asyncCall(message, timeoutMs), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this, watcher, generation, method, done, late] {
        const QDBusMessage reply = watcher->reply();
        const bool ok = !watcher->isError();
        watcher->deleteLater();
        if (generation != m_generation) {
            if (ok && late)
                late();
            return;
        }
        if (!ok && m_objects.size() > 0)
            qInfo() << "Heart rate strap:" << method << "failed:"
                    << reply.errorName() << reply.errorMessage();
        m_busy = false;
        done(ok, reply);
        advance();
    });
}

void HeartRateStrap::send(const QString &path, const QString &interface,
                          const QString &method)
{
    if (path.isEmpty())
        return;
    QDBusMessage message =
        QDBusMessage::createMethodCall(kService, path, interface, method);
    message.setAutoStartService(false);
    m_bus.asyncCall(message, kCallTimeoutMs);
}

void HeartRateStrap::restore()
{
    QFile file(m_settingsPath);
    if (!file.open(QIODevice::ReadOnly))
        return;
    const QJsonObject saved =
        QJsonDocument::fromJson(file.readAll()).object();
    m_address = normalAddress(
        saved.value(QStringLiteral("address")).toString());
    if (!m_address.isEmpty())
        m_name = saved.value(QStringLiteral("name")).toString();
}

bool HeartRateStrap::save(const QString &address, const QString &name) const
{
    if (address.isEmpty())
        return !QFile::exists(m_settingsPath) || QFile::remove(m_settingsPath);
    QDir().mkpath(QFileInfo(m_settingsPath).absolutePath());
    QSaveFile file(m_settingsPath);
    const QByteArray json = QJsonDocument(QJsonObject{
        {QStringLiteral("address"), address},
        {QStringLiteral("name"), name},
    }).toJson(QJsonDocument::Compact);
    if (!openStateFile(file) || file.write(json) != json.size() ||
        !file.commit()) {
        qWarning() << "Heart rate strap not saved:" << file.errorString();
        return false;
    }
    return true;
}
