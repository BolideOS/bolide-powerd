/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "contactsink.h"

#include "privatefile.h"

namespace {

constexpr int kMaxContacts = 2000;

} // namespace

void ContactSink::replace(const QJsonArray &items, Done done)
{
    QJsonArray contacts;
    for (const QJsonValue &item : items) {
        if (contacts.size() == kMaxContacts)
            break;
        const QJsonObject contact = item.toObject();
        QJsonArray numbers;
        for (const QJsonValue &number :
             contact.value(QStringLiteral("numbers")).toArray()) {
            if (!number.toString().isEmpty())
                numbers.append(number.toString());
        }
        const QString name = contact.value(QStringLiteral("name")).toString();
        if (!name.isEmpty() || !numbers.isEmpty())
            contacts.append(QJsonObject{{QStringLiteral("name"), name},
                                        {QStringLiteral("numbers"), numbers}});
    }
    done(PrivateFile::write(m_path, QJsonDocument(QJsonObject{
        {QStringLiteral("v"), 1},
        {QStringLiteral("contacts"), contacts}})));
}
