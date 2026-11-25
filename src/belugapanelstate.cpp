#include "belugapanelstate.h"

#include <QDir>
#include <QFile>

namespace {

QString readAttribute(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    return QString::fromLatin1(file.read(64)).trimmed();
}

} // namespace

std::function<QString()> BelugaPanelState::discover(const QString &graphicsClass)
{
    const QDir graphics(graphicsClass);
    QString path;
    for (const QString &node : graphics.entryList({QStringLiteral("fb[0-9]*")}, QDir::Dirs)) {
        const QString base = graphics.filePath(node);
        const QString type = readAttribute(base + QStringLiteral("/msm_fb_type"));
        if (type != QLatin1String("mipi dsi cmd panel") &&
            type != QLatin1String("mipi dsi video panel") &&
            type != QLatin1String("spi panel"))
            continue;
        if (!path.isEmpty())
            return {}; // No guess on a multi-panel device.
        path = base + QStringLiteral("/show_blank_event");
    }
    if (path.isEmpty())
        return {};
    return [path]() {
        const QString state = readAttribute(path);
        if (state == QLatin1String("panel_power_on = 0"))
            return QStringLiteral("off");
        if (state == QLatin1String("panel_power_on = 1"))
            return QStringLiteral("on");
        // The driver also reports LP1/LP2; neither proves on or off.
        return QString();
    };
}
