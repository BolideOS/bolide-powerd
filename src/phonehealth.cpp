/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "phonehealth.h"
#include "healthstore.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDebug>
#include <QJsonArray>
#include <QJsonDocument>

namespace {

QJsonObject emptyResponse(const QString &type, const QString &itemsKey)
{
    return QJsonObject{
        {QStringLiteral("type"), type},
        {itemsKey, QJsonArray()}};
}

constexpr int kMaxHrSamples = 5000;

qint64 timestampOf(const QJsonValue &sample)
{
    return sample.toObject().value(QStringLiteral("ts"))
        .toVariant().toLongLong();
}

} // namespace

PhoneHealth::PhoneHealth(HealthStore *store)
    : m_store(store)
{
}

QJsonObject PhoneHealth::request(const QString &category, qint64 sinceMs)
{
    // Use the stored sync watermark as a floor so we never re-send
    // data the phone has already acknowledged.
    if (m_store) {
        if (!m_store->isOpen()) m_store->open();
        qint64 watermark = m_store->syncWatermark(category);
        if (watermark > sinceMs) sinceMs = watermark;
        // Except rows stored late: the phone's mark is past them already.
        const qint64 backfill = m_store->syncBackfill(category);
        if (backfill > 0 && backfill < sinceMs) sinceMs = backfill;
        // Steps go out as totals of whole days.
        if (category == QLatin1String("steps") && sinceMs > 0) {
            if (watermark > 0 && watermark < sinceMs) sinceMs = watermark;
            sinceMs = QDateTime::fromMSecsSinceEpoch(sinceMs).date()
                          .startOfDay().toMSecsSinceEpoch();
        }
    }

    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    // A full response ends at its last row rather than at now.
    qint64 toMs = nowMs;
    QJsonObject resp;
    QString itemsKey;
    if (category == QLatin1String("hr")) {
        resp = buildHrResponse(sinceMs, toMs);
        itemsKey = QStringLiteral("samples");
    } else if (category == QLatin1String("steps")) {
        resp = buildStepsResponse(sinceMs, toMs);
        itemsKey = QStringLiteral("days");
    } else if (category == QLatin1String("sleep")) {
        // Sleep and manual measurements belong to bolide-fitness. The phone
        // accepts an empty reply.
        resp = emptyResponse(QStringLiteral("data_sleep"),
                             QStringLiteral("nights"));
        itemsKey = QStringLiteral("nights");
    } else if (category == QLatin1String("measurements")) {
        resp = emptyResponse(QStringLiteral("data_measurements"),
                             QStringLiteral("entries"));
        itemsKey = QStringLiteral("entries");
    } else if (category == QLatin1String("workout_sessions")) {
        resp = buildWorkoutSessionsResponse(sinceMs, toMs);
        itemsKey = QStringLiteral("sessions");
    } else {
        return {};
    }

    const QString rangeId =
        registerSyncRange(category, sinceMs, toMs, resp);
    m_pendingSyncRanges[rangeId].truncated = toMs < nowMs;
    const SyncRange range = m_pendingSyncRanges.value(rangeId);
    resp[QStringLiteral("category")] = category;
    resp[QStringLiteral("range_id")] = rangeId;
    resp[QStringLiteral("from_ms")] = static_cast<double>(range.fromMs);
    resp[QStringLiteral("to_ms")] = static_cast<double>(range.toMs);
    resp[QStringLiteral("item_count")] = resp.value(itemsKey).toArray().size();
    resp[QStringLiteral("checksum")] = range.checksum;
    return resp;
}

QString PhoneHealth::registerSyncRange(
    const QString &category, qint64 fromMs, qint64 toMs,
    const QJsonObject &response)
{
    const QByteArray payload =
        QJsonDocument(response).toJson(QJsonDocument::Compact);
    const QString checksum = QString::fromLatin1(
        QCryptographicHash::hash(
            payload, QCryptographicHash::Sha256).toHex());
    const QString rangeId = QString::fromLatin1(
        QCryptographicHash::hash(
            (category + QLatin1Char('|') +
             QString::number(fromMs) + QLatin1Char('|') +
             QString::number(toMs) + QLatin1Char('|') +
             checksum).toUtf8(),
            QCryptographicHash::Sha256).toHex().left(32));
    SyncRange range;
    range.category = category;
    range.fromMs = fromMs;
    range.toMs = toMs;
    range.checksum = checksum;
    range.issuedAtMs = QDateTime::currentMSecsSinceEpoch();
    m_pendingSyncRanges[rangeId] = range;

    const qint64 cutoff =
        range.issuedAtMs - 15 * 60 * 1000;
    for (auto it = m_pendingSyncRanges.begin();
         it != m_pendingSyncRanges.end();) {
        if (it->issuedAtMs < cutoff)
            it = m_pendingSyncRanges.erase(it);
        else
            ++it;
    }
    while (m_pendingSyncRanges.size() > 32)
        m_pendingSyncRanges.erase(m_pendingSyncRanges.begin());
    return rangeId;
}

