#ifndef TOUCHQUIESCE_H
#define TOUCHQUIESCE_H

#include <QString>

// In-process easy-wake switch for the cyttsp5 touch controller.
//
// With easy_wakeup_enable set the controller keeps scanning slowly behind a
// dark panel and a tap wakes the watch; cleared, it sleeps. It ignores the
// write once it sleeps with the panel, so the flag has to be set before the
// panel blank. This does that one write without spawning anything.
namespace TouchQuiesce {

constexpr const char *kDefaultDriverRoot =
    "/sys/bus/i2c/drivers/cyttsp5_i2c_adapter";

// Same validation as bolide-subsystemctl resolve_touch_easy_wake_file: exactly
// one device node, a cyttsp5 uevent, easy_wakeup_gesture 0x01. The write is
// only attempted while sleep_status reads "on", and success means the value
// reads back as asked. requireSysDevices is false only for test trees.
bool setEasyWake(bool enable, const QString &driverRoot,
                 bool requireSysDevices, QString *reason = nullptr);

bool setEasyWake(bool enable, QString *reason = nullptr);

} // namespace TouchQuiesce

#endif // TOUCHQUIESCE_H
