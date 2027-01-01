/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#ifndef NOTIFICATIONSINK_H
#define NOTIFICATIONSINK_H

#include "snapshotsink.h"

#include <QDBusConnection>
#include <QDeadlineTimer>
#include <QMap>
#include <QObject>
#include <QString>
#include <QVariantMap>

class QDBusMessage;

// Shows the phone's notifications on the watch through lipstick.
//
// A shown notification carries the phone's id and a fingerprint of its content
// in its hints, so what is on the watch is always asked for and never guessed.
// Those the user has dismissed stay away until their content changes; their
// fingerprints are kept in a file.
//
// At most one notification per sync vibrates: the newest one that is new to
// the watch and not silent on the phone.
//
// The user's session may still be starting. It is waited for, but not for
// longer than the phone waits for an answer.
class NotificationSink : public QObject, public SnapshotSink
{
    Q_OBJECT

public:
    NotificationSink(const QDBusConnection &session, const QString &seenPath,
                     QObject *parent = nullptr);

    void replace(const QJsonArray &items, Done done) override;
    void setPatience(int ms) { m_patienceMs = ms; }

private:
    struct Notification;
    struct Shown {
        uint watchId = 0;
        QString fingerprint;
    };
    // By the phone's id.
    using ShownMap = QMap<QString, Shown>;

    void replaceBy(const QDeadlineTimer &deadline, const QJsonArray &items,
                   Done done);
    bool readShown(const QDBusMessage &reply, ShownMap *shown,
                   QList<uint> *strays) const;
    void apply(const QJsonArray &items, const ShownMap &shown,
               const QList<uint> &strays, const QDeadlineTimer &deadline,
               Done done);
    void notify(const Notification &notification, uint replaces, bool vibrate,
                const QDeadlineTimer &deadline,
                std::function<void(bool)> answered);
    void call(const QString &method, const QVariantList &arguments,
              const QDeadlineTimer &deadline,
              std::function<void(const QDBusMessage &reply)> handler);

    QDBusConnection m_bus;
    QString m_seenPath;
    int m_patienceMs = 15000;
};

#endif // NOTIFICATIONSINK_H
