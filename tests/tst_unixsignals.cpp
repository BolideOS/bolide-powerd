#include "subsystemcontroller.h"
#include "unixsignalnotifier.h"
#include "physicalinputreader.h"

#include <QCoreApplication>
#include <QDebug>
#include <QElapsedTimer>
#include <QTimer>
#include <QThread>
#include <QFile>
#include <QDir>
#include <QTemporaryDir>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace {

bool waitForCount(const std::atomic<int> &count, int wanted)
{
    for (int i = 0; i < 200; ++i) {
        if (count.load() >= wanted)
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
}

bool testInputRetirementAndRecovery()
{
    const auto descriptorCount = []() {
        return QDir(QStringLiteral("/proc/self/fd")).entryList(
            QDir::AllEntries | QDir::System | QDir::NoDotAndDotDot).size();
    };
    const int initialDescriptors = descriptorCount();
    QTemporaryDir directory;
    int stop[2], first[2], replacement[2];
    if (!directory.isValid() || ::pipe2(stop, O_CLOEXEC) ||
        ::pipe2(first, O_CLOEXEC | O_NONBLOCK) ||
        ::pipe2(replacement, O_CLOEXEC | O_NONBLOCK)) {
        qCritical() << "Input fixture initialization failed";
        return false;
    }
    std::atomic<int> discoveries{0}, received{0}, watchedFd{-1};
    std::thread reader([&]() {
        runPhysicalInputReader(
            stop[0], directory.path(),
            [&]() {
                const int cycle = discoveries.fetch_add(1);
                const int fd = ::dup(cycle ? replacement[0] : first[0]);
                watchedFd.store(fd);
                return std::vector<PhysicalWakeInput>{
                    {fd, true, true}};
            },
            [&](PhysicalWakeInput &, const input_event &) { ++received; });
    });
    bool ok = waitForCount(discoveries, 1);
    input_event event = {};
    event.type = EV_KEY;
    event.value = 1;
    ok = ok && ::write(first[1], &event, sizeof(event)) == sizeof(event);
    ok = ok && waitForCount(received, 1);
    // EOF/HUP must retire the descriptor, not spin or rediscover repeatedly.
    ::close(first[1]);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    ok = ok && discoveries.load() == 1 && received.load() == 1;
    ok = (::fcntl(watchedFd.load(), F_GETFD) == -1 && errno == EBADF) && ok;
    QFile hotplug(directory.filePath(QStringLiteral("event-new")));
    ok = hotplug.open(QIODevice::WriteOnly) && ok;
    hotplug.close();
    ok = waitForCount(discoveries, 2) && ok;
    ok = (::write(replacement[1], &event, sizeof(event)) == sizeof(event)) && ok;
    ok = waitForCount(received, 2) && ok;
    // A readable truncated event is a permanent stream fault too.
    const char truncated = 0;
    ok = (::write(replacement[1], &truncated, 1) == 1) && ok;
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    ok = (::fcntl(watchedFd.load(), F_GETFD) == -1 && errno == EBADF) && ok;
    const int settledDiscoveries = discoveries.load();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    ok = discoveries.load() == settledDiscoveries && received.load() == 2 && ok;
    const auto stopStart = std::chrono::steady_clock::now();
    ::write(stop[1], "S", 1);
    reader.join();
    ok = std::chrono::steady_clock::now() - stopStart <
             std::chrono::seconds(1) && ok;
    ::close(stop[0]);
    ::close(stop[1]);
    ::close(first[0]);
    ::close(replacement[0]);
    ::close(replacement[1]);
    ok = descriptorCount() == initialDescriptors && ok;
    if (!ok)
        qCritical() << "Physical input retirement/recovery regression failed";
    return ok;
}

bool testStuckContactIsLifted()
{
    int fds[2];
    if (::pipe2(fds, O_CLOEXEC | O_NONBLOCK))
        return false;
    PhysicalWakeInput input{fds[1], true, true};
    // Nothing held, nothing to say.
    liftStuckContacts(input);
    input_event event = {};
    bool ok = ::read(fds[0], &event, sizeof(event)) == -1;
    for (const auto &step :
         {std::array<int, 3>{EV_ABS, ABS_MT_SLOT, 2},
          {EV_ABS, ABS_MT_TRACKING_ID, 7}, {EV_SYN, SYN_REPORT, 0}}) {
        event.type = step[0];
        event.code = step[1];
        event.value = step[2];
        updateTouchContact(input, event);
    }
    ok = ok && input.contactDown;
    liftStuckContacts(input);
    // Reading back what it wrote clears the contact here as well.
    while (::read(fds[0], &event, sizeof(event)) == sizeof(event))
        updateTouchContact(input, event);
    ok = ok && !input.contactDown && !input.mtActiveSlots;
    ::close(fds[0]);
    ::close(fds[1]);
    if (!ok)
        qCritical() << "Stuck tap-to-wake contact regression failed";
    return ok;
}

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
    qputenv("QT_FORCE_STDERR_LOGGING", "1");
    QThread::currentThread();
    if (!testInputRetirementAndRecovery() || !testStuckContactIsLifted() ||
        !waitForCleanExit(SIGTERM, "SIGTERM") ||
        !waitForCleanExit(SIGINT, "SIGINT"))
        return 1;
    return 0;
}
