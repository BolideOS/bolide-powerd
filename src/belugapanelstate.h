#ifndef BELUGAPANELSTATE_H
#define BELUGAPANELSTATE_H

#include <QString>
#include <functional>

namespace BelugaPanelState {

// No writes or cached values: each invocation reads the selected MDSS panel.
std::function<QString()> discover(
    const QString &graphicsClass = QStringLiteral("/sys/class/graphics"));

} // namespace BelugaPanelState

#endif // BELUGAPANELSTATE_H
