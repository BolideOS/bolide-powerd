/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#ifndef SESSIONTRACKER_H
#define SESSIONTRACKER_H

#include <QObject>
#include <QSet>
#include <QString>
#include <QTimer>

// Decides when a sync is over. Without start() it never is, and this only
// knows who is busy.
class SessionTracker : public QObject
{
    Q_OBJECT
    Q_DISABLE_COPY(SessionTracker)

public:
    struct Timing {
        // Nobody connects, or an app goes quiet before it is done, as while
        // it receives a long answer.
        int silenceMs = 2 * 60 * 1000;
        // One app is done and no other has begun; it may be on its way.
        int afterCompletionMs = 20 * 1000;
        // Everyone is done: let the last answer reach the phone.
        int settleMs = 2000;
        int limitMs = 10 * 60 * 1000;
        // Instead of afterCompletionMs while a second app may be being set up.
        int setupMs = 60 * 1000;
    };

    // The sync can end early once every channel in `expected` is done. Empty
    // to always leave time for another app, as when one is being set up.
    explicit SessionTracker(const QSet<QString> &expected,
                            QObject *parent = nullptr);

    void setTiming(const Timing &timing) { m_timing = timing; }
    void start();
    void noteConnection();
    void noteDisconnection();
    void noteTraffic(const QString &channel);
    void noteCompleted(const QString &channel);
    // Nobody else is worth waiting for.
    void expectNoMore();
    bool isBusy() const { return !m_busy.isEmpty(); }

signals:
    // "synced", "incomplete" when an app that began is not done, or "no_phone".
    void finished(const QString &result);

private:
    void restart();
    void finish();

    Timing m_timing;
    QSet<QString> m_expected;
    QSet<QString> m_seen;
    // Those that have begun on this connection and are not done.
    QSet<QString> m_busy;
    QSet<QString> m_completed;
    bool m_synced = false;
    bool m_noMore = false;
    QTimer m_idle;
    QTimer m_limit;
};

#endif // SESSIONTRACKER_H
