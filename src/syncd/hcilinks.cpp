/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "hcilinks.h"

#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdint>

namespace {

// From the kernel's hci_sock.h, which it does not export.
constexpr int kProtocolHci = 1;
constexpr int kMostLinks = 16;

struct LinkInfo {
    uint16_t handle;
    // The last byte first.
    uint8_t address[6];
    uint8_t type;
    uint8_t outgoing;
    uint16_t state;
    uint32_t mode;
};

struct LinkList {
    uint16_t device;
    uint16_t count;
    LinkInfo links[kMostLinks];
};

const unsigned long kGetLinks = _IOR('H', 212, int);

} // namespace

bool isConnectedByWatch(const QString &address)
{
    const int fd =
        ::socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, kProtocolHci);
    if (fd < 0)
        return false;
    LinkList list{};
    list.count = kMostLinks;
    const bool known = ::ioctl(fd, kGetLinks, &list) == 0;
    ::close(fd);
    bool found = false;
    for (int i = 0; known && i < list.count; ++i) {
        const uint8_t *bytes = list.links[i].address;
        const QString of = QString::asprintf(
            "%02X:%02X:%02X:%02X:%02X:%02X", bytes[5], bytes[4], bytes[3],
            bytes[2], bytes[1], bytes[0]);
        if (of.compare(address, Qt::CaseInsensitive) != 0)
            continue;
        if (!list.links[i].outgoing)
            return false;
        found = true;
    }
    return found;
}
