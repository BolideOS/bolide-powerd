/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "bluetoothactivity.h"

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <fcntl.h>

namespace {

constexpr int kMostStateBytes = 64 * 1024;

QStringList syncPhones(const QString &statePath)
{
    // The user's own file: it could be anything.
    const int fd = ::open(QFile::encodeName(statePath).constData(),
                          O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    QFile file;
    if (fd < 0 || !file.open(fd, QIODevice::ReadOnly,
                             QFileDevice::AutoCloseHandle))
        return {};
    QStringList phones;
    const QJsonObject state =
        QJsonDocument::fromJson(file.read(kMostStateBytes)).object();
    for (const QJsonValue &phone :
         state.value(QStringLiteral("phones")).toArray())
        phones.append(phone.toString());
    return phones;
}

} // namespace

void probeBluetooth(QObject *parent, const QString &program,
                    const QString &syncStatePath,
                    std::function<void(HelperProbe::Activity)> report)
{
    HelperProbe::run(parent, program, std::move(report),
                     syncPhones(syncStatePath));
}
