/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "phonehealth.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDebug>
#include <QJsonArray>
#include <QJsonDocument>

namespace {

// Under 60 KB: a message has at most 64 KB. More than a second can have, as
// the phone keeps its mark in whole seconds and must get past it.
constexpr int kMaxHrSamples = 1000;
constexpr int kMaxWorkoutBytes = 48 * 1024;

struct Category {
    const char *name;
    const char *type;
    const char *items;
};

// Sleep and manual measurements belong to bolide-fitness. The phone accepts an
// empty reply.
constexpr Category kCategories[] = {
    {"hr", "data_hr", "samples"},
    {"steps", "data_steps", "days"},
    {"sleep", "data_sleep", "nights"},
    {"measurements", "data_measurements", "entries"},
    {"workout_sessions", "data_workout_session", "sessions"},
};

// The same for two time zones only if their days begin at the same moments.
QString zoneOffsets()
{
    const int year = QDate::currentDate().year();
    return QStringLiteral("%1/%2")
        .arg(QDate(year, 1, 1).startOfDay().offsetFromUtc())
        .arg(QDate(year, 7, 1).startOfDay().offsetFromUtc());
}

QString sha256(const QByteArray &data)
{
    return QString::fromLatin1(
        QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex());
}

} // namespace

PhoneHealth::PhoneHealth(HealthStore *store)
    : m_store(store)
{
}

QJsonObject PhoneHealth::request(const QString &category, qint64 sinceMs)
{
    const Category *kind = nullptr;
    for (const Category &known : kCategories) {
        if (category == QLatin1String(known.name))
            kind = &known;
    }
    if (!kind || !(m_store->isOpen() || m_store->open()))
        return {};
    const bool steps = category == QLatin1String("steps");
    if (steps && !m_store->noteStepsZone(zoneOffsets()))
        return {};

    HealthStore::Unsent from;
    if (!m_store->unsent(category, from))
        return {};
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    qint64 fromMs = sinceMs > 0 ? sinceMs + 1 : 0;
    // Within the second of the phone's mark ours is the better one.
    // One in the future was set by a wrong clock and says nothing.
    if (from.fromMs < fromMs || from.fromMs / 1000 == sinceMs / 1000 ||
        sinceMs > nowMs)
        fromMs = from.fromMs;
    fromMs = qMin(fromMs, nowMs);
    if (fromMs != from.fromMs)
        from = {fromMs, QString()};

    qint64 toMs = nowMs;
    QJsonArray items;
    Sent sent;
    if (category == QLatin1String("hr"))
        items = heartRate(fromMs, toMs);
    else if (steps)
        items = m_store->dailySteps(fromMs);
    else if (category == QLatin1String("workout_sessions"))
        items = workouts(from, toMs, sent.next);

    QJsonObject response{
        {QStringLiteral("type"), QLatin1String(kind->type)},
        {QLatin1String(kind->items), items}};
    sent.checksum =
        sha256(QJsonDocument(response).toJson(QJsonDocument::Compact));
    sent.rangeId = sha256(QStringLiteral("%1|%2|%3|%4")
        .arg(category).arg(fromMs).arg(toMs).arg(sent.checksum).toUtf8())
        .left(32);
    sent.toMs = toMs;
    const bool full = toMs < nowMs || !sent.next.afterId.isEmpty();
    if (sent.next.afterId.isEmpty())
        sent.next.fromMs = toMs + 1;
    m_sent[category] = sent;

    response[QStringLiteral("category")] = category;
    response[QStringLiteral("range_id")] = sent.rangeId;
    response[QStringLiteral("from_ms")] = static_cast<double>(fromMs);
    response[QStringLiteral("to_ms")] = static_cast<double>(toMs);
    response[QStringLiteral("item_count")] = items.size();
    response[QStringLiteral("has_more")] = full;
    response[QStringLiteral("checksum")] = sent.checksum;
    return response;
}

bool PhoneHealth::acknowledge(const QJsonObject &message)
{
    const QString category =
        message.value(QStringLiteral("category")).toString();
    const auto sent = m_sent.constFind(category);
    if (sent == m_sent.cend() ||
        message.value(QStringLiteral("range_id")).toString() !=
            sent->rangeId ||
        message.value(QStringLiteral("checksum")).toString() !=
            sent->checksum ||
        static_cast<qint64>(message.value(QStringLiteral("to_ms"))
                                .toDouble()) != sent->toMs) {
        qWarning() << "Phone health: ignoring an ACK that matches no answer";
        return false;
    }
    if (!(m_store->isOpen() || m_store->open()) ||
        !m_store->settleUnsent(category, sent->next)) {
        qWarning() << "Phone health: could not store an ACK";
        return false;
    }
    qInfo() << "Phone health: delivered" << category << "to" << sent->toMs;
    m_sent.remove(category);
    return true;
}

QJsonArray PhoneHealth::heartRate(qint64 fromMs, qint64 &toMs) const
{
    QJsonArray samples;
    // One more than fits tells whether this is all.
    QVector<HealthStore::Sample> page =
        m_store->heartRatePage(fromMs, toMs, kMaxHrSamples + 1);
    if (page.size() > kMaxHrSamples) {
        page.removeLast();
        toMs = page.last().ts;
    }
    for (const HealthStore::Sample &sample : page)
        samples.append(QJsonObject{
            {QStringLiteral("t"),
             QDateTime::fromMSecsSinceEpoch(sample.ts, Qt::UTC)
                 .toString(Qt::ISODateWithMs)},
            {QStringLiteral("v"), sample.value}});
    return samples;
}

// In the order they were stored: one can be imported long after it ended.
QJsonArray PhoneHealth::workouts(const HealthStore::Unsent &from,
                                 qint64 &toMs, HealthStore::Unsent &next)
{
    QJsonArray sessions;
    int bytes = 0;
    bool full = false;
    HealthStore::Unsent last;
    m_store->visitStoredWorkouts(
        from.fromMs, from.afterId, toMs,
        [&](const HealthStore::StoredWorkout &workout) {
        QJsonObject session = workout.state;
        // What an import keeps of its source, samples included.
        for (const char *key : {"workout_payload", "workout_metrics",
                                "samples", "metadata"})
            session.remove(QLatin1String(key));
        bytes += QJsonDocument(session).toJson(QJsonDocument::Compact).size();
        full = bytes > kMaxWorkoutBytes && !sessions.isEmpty();
        if (full)
            return false;
        sessions.append(session);
        last = {workout.storedMs, workout.id};
        return true;
    });
    if (full) {
        next = last;
        toMs = qMin(from.afterId.isEmpty()
                        ? last.fromMs
                        : qMax(last.fromMs, m_workoutsToMs + 1), toMs);
        m_workoutsToMs = toMs;
    }
    return sessions;
}
