/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "syncservice.h"

#include <QDebug>
#include <QSysInfo>

namespace {

const QString kLinkChannel = QStringLiteral("link");
const QString kMicrocoreChannel = QStringLiteral("microcore");

// How long an instant sync keeps the watch awake. Past the 20 s the phone waits
// for an answer, so an app that is not done stays in reach.
constexpr int kTrafficMs = 30 * 1000;
// For a phone to say something after it connected or was told something.
constexpr int kReplyMs = 10 * 1000;
constexpr int kHealthMs = 15 * 60 * 1000;
// For the last words to reach a phone that listens only now and then. BlueZ
// does not tell when they have.
constexpr int kGoodbyeMs = 1500;

QString uuid(const char *number)
{
    return QStringLiteral("0000%1-0000-0000-0000-00a57e401d05")
        .arg(QLatin1String(number));
}

// BlueZ refuses all of these, subscribing included, until the connection is
// encrypted, which takes pairing. Writing without response is not offered: when
// it is, BlueZ 5.79 does not pass on our answer to a write with response either,
// and the phone waits for it in vain.
const QStringList kWrite{QStringLiteral("encrypt-write")};
const QStringList kNotify{QStringLiteral("encrypt-notify")};
const QStringList kRead{QStringLiteral("encrypt-read")};

} // namespace

SyncService::SyncService(const QDBusConnection &systemBus,
                         const QString &dataPath, HealthSource *health,
                         QObject *parent)
    : QObject(parent)
    , m_state(dataPath + QLatin1String("/state.json"))
    , m_link(&m_state, QSysInfo::machineHostName())
    , m_microcore(health, dataPath + QLatin1String("/microcore-inbox"))
    , m_server(systemBus)
    , m_bluez(systemBus, &m_server)
{
    m_server.addService(uuid("a001"));
    auto *control = m_control =
        m_server.addCharacteristic(uuid("a002"), kWrite + kNotify);
    auto *data = m_server.addCharacteristic(uuid("a003"), kWrite + kNotify);
    auto *watchState = m_server.addCharacteristic(uuid("a004"), kRead);
    attach(control, kMicrocoreChannel, [this](const QJsonObject &message) {
        m_microcore.receiveControl(message);
    });
    attach(data, kMicrocoreChannel, [this](const QJsonObject &message) {
        m_microcore.receiveData(message);
    });
    m_microcore.setPrivacy(
        [this] { return !m_bluez.hasOtherListener(m_phone); });
    connect(control, &GattCharacteristic::listenerChanged,
            this, &SyncService::announceHealthData);
    connect(&m_link, &LinkChannel::clockBusy,
            &m_microcore, &MicrocoreChannel::hold);
    watchState->setReader(
        [this](const GattCharacteristic::Request &request) {
        return accept(request);
    }, [this] { return m_microcore.watchState(); });
    connect(&m_microcore, &MicrocoreChannel::sendControl, this,
            [this, control](const QJsonObject &message) {
        send(control, message);
    });
    connect(&m_microcore, &MicrocoreChannel::sendData, this,
            [this, data](const QJsonObject &message) { send(data, message); });
    connect(&m_microcore, &MicrocoreChannel::completed, this,
            [this] { onCompleted(kMicrocoreChannel); });

    m_server.addService(uuid("b001"));
    attach(m_server.addCharacteristic(uuid("b002"), kWrite), kLinkChannel,
           [this](const QJsonObject &message) { m_link.receive(message); });
    auto *answers = m_answers = m_server.addCharacteristic(uuid("b003"), kNotify);
    connect(&m_link, &LinkChannel::send, this,
            [this, answers](const QJsonObject &message) {
        send(answers, message);
    });
    connect(&m_link, &LinkChannel::completed, this,
            [this] { onCompleted(kLinkChannel); });

    connect(&m_microcore, &MicrocoreChannel::acknowledged,
            this, [this] { m_healthConfirmed = true; });
    connect(&m_bluez, &BluezLink::devicePaired, this, &SyncService::onPaired);
    connect(&m_bluez, &BluezLink::maybeUnpaired,
            this, &SyncService::onMaybeUnpaired);
    connect(&m_bluez, &BluezLink::ready, this, &SyncService::onReady);
    connect(&m_bluez, &BluezLink::deviceDisconnected,
            this, &SyncService::onDisconnected);
    connect(&m_bluez, &BluezLink::deviceConnected,
            this, &SyncService::onConnected);
    connect(&m_bluez, &BluezLink::failed, this,
            [this] { report(QStringLiteral("failed")); });
}

