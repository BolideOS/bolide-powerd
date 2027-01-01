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
    auto *control = m_server.addCharacteristic(uuid("a002"), kWrite + kNotify);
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
    connect(&m_link, &LinkChannel::clockBusy,
            &m_microcore, &MicrocoreChannel::hold);
    watchState->setReader([this] { return m_microcore.watchState(); });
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
    auto *answers = m_server.addCharacteristic(uuid("b003"), kNotify);
    connect(&m_link, &LinkChannel::send, this,
            [this, answers](const QJsonObject &message) {
        send(answers, message);
    });
    connect(&m_link, &LinkChannel::completed, this,
            [this] { onCompleted(kLinkChannel); });

    connect(&m_bluez, &BluezLink::ready, this, &SyncService::onReady);
    connect(&m_bluez, &BluezLink::deviceDisconnected,
            this, &SyncService::onDisconnected);
    connect(&m_bluez, &BluezLink::failed, this,
            [this] { report(QStringLiteral("failed")); });
}

void SyncService::start(const PowerdClient::Terms &terms)
{
    m_terms = terms;
    m_link.setBattery(terms.battery);
    m_microcore.setBattery(terms.battery);
    // Someone asking for a sync may be setting up another app: wait for it.
    m_tracker = new SessionTracker(
        m_terms.reason == QLatin1String("manual") ? QSet<QString>()
                                                  : m_state.channels(), this);
    m_tracker->setTiming(m_timing);
    connect(m_tracker, &SessionTracker::finished, this, &SyncService::finish);
    connect(&m_bluez, &BluezLink::deviceConnected,
            m_tracker, &SessionTracker::noteConnection);
    m_tracker->start();
    m_bluez.start();
}

void SyncService::onReady()
{
    const QStringList paired = m_bluez.pairedAddresses();
    QStringList unpaired;
    for (const QString &phone : m_state.phones()) {
        if (!paired.contains(phone))
            unpaired.append(phone);
    }
    m_state.forgetPhones(unpaired);
    // Bluetooth came on for something else, and there is no phone to expect.
    if (m_terms.reason == QLatin1String("bluetooth") &&
        m_state.phones().isEmpty())
        finish(QStringLiteral("no_phone"));
    // Only someone at the watch can have a new phone to pair. Bluetooth that is
    // on for other things keeps its setting: headphones need it to pair.
    else if (m_terms.reason == QLatin1String("manual"))
        m_bluez.publish(BluezLink::Pairing::On);
    else
        m_bluez.publish(m_terms.opened ? BluezLink::Pairing::Off
                                       : BluezLink::Pairing::Keep);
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
        m_tracker->noteTraffic(channel);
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
    if (m_phoneAddress.isEmpty()) {
        m_phoneAddress = address;
        qInfo() << "Sync: a phone connected, MTU" << request.mtu;
    }
    if (address.isEmpty() || address != m_phoneAddress)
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

void SyncService::onDisconnected(const QString &device)
{
    if (device != m_phone)
        return;
    m_tracker->noteDisconnection();
    m_phone.clear();
    m_mtu = 0;
    m_assemblers.clear();
    m_link.reset();
    m_microcore.reset();
}

void SyncService::onCompleted(const QString &channel)
{
    qInfo() << "Sync:" << channel << "is done";
    m_state.noteCompleted(channel, m_phoneAddress);
    m_tracker->noteCompleted(channel);
}

void SyncService::finish(const QString &result)
{
    if (m_finished)
        return;
    m_finished = true;
    m_bluez.close(m_terms.opened ? m_phone : QString(),
                  [this, result] { report(result); });
}

void SyncService::report(const QString &result)
{
    m_finished = true;
    if (m_reported)
        return;
    m_reported = true;
    emit finished(result, !m_state.phones().isEmpty());
}
