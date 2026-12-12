#include "belugapanelstate.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QDebug>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <linux/fb.h>
#include <memory>
#include <sys/ioctl.h>
#include <unistd.h>
#include <utility>

namespace {

QString discoverPanelNode(const QString &graphicsClass)
{
    const QDir graphics(graphicsClass);
    QString result;
    for (const QString &node : graphics.entryList(
             {QStringLiteral("fb[0-9]*")}, QDir::Dirs)) {
        const QString base = graphics.filePath(node);
        QFile typeFile(base + QStringLiteral("/msm_fb_type"));
        if (!typeFile.open(QIODevice::ReadOnly))
            continue;
        const QString type =
            QString::fromLatin1(typeFile.read(64)).trimmed();
        if (type != QLatin1String("mipi dsi cmd panel") &&
            type != QLatin1String("mipi dsi video panel") &&
            type != QLatin1String("spi panel"))
            continue;
        if (!result.isEmpty())
            return {};
        result = node;
    }
    return result;
}

QString readAttribute(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    return QString::fromLatin1(file.read(64)).trimmed();
}

class FramebufferControl
{
public:
    explicit FramebufferControl(QString path)
        : m_path(std::move(path))
    {
    }

    ~FramebufferControl()
    {
        if (m_fd >= 0)
            ::close(m_fd);
    }

    bool setPower(bool on)
    {
        if (!ensureOpen())
            return false;
        const int blank =
            on ? FB_BLANK_UNBLANK : FB_BLANK_POWERDOWN;
        int result;
        do {
            result = ::ioctl(m_fd, FBIOBLANK, blank);
        } while (result < 0 && errno == EINTR);
        if (result < 0) {
            const int error = errno;
            qWarning().noquote() << "Framebuffer FBIOBLANK failed for"
                                 << m_path << blank << ":"
                                 << QString::fromLocal8Bit(
                                        std::strerror(error));
            return false;
        }
        return true;
    }

private:
    bool ensureOpen()
    {
        if (m_fd >= 0)
            return true;
        const QByteArray path = m_path.toLocal8Bit();
        do {
            m_fd = ::open(path.constData(), O_RDWR | O_CLOEXEC);
        } while (m_fd < 0 && errno == EINTR);
        if (m_fd >= 0)
            return true;
        const int error = errno;
        qWarning().noquote() << "Framebuffer open failed for" << m_path
                             << ":"
                             << QString::fromLocal8Bit(
                                    std::strerror(error));
        return false;
    }

    QString m_path;
    int m_fd = -1;
};

} // namespace

std::function<QString()> BelugaPanelState::discover(const QString &graphicsClass)
{
    const QString node = discoverPanelNode(graphicsClass);
    if (node.isEmpty())
        return {};
    const QString path = QDir(graphicsClass).filePath(node) +
        QStringLiteral("/show_blank_event");
    return [path]() {
        const QString state = readAttribute(path);
        if (state == QLatin1String("panel_power_on = 0"))
            return QStringLiteral("off");
        if (state == QLatin1String("panel_power_on = 1"))
            return QStringLiteral("on");
        if (state == QLatin1String("panel_power_on = 2") ||
            state == QLatin1String("panel_power_on = 3"))
            return QStringLiteral("lpm");
        return QString();
    };
}

std::function<bool(bool)> BelugaPanelState::discoverControl(
    const QString &graphicsClass, const QString &framebufferDevices)
{
    const QString node = discoverPanelNode(graphicsClass);
    if (node.isEmpty())
        return {};
    const QString path = QDir(framebufferDevices).filePath(node);
    if (!QFileInfo::exists(path))
        return {};
    auto control = std::make_shared<FramebufferControl>(path);
    return [control](bool on) {
        return control->setPower(on);
    };
}
