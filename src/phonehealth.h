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
    // last row ("to_ms"), where the next one goes on. Empty for a category that
    // does not exist or while the database cannot be read.
    QJsonObject request(const QString &category, qint64 sinceMs);
    // The phone's "ack" message. False when it does not match the last answer
    // for its category or could not be stored.
    bool acknowledge(const QJsonObject &message);

private:
    // The last workout of a full message. Several can have been stored at once
    // and not fit together, so the time alone does not say where to go on.
    struct WorkoutMark {
        qint64 storedMs = -1;
        QString id;
        // What the phone was told. It goes on only while this grows.
        qint64 toMs = 0;
        // Something written since may belong before the mark.
        qint64 revision = -1;
    };
    struct Sent {
        QString rangeId;
        QString checksum;
        qint64 toMs = 0;
        qint64 revision = 0;
        // What is still unsent once this has arrived.
        qint64 nextMs = 0;
        WorkoutMark workout;
    };
    // The items of a message, oldest first. toMs moves back to the last one
    // when they are not all.
    QJsonArray heartRate(qint64 fromMs, qint64 &toMs) const;
    QJsonArray workouts(qint64 fromMs, qint64 &toMs, WorkoutMark &last) const;

    HealthStore *m_store;
    // By category.
    QMap<QString, Sent> m_sent;
    // Acknowledged. Not kept over a restart: then the workouts stored at that
    // time are sent again.
    WorkoutMark m_workoutMark;
};

#endif // PHONEHEALTH_H
