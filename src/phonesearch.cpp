/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "phonesearch.h"

#include "kernelwakelock.h"

#include <QDebug>
#include <QFile>
#include <QSocketNotifier>

#include <cerrno>
#include <cstring>
#include <sys/timerfd.h>
#include <unistd.h>

namespace {

// In units of 0.625 ms: 250 ms, and the kernel's own 1.28 s.
constexpr int kFast = 400;
constexpr int kSlow = 2048;
// In units of 1.25 ms: 15 ms, and the kernel's own 50 ms.
constexpr int kFastConnection = 12;
constexpr int kSlowConnection = 40;
// For bolide-syncd to start advertising again.
constexpr int kAwakeMs = 2000;

} // namespace

PhoneSearch::PhoneSearch(const QString &directory, QObject *parent)
    : QObject(parent)
    , m_directory(directory)
    , m_timerFd(::timerfd_create(CLOCK_BOOTTIME_ALARM,
                                 TFD_CLOEXEC | TFD_NONBLOCK))
{
    // Without the right to wake the system, as in the tests.
    if (m_timerFd < 0)
        m_timerFd = ::timerfd_create(CLOCK_BOOTTIME,
                                     TFD_CLOEXEC | TFD_NONBLOCK);
    if (m_timerFd < 0) {
        qWarning() << "Phone search: no timer," << std::strerror(errno);
        return;
    }
    m_notifier = new QSocketNotifier(m_timerFd, QSocketNotifier::Read, this);
    connect(m_notifier, &QSocketNotifier::activated, this, [this] {
        quint64 expirations = 0;
        if (::read(m_timerFd, &expirations, sizeof(expirations)) !=
            sizeof(expirations))
            return;
        QString error;
        if (!m_wakeLockDirectory.isEmpty() &&
            !KernelWakeLock::acquire(
                m_wakeLockDirectory, QByteArrayLiteral("bolide_phone_search"),
                kAwakeMs, &error))
            qWarning().noquote() << "Phone search:" << error;
        setSlow();
        emit slowed();
    });
}

PhoneSearch::~PhoneSearch()
{
    delete m_notifier;
    if (m_timerFd >= 0)
        ::close(m_timerFd);
}

void PhoneSearch::setWakeLockDirectory(const QString &directory)
{
    m_wakeLockDirectory = directory;
}

void PhoneSearch::setFast(int limitMs)
{
    // Never often without an end to it.
    setInterval(startTimer(limitMs) ? kFast : kSlow);
}

void PhoneSearch::setSlow()
{
    startTimer(0);
    setInterval(kSlow);
}

bool PhoneSearch::startTimer(int ms)
{
    itimerspec when{};
    when.it_value.tv_sec = ms / 1000;
    when.it_value.tv_nsec = (ms % 1000) * 1000000L;
    return ::timerfd_settime(m_timerFd, 0, &when, nullptr) == 0;
}

void PhoneSearch::setPhoneMayBeFast(bool may)
{
    write("conn_min_interval", may ? kFastConnection : kSlowConnection);
}

void PhoneSearch::setInterval(int interval)
{
    // The kernel refuses a minimum above the maximum, whichever comes first.
    for (const char *name :
         {"adv_min_interval", "adv_max_interval", "adv_min_interval"})
        write(name, interval);
}

void PhoneSearch::write(const char *name, int value)
{
    QFile file(m_directory + QLatin1Char('/') + QLatin1String(name));
    if (file.open(QIODevice::WriteOnly | QIODevice::ExistingOnly |
                  QIODevice::Unbuffered))
        file.write(QByteArray::number(value));
}
