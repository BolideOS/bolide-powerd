#ifndef PHYSICALINPUTREADER_H
#define PHYSICALINPUTREADER_H

#include <QString>
#include <functional>
#include <linux/input.h>
#include <vector>

struct PhysicalWakeInput {
    int fd;
    bool monotonicTimestamp;
    bool physicalButton;
    qint64 lastInteractionNs = 0;
};

using PhysicalInputDiscovery = std::function<std::vector<PhysicalWakeInput>()>;
using PhysicalInputCallback =
    std::function<void(PhysicalWakeInput &, const input_event &)>;

void runPhysicalInputReader(int stopFd, const QString &deviceDirectory,
                            const PhysicalInputDiscovery &discover,
                            const PhysicalInputCallback &onInput);

#endif
