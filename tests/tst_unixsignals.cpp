#include "subsystemcontroller.h"
#include "unixsignalnotifier.h"

#include <QCoreApplication>
#include <QDebug>
#include <QElapsedTimer>
#include <QTimer>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <poll.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace {

class NeverCompletingRunner : public SubsystemCommandRunner
{
public:
    Result run(const QString &program,
               const QStringList &arguments, int) override
    {
        Result result;
        result.success = true;
        result.exitCode = 0;
        if (program ==
                QLatin1String("/usr/libexec/bolide-subsystemctl") &&
            arguments.value(0) == QLatin1String("status")) {
            result.output = started.load()
                ? QStringLiteral("sensors starting active-job\n"
                                 "hardware-sensors transitioning active-job")
                : QStringLiteral("sensors inactive stopped\n"
                                 "hardware-sensors inactive stopped");
            return result;
        }
        if (program == QLatin1String("/bin/systemctl") &&
            arguments.contains(QStringLiteral("is-active"))) {
            result.success = false;
            result.exitCode = 3;
            return result;
        }
        if (program == QLatin1String("/bin/systemctl") &&
            arguments.contains(QStringLiteral("start"))) {
            started.store(true);
        }
        return result;
    }

    int jobPollIntervalMs() const override { return 10; }
    int jobDeadlineMs() const override { return 60000; }

    std::atomic<bool> started{false};
};

int runWorker(int readyFd)
{
    int argc = 1;
    char name[] = "tst_unixsignals";
    char *argv[] = {name, nullptr};
    QCoreApplication app(argc, argv);
    UnixSignalNotifier shutdownSignals(&app);
    if (!shutdownSignals.valid()) {
        qCritical().noquote() << shutdownSignals.error();
        ::close(readyFd);
        return 70;
    }

    NeverCompletingRunner runner;
    SubsystemController subsystems(
        &runner, true, &app);
    QObject::connect(
        &shutdownSignals, &UnixSignalNotifier::shutdownRequested,
        &subsystems, &SubsystemController::requestShutdown);
    QObject::connect(
        &shutdownSignals, &UnixSignalNotifier::shutdownRequested,
        &app, &QCoreApplication::quit);
    if (!subsystems.requestRequirements(
            QStringLiteral("test-signal"),
            QSet<QString>{QStringLiteral("sensors")},
            QStringLiteral("active transition"))) {
        ::close(readyFd);
        return 71;
    }
    QElapsedTimer readyTimer;
    readyTimer.start();
    while (!runner.started.load() &&
           readyTimer.elapsed() < 5000) {
        QCoreApplication::processEvents(
            QEventLoop::AllEvents, 20);
        std::this_thread::sleep_for(
            std::chrono::milliseconds(5));
    }
    if (!runner.started.load() ||
        ::write(readyFd, "R", 1) != 1) {
        ::close(readyFd);
        return 72;
    }
    ::close(readyFd);
    QTimer safetyTimer;
    safetyTimer.setSingleShot(true);
    QObject::connect(
        &safetyTimer, &QTimer::timeout,
        &app, &QCoreApplication::quit);
    safetyTimer.start(10000);
    const int result = app.exec();
    shutdownSignals.close();
    return result;
}

bool waitForCleanExit(int signal, const char *name)
{
    int ready[2];
    if (::pipe(ready) != 0) {
        qCritical() << "pipe failed:" << std::strerror(errno);
        return false;
    }
    const pid_t child = ::fork();
    if (child == 0) {
        ::close(ready[0]);
        ::_exit(runWorker(ready[1]));
    }
    if (child < 0) {
        qCritical() << "fork failed:" << std::strerror(errno);
        ::close(ready[0]);
        ::close(ready[1]);
        return false;
    }
    ::close(ready[1]);
    struct pollfd descriptor;
    descriptor.fd = ready[0];
    descriptor.events = POLLIN;
    descriptor.revents = 0;
    const int readyResult = ::poll(&descriptor, 1, 5000);
    char readyByte = 0;
    const bool workerReady = readyResult > 0 &&
        (descriptor.revents & POLLIN) &&
        ::read(ready[0], &readyByte, 1) == 1 && readyByte == 'R';
    ::close(ready[0]);
    if (!workerReady) {
        ::kill(child, SIGKILL);
        ::waitpid(child, nullptr, 0);
        qCritical() << name << "worker did not enter active transition";
        return false;
    }
    if (::kill(child, signal) != 0) {
        qCritical() << name
                    << "signal failed:" << std::strerror(errno);
        ::kill(child, SIGKILL);
        ::waitpid(child, nullptr, 0);
        return false;
    }

    int status = 0;
    QElapsedTimer deadline;
    deadline.start();
    while (deadline.elapsed() < 5000) {
        const pid_t finished =
            ::waitpid(child, &status, WNOHANG);
        if (finished == child) {
            const bool clean =
                WIFEXITED(status) && WEXITSTATUS(status) == 0;
            if (!clean)
                qCritical() << name << "worker exited uncleanly";
            return clean;
        }
        if (finished < 0) {
            qCritical() << name
                        << "waitpid failed:"
                        << std::strerror(errno);
            return false;
        }
        std::this_thread::sleep_for(
            std::chrono::milliseconds(10));
    }
    ::kill(child, SIGKILL);
    ::waitpid(child, &status, 0);
    qCritical() << name << "worker did not exit within 5s";
    return false;
}

} // namespace

int main()
{
    if (!waitForCleanExit(SIGTERM, "SIGTERM") ||
        !waitForCleanExit(SIGINT, "SIGINT"))
        return 1;
    return 0;
}
