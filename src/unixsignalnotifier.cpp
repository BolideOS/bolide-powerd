#include "unixsignalnotifier.h"

#include <QDebug>
#include <QSocketNotifier>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

namespace {

volatile sig_atomic_t gSignalWriteFd = -1;

void unixSignalHandler(int)
{
    const int fd = static_cast<int>(gSignalWriteFd);
    if (fd < 0)
        return;
    const char signalByte = 1;
    ::write(fd, &signalByte, 1);
}

} // namespace

UnixSignalNotifier::UnixSignalNotifier(QObject *parent)
    : QObject(parent)
    , m_readFd(-1)
    , m_writeFd(-1)
    , m_installed(false)
    , m_notifier(nullptr)
{
    int fds[2] = {-1, -1};
    if (::pipe2(fds, O_CLOEXEC | O_NONBLOCK) != 0) {
        m_error = QString::fromLocal8Bit(std::strerror(errno));
        return;
    }
    m_readFd = fds[0];
    m_writeFd = fds[1];
    gSignalWriteFd = static_cast<sig_atomic_t>(m_writeFd);
    if (!installHandlers()) {
        close();
        return;
    }
    m_notifier = new QSocketNotifier(
        static_cast<qintptr>(m_readFd),
        QSocketNotifier::Read, this);
    connect(m_notifier, &QSocketNotifier::activated,
            this, &UnixSignalNotifier::drain);
}

UnixSignalNotifier::~UnixSignalNotifier()
{
    close();
}

bool UnixSignalNotifier::valid() const
{
    return m_installed && m_readFd >= 0 && m_writeFd >= 0 &&
        m_error.isEmpty();
}

QString UnixSignalNotifier::error() const
{
    return m_error;
}

void UnixSignalNotifier::close()
{
    if (m_installed) {
        m_installed = false;
        sigaction(SIGTERM, &m_previousTerm, nullptr);
        sigaction(SIGINT, &m_previousInt, nullptr);
    }
    gSignalWriteFd = -1;
    delete m_notifier;
    m_notifier = nullptr;
    if (m_readFd >= 0) {
        ::close(m_readFd);
        m_readFd = -1;
    }
    if (m_writeFd >= 0) {
        ::close(m_writeFd);
        m_writeFd = -1;
    }
}

void UnixSignalNotifier::drain()
{
    char buffer[64];
    while (::read(m_readFd, buffer, sizeof(buffer)) > 0) {
    }
    emit shutdownRequested();
}

bool UnixSignalNotifier::installHandlers()
{
    struct sigaction action;
    std::memset(&action, 0, sizeof(action));
    action.sa_handler = unixSignalHandler;
    sigemptyset(&action.sa_mask);
    action.sa_flags = SA_RESTART;
    if (sigaction(SIGTERM, &action, &m_previousTerm) != 0) {
        m_error =
            QStringLiteral("failed to install SIGTERM handler: ") +
            QString::fromLocal8Bit(std::strerror(errno));
        return false;
    }
    if (sigaction(SIGINT, &action, &m_previousInt) != 0) {
        m_error =
            QStringLiteral("failed to install SIGINT handler: ") +
            QString::fromLocal8Bit(std::strerror(errno));
        sigaction(SIGTERM, &m_previousTerm, nullptr);
        return false;
    }
    m_installed = true;
    return true;
}
