/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "syncstate.h"

#include "privatefile.h"

#include <QJsonArray>

namespace {

const QString kDigests = QStringLiteral("digests");
const QString kChannels = QStringLiteral("channels");
const QString kPhones = QStringLiteral("phones");

} // namespace

SyncState::SyncState(const QString &path)
    : m_path(path)
{
    const QJsonObject root = PrivateFile::read(path);
    m_digests = root.value(kDigests).toObject();
    for (const QJsonValue &channel : root.value(kChannels).toArray())
        m_channels.insert(channel.toString());
    for (const QJsonValue &phone : root.value(kPhones).toArray())
        m_phones.append(phone.toString());
}

bool SyncState::setDigest(const QString &set, const QString &digest)
{
    if (digest.isEmpty())
        m_digests.remove(set);
    else
        m_digests.insert(set, digest);
    return save();
}

bool SyncState::noteCompleted(const QString &channel,
                              const QString &phoneAddress)
{
    const bool newPhone =
        !phoneAddress.isEmpty() && !m_phones.contains(phoneAddress);
    if (m_channels.contains(channel) && !newPhone)
        return false;
    m_channels.insert(channel);
    if (newPhone)
        m_phones.append(phoneAddress);
    save();
    return true;
}

void SyncState::forgetPhones(const QStringList &addresses)
{
    bool changed = false;
    for (const QString &address : addresses)
        changed = m_phones.removeAll(address) > 0 || changed;
    if (!changed)
        return;
    // The next phone may have other apps.
    if (m_phones.isEmpty())
        m_channels.clear();
    save();
}

bool SyncState::save() const
{
    return PrivateFile::write(m_path, QJsonDocument(QJsonObject{
        {kDigests, m_digests},
        {kChannels, QJsonArray::fromStringList(m_channels.values())},
        {kPhones, QJsonArray::fromStringList(m_phones)}}));
}
