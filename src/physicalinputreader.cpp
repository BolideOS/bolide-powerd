#include "physicalinputreader.h"

#include <QDebug>
#include <QFile>
#include <cerrno>
#include <cstring>
#include <poll.h>
#include <sys/inotify.h>
#include <unistd.h>

bool updateTouchContact(PhysicalWakeInput &input, const input_event &event)
{
    if (event.type == EV_SYN && event.code == SYN_DROPPED) {
        // The kernel buffer overflowed: drop the partial frame and fall back
        // to "released" so a lost lift can never pin the display on.
        input.droppingFrame = true;
        input.mtActiveSlots = 0;
        input.btnTouch = false;
        return false;
    }
    if (input.droppingFrame) {
        if (event.type == EV_SYN && event.code == SYN_REPORT)
            input.droppingFrame = false;
        else
            return false;
    }
    if (event.type == EV_ABS && event.code == ABS_MT_SLOT) {
        input.mtSlot = event.value;
    } else if (event.type == EV_ABS && event.code == ABS_MT_TRACKING_ID) {
        if (input.mtSlot >= 0 && input.mtSlot < 64) {
            const quint64 bit = quint64(1) << input.mtSlot;
            if (event.value >= 0)
                input.mtActiveSlots |= bit;
            else
                input.mtActiveSlots &= ~bit;
        }
    } else if (event.type == EV_KEY && event.code == BTN_TOUCH) {
        input.btnTouch = event.value != 0;
    } else if (event.type == EV_SYN && event.code == SYN_REPORT) {
        const bool down = input.mtActiveSlots != 0 || input.btnTouch;
        if (down != input.contactDown) {
            input.contactDown = down;
            return true;
        }
    }
    return false;
}

bool isTapWakeKey(const input_event &event)
{
    return event.type == EV_KEY && event.code == KEY_WAKEUP &&
        event.value == 1;
}

void liftStuckContacts(const PhysicalWakeInput &input)
{
    if (!input.mtActiveSlots)
        return;
    std::vector<input_event> events;
    const auto add = [&events](int type, int code, int value) {
        input_event event = {};
        event.type = type;
        event.code = code;
        event.value = value;
        events.push_back(event);
    };
    for (int slot = 0; slot < 64; ++slot) {
        if (input.mtActiveSlots & (quint64(1) << slot)) {
            add(EV_ABS, ABS_MT_SLOT, slot);
            add(EV_ABS, ABS_MT_TRACKING_ID, -1);
        }
    }
    add(EV_SYN, SYN_REPORT, 0);
    const ssize_t size = events.size() * sizeof(input_event);
    if (::write(input.fd, events.data(), size) != size)
        qWarning() << "Cannot lift the tap-to-wake contact:"
                   << strerror(errno);
}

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
