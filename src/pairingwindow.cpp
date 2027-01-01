/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "pairingwindow.h"

#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusVariant>
#include <QDebug>
#include <QTimer>

namespace {

constexpr int kTries = 5;

} // namespace

PairingWindow::PairingWindow(const QDBusConnection &bus, QObject *parent)
    : QObject(parent)
    , m_bus(bus)
{
}

void PairingWindow::open(int seconds, std::function<void()> failed)
{
    m_seconds = qMax(1, seconds);
    m_failed = std::move(failed);
    step();
}

void PairingWindow::close()
{
    m_seconds = 0;
    step();
}

void PairingWindow::step()
{
    if (m_busy || m_open == (m_seconds > 0))
        return;
    m_busy = true;
    if (m_open) {
        set("Pairable", false, kTries, [this](bool closed) {
            m_open = false;
            if (closed) {
                set("PairableTimeout", 0u, 1, [this](bool) { next(); });
                return;
            }
            if (m_seconds == 0)
                qWarning()
                    << "Pairing: BlueZ did not close it, and will in time";
            next();
        });
        return;
    }
    // Without an answer it may be open, so giving up closes it as well.
    m_open = true;
    set("PairableTimeout", quint32(m_seconds), kTries, [this](bool limited) {
        if (!limited || m_seconds == 0) {
            giveUp();
            return;
        }
        set("Pairable", true, kTries, [this](bool opened) {
            if (opened)
                next();
            else
                giveUp();
        });
    });
}

void PairingWindow::next()
{
    m_busy = false;
    step();
}

void PairingWindow::giveUp()
{
    const bool wanted = m_seconds > 0;
    m_seconds = 0;
    next();
    if (wanted)
        m_failed();
}

void PairingWindow::set(const char *property, const QVariant &value,
                        int triesLeft, std::function<void(bool done)> handler)
{
    QDBusMessage message = QDBusMessage::createMethodCall(
        QStringLiteral("org.bluez"), QStringLiteral("/org/bluez/hci0"),
        QStringLiteral("org.freedesktop.DBus.Properties"),
        QStringLiteral("Set"));
    message << QStringLiteral("org.bluez.Adapter1") << QLatin1String(property)
            << QVariant::fromValue(QDBusVariant(value));
    message.setAutoStartService(false);
    auto *watcher =
        new QDBusPendingCallWatcher(m_bus.asyncCall(message, 5000), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this, property, value, triesLeft,
             handler](QDBusPendingCallWatcher *finished) {
        finished->deleteLater();
        if (!finished->isError() || triesLeft == 1) {
            handler(!finished->isError());
            return;
        }
        const bool opening = m_seconds > 0;
        QTimer::singleShot(m_retryMs, this, [=] {
            // Not after a change of mind.
            if (opening == (m_seconds > 0))
                set(property, value, triesLeft - 1, handler);
            else
                handler(false);
        });
    });
}
