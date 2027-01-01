/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#ifndef PHONEHEALTH_H
#define PHONEHEALTH_H

#include <QJsonObject>
#include <QMap>
#include <QString>

class HealthStore;

// Health data for the Microcore phone app. bolide-syncd carries the messages;
// what has been delivered is decided here, next to the database: a category's
// watermark moves only when the phone echoes the exact range it was sent.
//
// It only reads what HealthStore already has and never touches a sensor.
class PhoneHealth
{
public:
    explicit PhoneHealth(HealthStore *store);

    // The data message for a category from sinceMs on, or an empty object for
    // a category that does not exist.
    QJsonObject request(const QString &category, qint64 sinceMs);
    // The phone's "ack" message. False when it matches no range sent before or
    // could not be stored.
    bool acknowledge(const QJsonObject &message);

private:
    struct SyncRange {
        QString category;
        qint64 fromMs = 0;
        qint64 toMs = 0;
        QString checksum;
        qint64 issuedAtMs = 0;
        bool truncated = false;
    };

    QString registerSyncRange(
        const QString &category, qint64 fromMs, qint64 toMs,
        const QJsonObject &response);
    // The phone took a response: late rows it covered are delivered.
    void settleBackfill(const SyncRange &range);

    QJsonObject buildHrResponse(qint64 sinceMs, qint64 &toMs) const;
    QJsonObject buildStepsResponse(qint64 sinceMs, qint64 toMs) const;
    QJsonObject buildWorkoutSessionsResponse(
        qint64 sinceMs, qint64 toMs) const;

    HealthStore *m_store;
    QMap<QString, SyncRange> m_pendingSyncRanges;

    friend class TestPhoneHealth;
};

#endif // PHONEHEALTH_H
