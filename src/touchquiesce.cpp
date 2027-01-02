#include "touchquiesce.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>

namespace {

bool readTrimmed(const QString &path, QString *value)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Unbuffered))
        return false;
    *value = QString::fromUtf8(file.readAll()).trimmed();
    return true;
}

bool fail(QString *reason, const char *text)
{
    if (reason)
        *reason = QLatin1String(text);
    return false;
}

} // namespace

namespace TouchQuiesce {

bool setEasyWake(bool enable, const QString &driverRoot,
                 bool requireSysDevices, QString *reason)
{
    const QByteArray wanted(enable ? "1" : "0");
    const QDir root(driverRoot);
    if (!root.exists())
        return fail(reason, "touch-driver-missing");

    QString device;
    int count = 0;
    const auto entries = root.entryInfoList(
        QDir::AllEntries | QDir::NoDotAndDotDot, QDir::Name);
    for (const QFileInfo &entry : entries) {
        if (!QFileInfo::exists(
                entry.filePath() + QLatin1String("/easy_wakeup_enable")))
            continue;
        ++count;
        device = entry.filePath();
    }
    if (count == 0)
        return fail(reason, "touch-node-missing");
    if (count != 1)
        return fail(reason, "touch-node-ambiguous");

    const QString resolved = QFileInfo(device).canonicalFilePath();
    if (resolved.isEmpty())
        return fail(reason, "touch-device-unresolvable");
    if (requireSysDevices &&
        !resolved.startsWith(QLatin1String("/sys/devices/")))
        return fail(reason, "touch-node-outside-allowlist");

    QFile uevent(device + QLatin1String("/uevent"));
    if (!uevent.open(QIODevice::ReadOnly | QIODevice::Unbuffered))
        return fail(reason, "touch-driver-uevent-mismatch");
    bool driverMatches = false;
    for (const QByteArray &line : uevent.readAll().split('\n')) {
        if (line == "DRIVER=cyttsp5_i2c_adapter")
            driverMatches = true;
    }
    if (!driverMatches)
        return fail(reason, "touch-driver-uevent-mismatch");

    QString value;
    if (!readTrimmed(device + QLatin1String("/easy_wakeup_gesture"), &value) ||
        value != QLatin1String("0x01"))
        return fail(reason, "touch-easy-wake-gesture-not-one");

    const QString node = device + QLatin1String("/easy_wakeup_enable");
    if (!readTrimmed(node, &value))
        return fail(reason, "touch-read-failed");
    if (value == QLatin1String(wanted))
        return true;

    // The controller drops the write once it is asleep, so refuse to try then.
    if (!readTrimmed(device + QLatin1String("/sleep_status"), &value))
        return fail(reason, "touch-sleep-status-read-failed");
    if (value != QLatin1String("on"))
        return fail(reason, "touch-asleep");

    QFile out(node);
    if (!out.open(QIODevice::WriteOnly | QIODevice::Unbuffered))
        return fail(reason, "touch-node-not-writable");
    const bool written = out.write(wanted + '\n') == 2;
    out.close();
    if (!written)
        return fail(reason, "touch-write-failed");
    if (!readTrimmed(node, &value))
        return fail(reason, "touch-read-failed");
    if (value != QLatin1String(wanted))
        return fail(reason, "touch-readback-mismatch");
    return true;
}

bool setEasyWake(bool enable, QString *reason)
{
    return setEasyWake(
        enable, QString::fromLatin1(kDefaultDriverRoot), true, reason);
}

} // namespace TouchQuiesce