void SyncService::setBattery(int percent)
{
    m_link.setBattery(percent);
    m_microcore.setBattery(percent);
}

void SyncService::start(const PowerdClient::Terms &terms)
{
    m_terms = terms;
    setBattery(terms.battery);
    m_link.setLive(terms.live);
    m_microcore.setLive(terms.live);
    // Someone asking for a sync may be setting up the other app: wait for it.
    m_tracker = new SessionTracker(
        isPairing() ? QSet<QString>()
        : m_terms.reason == QLatin1String("manual")
            ? QSet<QString>{kLinkChannel, kMicrocoreChannel}
            : m_state.channels(), this);
    SessionTracker::Timing timing = m_timing;
    if (isPairing()) {
        // powerd says when it is over.
        timing.silenceMs = timing.afterCompletionMs = timing.capMs =
            timing.limitMs;
        m_server.setAdvertisedName(QSysInfo::machineHostName());
    }
    m_tracker->setTiming(timing);
    connect(m_tracker, &SessionTracker::finished, this, &SyncService::finish);
    connect(&m_bluez, &BluezLink::deviceConnected,
            m_tracker, &SessionTracker::noteConnection);
    if (isInstant())
        stayAwake(kTrafficMs);
    else
        m_tracker->start();
    m_bluez.start();
}

void SyncService::onReady()
{
    if (!expectsPhone())
        finish(QStringLiteral("no_phone"));
    // Only someone at the watch can have a new phone to pair, and powerd lets it.
    // Bluetooth that is on for other things keeps its setting: headphones need
    // it to pair.
    else if (isPairing())
        m_bluez.publish(BluezLink::Pairing::Keep);
    else if (isInstant())
        m_bluez.publish(BluezLink::Pairing::Keep, true);
    else
        // Only someone at the watch may be setting up another app.
        m_bluez.publish(m_terms.opened ? BluezLink::Pairing::Off
                                       : BluezLink::Pairing::Keep,
                        m_terms.reason != QLatin1String("manual"));
}

bool SyncService::expectsPhone() const
{
    // Bluetooth may have come on for something else.
    return m_terms.reason != QLatin1String("bluetooth") ||
        !m_state.phones().isEmpty();
}

void SyncService::onMaybeUnpaired(const QString &address)
{
    if (!m_state.phones().contains(address))
        return;
    m_bluez.confirmUnpaired(address, [this, address] {
        qInfo() << "Sync: forgot a phone that is no longer paired";
        m_state.forgetPhone(address);
        if (!expectsPhone())
            finish(QStringLiteral("no_phone"));
    });
}

void SyncService::attach(GattCharacteristic *characteristic,
                         const QString &channel, Receiver receive)
{
    // Every characteristic puts its own messages together: the two apps of a
    // phone write at the same time.
    characteristic->setWriter(
        [this](const GattCharacteristic::Request &request) {
        return accept(request);
    }, [this, characteristic, channel, receive](const QByteArray &value) {
        // It asks for everything there is up to now.
        if (channel == kMicrocoreChannel && !m_tracker->isBusy(channel)) {
            m_healthAsked = m_healthPending;
            m_healthConfirmed = false;
        }
        m_tracker->noteTraffic(channel);
        stayAwake(kTrafficMs);
        const QJsonObject message = m_assemblers[characteristic].add(value);
        if (!message.isEmpty())
            receive(message);
    });
}

bool SyncService::accept(const GattCharacteristic::Request &request)
{
    if (m_finished || !m_tracker)
        return false;
    const QString address = m_bluez.address(request.device);
    // One forgotten by mistake has its pairing still, and does not pair again.
    if (m_newPhones.contains(request.device) ||
        (isPairing() && m_state.wasForgotten(address) &&
         m_bluez.isPaired(request.device)))
        m_state.addPhone(address);
    if (!m_state.phones().contains(address)) {
        qWarning() << "Sync: refused a phone that was not paired for this";
        return false;
    }
    if (m_phoneAddress.isEmpty()) {
        m_phoneAddress = address;
        qInfo() << "Sync: a phone connected, MTU" << request.mtu;
    }
    if (address != m_phoneAddress)
        return false;
    m_phone = request.device;
    m_mtu = request.mtu;
    return true;
}

