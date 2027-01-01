/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "linkchannel.h"

#include "syncstate.h"

#include <QDebug>

namespace {

constexpr int kVersion = 1;
// Pages are at most 32 KB, so this bounds a set to 4 MB.
constexpr int kMaxPages = 128;

const QString kType = QStringLiteral("type");
const QString kVersionKey = QStringLiteral("v");
const QString kDigest = QStringLiteral("digest");
const QString kHello = QStringLiteral("hello");
const QString kSyncComplete = QStringLiteral("sync_complete");

} // namespace

LinkChannel::LinkChannel(SyncState *state, const QString &watchName,
                         QObject *parent)
    : QObject(parent)
    , m_state(state)
    , m_watchName(watchName)
{
}

void LinkChannel::setSink(const QString &set, SnapshotSink *sink)
{
    m_sinks.insert(set, sink);
}

void LinkChannel::receive(const QJsonObject &message)
{
    m_queue.enqueue(message);
    handleNext();
}

void LinkChannel::reset()
{
    ++m_session;
    m_greeted = false;
    m_incoming.clear();
    m_queue.clear();
}

void LinkChannel::handleNext()
{
    while (!m_storing && !m_queue.isEmpty()) {
        const QJsonObject message = m_queue.dequeue();
        handle(message.value(kType).toString(), message);
    }
}

void LinkChannel::handle(const QString &type, const QJsonObject &message)
{
    if (type == kHello) {
        handleHello(message);
    } else if (type != kSyncComplete && !m_sinks.contains(type)) {
        qInfo() << "Link: ignoring an unknown message";
    } else if (!m_greeted) {
        sendAck(type, message.value(kDigest).toString(),
                QStringLiteral("hello_expected"));
    } else if (type == kSyncComplete) {
        sendAck(type, QString());
        emit completed();
    } else {
        handleSet(type, message);
    }
}

void LinkChannel::handleHello(const QJsonObject &message)
{
    m_incoming.clear();
    m_greeted = message.value(kVersionKey).toInt() == kVersion;
    if (!m_greeted) {
        qWarning() << "Link: the phone speaks another version";
        sendAck(kHello, QString(), QStringLiteral("unsupported_version"));
        return;
    }
    const qint64 timeMs = static_cast<qint64>(
        message.value(QStringLiteral("time_ms")).toDouble());
    if (m_setClock && timeMs > 0)
        m_setClock(timeMs, message.value(QStringLiteral("tz")).toString());
    emit send({
        {kType, QStringLiteral("hello_ack")},
        {kVersionKey, kVersion},
        {QStringLiteral("name"), m_watchName},
        {QStringLiteral("battery"), m_battery},
        {QStringLiteral("digests"), m_state->digests()}});
}

void LinkChannel::handleSet(const QString &set, const QJsonObject &message)
{
    const QString digest = message.value(kDigest).toString();
    const int page = message.value(QStringLiteral("page")).toInt(0);
    const int pages = message.value(QStringLiteral("pages")).toInt(1);
    const QJsonValue items = message.value(QStringLiteral("items"));
    if (page == 0) {
        Incoming incoming;
        incoming.digest = digest;
        incoming.pages = pages;
        m_incoming.insert(set, incoming);
    } else if (!m_incoming.contains(set)) {
        // The rest of a set that was refused already.
        return;
    }

    Incoming &incoming = m_incoming[set];
    QString error;
    if (digest.isEmpty() || !items.isArray() || pages < 1 || pages > kMaxPages)
        error = QStringLiteral("bad_message");
    else if (page != incoming.nextPage || pages != incoming.pages ||
             digest != incoming.digest)
        error = QStringLiteral("page_order");
    if (!error.isEmpty()) {
        m_incoming.remove(set);
        sendAck(set, digest, error);
        return;
    }
    const QJsonArray newItems = items.toArray();
    for (const QJsonValue &item : newItems)
        incoming.items.append(item);
    ++incoming.nextPage;
    if (incoming.nextPage == incoming.pages)
        store(set, m_incoming.take(set));
}

void LinkChannel::store(const QString &set, const Incoming &incoming)
{
    m_storing = true;
    const quint64 session = m_session;
    const QString digest = incoming.digest;
    const int count = incoming.items.size();
    // A failed store may have changed part of it.
    m_state->setDigest(set, QString());
    m_sinks.value(set)->replace(
        incoming.items, [this, set, digest, session, count](bool ok) {
        m_storing = false;
        ok = ok && m_state->setDigest(set, digest);
        qInfo() << "Link:" << set << "items" << count << "stored" << ok;
        if (session == m_session)
            sendAck(set, digest,
                    ok ? QString() : QStringLiteral("store_failed"));
        handleNext();
    });
}

void LinkChannel::sendAck(const QString &of, const QString &digest,
                          const QString &error)
{
    QJsonObject ack{
        {kType, QStringLiteral("ack")},
        {QStringLiteral("of"), of},
        {QStringLiteral("ok"), error.isEmpty()}};
    if (!digest.isEmpty())
        ack.insert(kDigest, digest);
    if (!error.isEmpty())
        ack.insert(QStringLiteral("error"), error);
    emit send(ack);
}
