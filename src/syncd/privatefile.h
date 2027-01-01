/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#ifndef PRIVATEFILE_H
#define PRIVATEFILE_H

#include <QJsonDocument>
#include <QJsonObject>
#include <QString>

// JSON files only their owner can read, replaced in one step.
namespace PrivateFile {

QJsonObject read(const QString &path);
bool write(const QString &path, const QJsonDocument &content);

} // namespace PrivateFile

#endif // PRIVATEFILE_H
