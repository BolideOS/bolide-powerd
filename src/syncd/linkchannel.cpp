/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "linkchannel.h"

#include "syncstate.h"

#include <QDebug>
#include <QElapsedTimer>

namespace {

constexpr int kVersion = 1;
// A message has at most 64 KB, so this bounds a set to 4 MB.
constexpr int kMaxPages = 64;
constexpr int kMaxItems = 5000;
// The phone waits 20 s for the answer.
constexpr int kSlowStoreMs = 5000;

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
    const QString type = message.value(kType).toString();
    if (m_working)
        sendAck(type, message.value(kDigest).toString(),
                QStringLiteral("busy"));
    else
        handle(type, message);
}

void LinkChannel::reset()
{
    // Who was waiting for whom, should a sync end half way.
    if (!m_last.isEmpty() && m_last != kSyncComplete)
        qWarning() << "Link: cut off after" << m_last << "set unfinished:"
                   << !m_incoming.isEmpty() << "answer due:" << m_working;
    m_last.clear();
    ++m_session;
    m_greeted = false;
    m_incoming.clear();
}

void LinkChannel::handle(const QString &type, const QJsonObject &message)
{
    if (type != kHello && type != kSyncComplete && !m_sinks.contains(type)) {
        qInfo() << "Link: ignoring an unknown message";
        return;
    }
    m_last = type;
    if (type == kHello) {
        handleHello(message);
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
    const quint64 session = m_session;
    const auto greet = [this, session] {
        m_working = false;
        emit clockBusy(false);
        if (session != m_session)
            return;
        QJsonObject ack{
            {kType, QStringLiteral("hello_ack")},
            {kVersionKey, kVersion},
            {QStringLiteral("name"), m_watchName},
            {QStringLiteral("battery"), m_battery},
            {QStringLiteral("digests"), m_state->digests()}};
        if (m_live)
            ack.insert(QStringLiteral("live"), true);
        emit send(ack);
    };
    m_working = true;
    emit clockBusy(true);
    if (m_setClock)
        m_setClock(static_cast<qint64>(
                       message.value(QStringLiteral("time_ms")).toDouble()),
                   message.value(QStringLiteral("tz")).toString(), greet);
    else
        greet();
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
    else if (incoming.items.size() + items.toArray().size() > kMaxItems)
        error = QStringLiteral("too_large");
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
    const quint64 session = m_session;
    const QString digest = incoming.digest;
    const int count = incoming.items.size();
    // Without a digest the phone sends the set again, so whatever happens from
    // here on, a crash included, is repaired by the next sync.
    if (!m_state->setDigest(set, QString())) {
        sendAck(set, digest, QStringLiteral("store_failed"));
        return;
    }
    m_working = true;
    QElapsedTimer taken;
    taken.start();
    m_sinks.value(set)->replace(
        incoming.items, [this, set, digest, session, count, taken](bool ok) {
        m_working = false;
        ok = ok && m_state->setDigest(set, digest);
        // Warnings are what the watch's journal keeps.
        const qint64 ms = taken.elapsed();
        (ok && ms <= kSlowStoreMs ? qInfo() : qWarning())
            << "Link:" << set << "items" << count << "stored" << ok
            << "in ms" << ms;
        if (session == m_session)
            sendAck(set, digest,
                    ok ? QString() : QStringLiteral("store_failed"));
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
