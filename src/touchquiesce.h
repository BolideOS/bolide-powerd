#ifndef TOUCHQUIESCE_H
#define TOUCHQUIESCE_H

#include <QString>

// In-process easy-wake disable for the cyttsp5 touch controller.
//
// The controller ignores easy_wakeup_enable writes once it sleeps with the
// panel, so the key-off path has to clear the flag before the panel blank. The
// regular touch stop is a fork-heavy job that takes seconds on the one-core
// Week profile; this does the one write that must precede the blank without
// spawning anything. The subsystem job still runs afterwards and owns the
// recorded state, so it finds the flag already clear and only verifies it.
namespace TouchQuiesce {

constexpr const char *kDefaultDriverRoot =
    "/sys/bus/i2c/drivers/cyttsp5_i2c_adapter";

// Same validation as bolide-subsystemctl resolve_touch_easy_wake_file: exactly
// one device node, a cyttsp5 uevent, easy_wakeup_gesture 0x01. The write is
// only attempted while sleep_status reads "on", and success means the value
// read back is "0". requireSysDevices is false only for test trees.
bool disableEasyWake(const QString &driverRoot, bool requireSysDevices,
                     QString *reason = nullptr);

bool disableEasyWake(QString *reason = nullptr);

} // namespace TouchQuiesce

#endif // TOUCHQUIESCE_H