bool PhoneHealth::acknowledge(const QJsonObject &msg)
{
    const QString category = msg.value(QStringLiteral("category")).toString();
    const QString rangeId =
        msg.value(QStringLiteral("range_id")).toString();
    const QString checksum =
        msg.value(QStringLiteral("checksum")).toString();
    if (rangeId.isEmpty()) {
        // The current phone app acknowledges a category without naming the
        // range: take it as the last response sent for that category.
        QString latest;
        for (auto it = m_pendingSyncRanges.constBegin();
             it != m_pendingSyncRanges.constEnd(); ++it) {
            if (it->category == category &&
                (latest.isEmpty() || it->issuedAtMs >
                     m_pendingSyncRanges.value(latest).issuedAtMs)) {
                latest = it.key();
            }
        }
        if (!latest.isEmpty() && m_store &&
            (m_store->isOpen() || m_store->open())) {
            settleBackfill(m_pendingSyncRanges.take(latest));
            return true;
        }
        return false;
    }
    auto pending = m_pendingSyncRanges.constFind(rangeId);
    if (pending == m_pendingSyncRanges.constEnd()) {
        qWarning() << "Phone health: ignoring ACK for unknown range";
        return false;
    }
    const qint64 acknowledgedTo =
        msg.value(QStringLiteral("to_ms")).toVariant().toLongLong();
    if (category != pending->category ||
        checksum != pending->checksum ||
        acknowledgedTo != pending->toMs) {
        qWarning() << "Phone health: ignoring mismatched ACK range";
        return false;
    }
    if (!m_store) {
        qWarning() << "Phone health: ACK matched but store unavailable";
        return false;
    }
    if (!m_store->isOpen() && !m_store->open()) {
        qWarning() << "Phone health: ACK watermark persistence failed";
        return false;
    }
    if (!m_store->setSyncWatermark(category, pending->toMs)) {
        qWarning() << "Phone health: ACK watermark commit failed";
        return false;
    }
    qInfo() << "Phone health: watermark" << category
            << "->" << pending->toMs;
    settleBackfill(*pending);
    m_pendingSyncRanges.remove(rangeId);
    return true;
}

void PhoneHealth::settleBackfill(const SyncRange &range)
{
    m_store->clearSyncBackfill(
        range.category, range.fromMs, range.issuedAtMs);
    if (range.truncated)
        m_store->noteSyncBackfill(range.category, range.toMs);
}

// ─── DB-backed response builders ───────────────────────────────────────────
//
// These ONLY READ from HealthStore. They never touch SensorController.
// If HealthMonitor hasn't written any samples because the active profile
// disables that metric, the response is legitimately empty — the phone
// should accept that as "no data in the requested window".

QJsonObject PhoneHealth::buildHrResponse(
    qint64 sinceMs, qint64 &toMs) const
{
    QJsonArray samples;
    if (m_store && m_store->isOpen()) {
        const qint64 fromMs = (sinceMs > 0) ? sinceMs : toMs - qint64(7) * 86400 * 1000;
        const QString metric = QStringLiteral("hr");
        // Cap the samples per sync to keep BLE transfer bounded.
        QJsonArray raw = m_store->querySamples(metric, fromMs, toMs,
                                               kMaxHrSamples);
        if (raw.size() >= kMaxHrSamples) {
            // The phone knows samples by their time, in seconds, and skips
            // what it has: the last second sent must be in here completely.
            const qint64 secondMs = timestampOf(raw.last()) / 1000 * 1000;
            while (!raw.isEmpty() && timestampOf(raw.last()) >= secondMs)
                raw.removeLast();
            const QJsonArray lastSecond = m_store->querySamples(
                metric, secondMs, secondMs + 999, kMaxHrSamples);
            for (const QJsonValue &sample : lastSecond)
                raw.append(sample);
            toMs = timestampOf(raw.last());
        }
        for (const auto &v : qAsConst(raw)) {
            samples.append(QJsonObject{
                {QStringLiteral("t"),
                 QDateTime::fromMSecsSinceEpoch(timestampOf(v))
                     .toUTC().toString(Qt::ISODate)},
                {QStringLiteral("v"),
                 v.toObject().value(QStringLiteral("value")).toDouble()}});
        }
    }
    return QJsonObject{
        {QStringLiteral("type"),    QStringLiteral("data_hr")},
        {QStringLiteral("samples"), samples}};
}

QJsonObject PhoneHealth::buildStepsResponse(
    qint64 sinceMs, qint64 toMs) const
{
    // The phone replaces a day's total with the one sent, so each is complete.
    QJsonArray days;
    if (m_store && m_store->isOpen())
        days = m_store->dailySteps(
            sinceMs > 0 ? sinceMs : toMs - qint64(30) * 86400 * 1000);
    return QJsonObject{
        {QStringLiteral("type"), QStringLiteral("data_steps")},
        {QStringLiteral("days"), days}};
}

QJsonObject PhoneHealth::buildWorkoutSessionsResponse(
    qint64 sinceMs, qint64 toMs) const
{
    QJsonArray sessions;
    if (m_store && m_store->isOpen()) {
        const QJsonArray recent = m_store->recentWorkouts(500);
        for (const QJsonValue &value : recent) {
            const QJsonObject session = value.toObject();
            const qint64 endMs = session.value(
                QStringLiteral("end_timestamp_ms")).toVariant().toLongLong();
            if (endMs >= sinceMs && endMs <= toMs)
                sessions.append(session);
        }
    }
    return QJsonObject{
        {QStringLiteral("type"),     QStringLiteral("data_workout_session")},
        {QStringLiteral("sessions"), sessions}};
}
