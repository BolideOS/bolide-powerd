/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "sessiontracker.h"

#include <QDebug>

SessionTracker::SessionTracker(const QSet<QString> &expected, QObject *parent)
    : QObject(parent)
    , m_expected(expected)
{
    m_idle.setSingleShot(true);
    m_limit.setSingleShot(true);
    connect(&m_idle, &QTimer::timeout, this, &SessionTracker::finish);
    connect(&m_limit, &QTimer::timeout, this, &SessionTracker::finish);
}

void SessionTracker::start()
{
    m_limit.start(m_timing.limitMs);
    restart();
}

void SessionTracker::noteConnection()
{
    // A phone whose apps are done may come back again and again.
    if (m_synced && isDone())
        return;
    m_wait.setRemainingTime(m_timing.afterCompletionMs);
    restart();
}

void SessionTracker::noteDisconnection()
{
    if (!m_completed.contains(m_busy))
        m_wait.setRemainingTime(m_timing.afterCompletionMs);
    m_busy.clear();
    restart();
}

void SessionTracker::noteTraffic(const QString &channel)
{
    m_seen.insert(channel);
    const bool others = !m_completed.contains(m_busy);
    m_busy.insert(channel);
    if (!m_completed.contains(channel))
        m_ending = false;
    else if (others)
        return;
    restart();
}

void SessionTracker::noteCompleted(const QString &channel)
{
    m_seen.insert(channel);
    m_busy.remove(channel);
    m_completed.insert(channel);
    if (!m_synced)
        m_cap.setRemainingTime(m_timing.capMs);
    m_synced = true;
    m_wait.setRemainingTime(m_timing.afterCompletionMs);
    restart();
}

void SessionTracker::expectNoMore()
{
    m_noMore = true;
    restart();
}

void SessionTracker::restart()
{
    if (!m_limit.isActive() || m_ending)
        return;
    const bool allDone = !m_expected.isEmpty() && isDone();
    if (!m_synced) {
        m_idle.start(m_timing.silenceMs);
    } else if (m_busy.isEmpty() && (m_noMore || allDone)) {
        m_ending = allDone;
        m_idle.start(m_timing.settleMs);
    } else {
        const qint64 ms = m_completed.contains(m_busy)
            ? m_wait.remainingTime() : m_timing.silenceMs;
        m_idle.start(static_cast<int>(qMin(ms, m_cap.remainingTime())));
    }
}

void SessionTracker::finish()
{
    m_idle.stop();
    m_limit.stop();
    for (const QString &channel : qAsConst(m_seen))
        qInfo() << "Sync:" << channel << "done:"
                << m_completed.contains(channel);
    emit finished(m_seen.isEmpty() ? QStringLiteral("no_phone")
                  : m_completed.contains(m_seen)
                      ? QStringLiteral("synced")
                      : QStringLiteral("incomplete"));
}
