#include "physicalinputreader.h"

#include <QDebug>
#include <QFile>
#include <cerrno>
#include <cstring>
#include <poll.h>
#include <sys/inotify.h>
#include <unistd.h>

void runPhysicalInputReader(int stopFd, const QString &deviceDirectory,
                            const PhysicalInputDiscovery &discover,
                            const PhysicalInputCallback &onInput)
{
    int notifyFd = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (notifyFd >= 0 &&
        ::inotify_add_watch(notifyFd, QFile::encodeName(deviceDirectory),
                            IN_CREATE | IN_DELETE | IN_MOVED_TO |
                                IN_MOVED_FROM | IN_ATTRIB) < 0) {
        ::close(notifyFd);
        notifyFd = -1;
    }
    if (notifyFd < 0)
        qCritical() << "Physical input hotplug observation unavailable:"
                    << strerror(errno);

    std::vector<PhysicalWakeInput> inputs;
    auto closeInputs = [&]() {
        for (const auto &input : inputs) {
            if (input.fd >= 0)
                ::close(input.fd);
        }
        inputs.clear();
    };
    auto rescan = [&]() {
        auto replacement = discover();
        closeInputs();
        inputs = std::move(replacement);
        bool haveButton = false;
        for (const auto &input : inputs)
            haveButton |= input.fd >= 0 && input.physicalButton;
        if (!haveButton)
            qCritical() << "No physical wake key input; waiting for hotplug";
    };
    rescan();
    while (true) {
        std::vector<pollfd> fds;
        fds.reserve(inputs.size() + 2);
        fds.push_back({stopFd, POLLIN, 0});
        fds.push_back({notifyFd, POLLIN, 0});
        for (const auto &input : inputs)
            fds.push_back({input.fd, POLLIN, 0});
        const int ready = ::poll(fds.data(), fds.size(), -1);
        if (ready < 0) {
            if (errno == EINTR)
                continue;
            qCritical() << "Physical input poll failed:" << strerror(errno);
            break;
        }
        if (fds[0].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))
            break;
        for (size_t i = 0; i < inputs.size(); ++i) {
            const short events = fds[i + 2].revents;
            if (!events)
                continue;
            bool failed = events & (POLLHUP | POLLERR | POLLNVAL);
            if (!failed && (events & POLLIN)) {
                input_event event;
                const ssize_t bytes = ::read(inputs[i].fd, &event, sizeof(event));
                if (bytes == static_cast<ssize_t>(sizeof(event))) {
                    onInput(inputs[i], event);
                    continue;
                }
                if (bytes < 0 &&
                    (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
                    continue;
                qWarning() << "Physical input read failed:"
                           << (bytes < 0 ? strerror(errno) : "short read/EOF");
                failed = true;
            }
            if (failed) {
                qCritical() << "Physical input lost; retiring descriptor"
                            << inputs[i].fd << "poll flags" << events;
                ::close(inputs[i].fd);
                inputs[i].fd = -1;
            }
        }
        if (fds[1].revents & POLLIN) {
            alignas(inotify_event) char buffer[4096];
            // One bounded batch is enough to trigger a fresh device snapshot.
            const ssize_t bytes = ::read(notifyFd, buffer, sizeof(buffer));
            if (bytes > 0) {
                rescan();
            } else if (bytes == 0 ||
                       (errno != EINTR && errno != EAGAIN)) {
                qCritical() << "Physical input hotplug read failed:"
                            << strerror(errno);
                ::close(notifyFd);
                notifyFd = -1;
            }
        } else if (fds[1].revents & (POLLHUP | POLLERR | POLLNVAL)) {
            qCritical() << "Physical input hotplug observation lost";
            ::close(notifyFd);
            notifyFd = -1;
        }
    }
    closeInputs();
    if (notifyFd >= 0)
        ::close(notifyFd);
}
