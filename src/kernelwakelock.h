#ifndef KERNELWAKELOCK_H
#define KERNELWAKELOCK_H

#include <QByteArray>
#include <QString>

namespace KernelWakeLock {

bool acquire(const QString &directory, const QByteArray &name,
             int timeoutMs, QString *error);
bool release(const QString &directory, const QByteArray &name,
             QString *error);

} // namespace KernelWakeLock

#endif