void SyncService::send(GattCharacteristic *characteristic,
                       const QJsonObject &message)
{
    const QList<QByteArray> frames =
        Framer::encode(message, Framer::frameBytes(m_mtu));
    for (const QByteArray &frame : frames)
        characteristic->notify(frame);
}

void SyncService::stayAwake(int ms)
{
    if (!isInstant() || m_awake.remainingTime() > ms / 2)
        return;
    m_awake.setRemainingTime(ms);
    emit hold(ms);
}

void SyncService::noteHealthData(bool urgent)
{
    m_healthPending = true;
    m_healthAsked = false;
    m_healthUrgent = m_healthUrgent || urgent;
    announceHealthData();
}

// Tried again whenever something else happens, which costs no wakeup.
void SyncService::announceHealthData()
{
    if (!isInstant() || m_finished || !m_healthPending ||
        m_phone.isEmpty() || !m_control->hasListener() ||
        m_tracker->isBusy() || m_bluez.hasOtherListener(m_phone) ||
        (!m_healthUrgent && !m_healthTold.hasExpired()))
        return;
    m_healthUrgent = false;
    m_healthTold.setRemainingTime(kHealthMs);
    stayAwake(kReplyMs);
    m_microcore.announceData();
}

void SyncService::onPaired(const QString &device)
{
    if (!isPairing() || m_finished)
        return;
    m_newPhones.insert(device);
    m_state.addPhone(m_bluez.address(device));
}

void SyncService::onConnected(const QString &device)
{
    if (!m_terms.live)
        return;
    stayAwake(kReplyMs);
    // It may only listen, and is to be let go of in the end all the same.
    const QString address = m_bluez.address(device);
    if (m_state.phones().contains(address) &&
        (m_phoneAddress.isEmpty() || m_phoneAddress == address))
        m_phone = device;
    if (isInstant() && !m_finished && m_phone == device)
        emit searching(false);
}

void SyncService::onDisconnected(const QString &device)
{
    if (device != m_phone) {
        // It may have been in the way.
        announceHealthData();
        return;
    }
    m_tracker->noteDisconnection();
    m_phone.clear();
    // Make way for another phone.
    if (isPairing())
        m_phoneAddress.clear();
    // The kernel takes up to 2 s to advertise again, and only while awake.
    if (!m_finished)
        stayAwake(kReplyMs);
    if (!m_finished && isInstant())
        emit searching(true);
    if (m_goodbye.isActive())
        m_goodbye.start(0);
    m_mtu = 0;
    m_assemblers.clear();
    m_link.reset();
    m_microcore.reset();
}

void SyncService::onCompleted(const QString &channel)
{
    qInfo() << "Sync:" << channel << "is done";
    const bool isNew =
        m_state.noteCompleted(channel) || m_newPhones.contains(m_phone);
    m_tracker->noteCompleted(channel);
    if (channel == kMicrocoreChannel && m_healthAsked && m_healthConfirmed)
        m_healthPending = m_healthUrgent = false;
    // One app is set up at a time.
    if (isPairing() && isNew)
        m_tracker->expectNoMore();
    if (!isInstant() || m_tracker->isBusy())
        return;
    m_awake.setRemainingTime(0);
    emit synced(m_state.channels().values());
    announceHealthData();
}

void SyncService::finish(const QString &result)
{
    if (m_finished)
        return;
    m_finished = true;
    m_goodbye.setSingleShot(true);
    connect(&m_goodbye, &QTimer::timeout, this, [this, result] {
        m_bluez.close(m_terms.opened || m_terms.live ? m_phone : QString(),
                      [this, result] { report(result); });
    });
    if (!m_terms.live || m_phone.isEmpty() || !m_askLive) {
        m_goodbye.start(0);
        return;
    }
    m_askLive([this](bool live) {
        if (!live && !m_phone.isEmpty())
            sayGoodbye();
        else
            m_goodbye.start(0);
    });
}

// The phone would go on waiting for the watch to come back.
void SyncService::sayGoodbye()
{
    const QJsonObject message{{QStringLiteral("type"),
                               QStringLiteral("watch_state")},
                              {QStringLiteral("live"), false}};
    send(m_control, message);
    send(m_answers, message);
    m_goodbye.start(kGoodbyeMs);
}

void SyncService::report(const QString &result)
{
    m_finished = true;
    if (m_reported)
        return;
    m_reported = true;
    emit finished(result, m_state.channels().values());
}
