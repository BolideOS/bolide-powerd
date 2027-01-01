/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#ifndef PAIRINGWINDOW_H
#define PAIRINGWINDOW_H

#include <QDBusConnection>
#include <QObject>
#include <QVariant>
#include <functional>

// Lets new devices pair, and nothing else in powerd does. Opening and closing
// take BlueZ a while, so a change of mind waits for the step that is under way.
// BlueZ also has a limit of its own, in case powerd dies or BlueZ refuses to
// close: it is set before pairing opens, and lifted only once it has closed.
class PairingWindow : public QObject
{
    Q_OBJECT
    Q_DISABLE_COPY(PairingWindow)

public:
    explicit PairingWindow(const QDBusConnection &bus,
                           QObject *parent = nullptr);

    void open(int seconds, std::function<void()> failed);
    void close();
    void setRetryMs(int ms) { m_retryMs = ms; }

private:
    void step();
    void next();
    void giveUp();
    // BlueZ can be busy, or not have its adapter yet.
    void set(const char *property, const QVariant &value, int triesLeft,
             std::function<void(bool done)> handler);

    QDBusConnection m_bus;
    int m_retryMs = 1000;
    // What is wanted; 0 is closed.
    int m_seconds = 0;
    std::function<void()> m_failed;
    bool m_busy = false;
    bool m_open = false;
};

#endif // PAIRINGWINDOW_H
