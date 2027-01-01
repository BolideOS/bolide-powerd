/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#ifndef CONTACTSINK_H
#define CONTACTSINK_H

#include "snapshotsink.h"

#include <QString>

// Keeps the phone's contacts in a file only the user can read:
// {"v":1, "contacts":[{"name":"...", "numbers":["..."]}]}.
class ContactSink : public SnapshotSink
{
public:
    explicit ContactSink(const QString &path) : m_path(path) {}
    void replace(const QJsonArray &items, Done done) override;

private:
    QString m_path;
};

#endif // CONTACTSINK_H
