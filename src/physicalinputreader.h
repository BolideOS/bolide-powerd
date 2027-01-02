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
    // Keys of a button device that the wearer may give an action.
    std::vector<int> assignableKeys;
    // Pointer contact state, derived from MT protocol B slots or BTN_TOUCH.
    int mtSlot = 0;
    quint64 mtActiveSlots = 0;
    bool btnTouch = false;
    bool contactDown = false;
    bool droppingFrame = false;
};

// Feeds one pointer event into the contact state. Returns true at the end of
// an input frame whose contact state (any finger down) differs from the last
// reported one; input.contactDown then holds the new state.
bool updateTouchContact(PhysicalWakeInput &input, const input_event &event);

// The cyttsp5 kernel driver reports a tap on a sleeping panel as a finger at a
// fixed spot followed by KEY_WAKEUP, and never lifts that finger. Every reader
// would see it held until the slot is used again, so lift it for all of them.
bool isTapWakeKey(const input_event &event);
void liftStuckContacts(const PhysicalWakeInput &input);

using PhysicalInputDiscovery = std::function<std::vector<PhysicalWakeInput>()>;
using PhysicalInputCallback =
    std::function<void(PhysicalWakeInput &, const input_event &)>;

void runPhysicalInputReader(int stopFd, const QString &deviceDirectory,
                            const PhysicalInputDiscovery &discover,
                            const PhysicalInputCallback &onInput);

#endif
