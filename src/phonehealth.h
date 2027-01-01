/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#ifndef PHONEHEALTH_H
#define PHONEHEALTH_H

#include "healthstore.h"

#include <QJsonObject>
#include <QMap>
#include <QString>

// Health data for the Microcore phone app. bolide-syncd carries the messages;
// what to send is decided here, next to the database.
//
// The phone says how far it has come, and gets everything after that. Older
// rows it may not have, such as those stored late, come from
// HealthStore::unsent(), which is settled only when the phone echoes the exact
// range it was sent.
//
// It only reads what HealthStore already has and never touches a sensor.
class PhoneHealth
{
public:
    explicit PhoneHealth(HealthStore *store);

    // The data message for a category: what came after sinceMs and what is
    // unsent, as much as fits one message. A message that is full ends at its
    // last row ("to_ms"), where the next one goes on. There is one heart rate
    // for a timestamp. Empty for a category that does not exist or while the
    // database cannot be read.
    QJsonObject request(const QString &category, qint64 sinceMs);
    // The phone's "ack" message. False when it does not match the last answer
    // for its category or could not be stored.
    bool acknowledge(const QJsonObject &message);

private:
    struct Sent {
        QString rangeId;
        QString checksum;
        qint64 toMs = 0;
        // What is still unsent once this has arrived.
        HealthStore::Unsent next;
    };
    // The items of a message, oldest first. toMs moves back to the last one
    // when they are not all.
    QJsonArray heartRate(qint64 fromMs, qint64 &toMs) const;
    // `next` is where a full message goes on: several workouts can have been
    // stored at once and not fit together, so the time alone does not say.
    QJsonArray workouts(const HealthStore::Unsent &from, qint64 &toMs,
                        HealthStore::Unsent &next);

    HealthStore *m_store;
    // By category.
    QMap<QString, Sent> m_sent;
    // What the phone was told last. It goes on only while this grows, also
    // within workouts stored at once.
    qint64 m_workoutsToMs = 0;
};

#endif // PHONEHEALTH_H
