#include "kernelwakelock.h"

#include <QFile>

namespace {

bool writeCommand(const QString &path, const QByteArray &command,
                  QString *error)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Unbuffered |
                   QIODevice::ExistingOnly)) {
        if (error)
            *error = file.errorString();
        return false;
    }
    if (file.write(command) != command.size()) {
        if (error)
            *error = file.error() == QFileDevice::NoError
                ? QStringLiteral("short wake-lock write") : file.errorString();
        return false;
    }
    if (error)
        error->clear();
    return true;
}

} // namespace

bool KernelWakeLock::acquire(
    const QString &directory, const QByteArray &name,
    int timeoutMs, QString *error)
{
    if (timeoutMs <= 0 || name.isEmpty()) {
        if (error)
            *error = QStringLiteral("invalid timed wake-lock request");
        return false;
    }
    // Android's kernel wake_lock timeout is nanoseconds, not milliseconds.
    return writeCommand(directory + QStringLiteral("/wake_lock"),
                        name + ' ' +
                            QByteArray::number(qint64(timeoutMs) * 1000000LL),
                        error);
}

bool KernelWakeLock::release(
    const QString &directory, const QByteArray &name, QString *error)
{
    return writeCommand(directory + QStringLiteral("/wake_unlock"),
                        name, error);
}
