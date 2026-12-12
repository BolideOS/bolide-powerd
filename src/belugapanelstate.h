#ifndef BELUGAPANELSTATE_H
#define BELUGAPANELSTATE_H

#include <QString>
#include <functional>

namespace BelugaPanelState {

// No writes or cached values: each invocation reads the selected MDSS panel.
std::function<QString()> discover(
    const QString &graphicsClass = QStringLiteral("/sys/class/graphics"));

// The selected framebuffer is opened lazily on the first transition and then
// retained for the lifetime of the callback.
std::function<bool(bool)> discoverControl(
    const QString &graphicsClass = QStringLiteral("/sys/class/graphics"),
    const QString &framebufferDevices = QStringLiteral("/dev"));

} // namespace BelugaPanelState

#endif // BELUGAPANELSTATE_H
