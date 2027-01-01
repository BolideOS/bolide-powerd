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
const QString kForgotten = QStringLiteral("forgotten");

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
    for (const QJsonValue &phone : root.value(kForgotten).toArray())
        m_forgotten.append(phone.toString());
}

bool SyncState::setDigest(const QString &set, const QString &digest)
{
    if (digest.isEmpty())
        m_digests.remove(set);
    else
        m_digests.insert(set, digest);
    return save();
}

void SyncState::addPhone(const QString &address)
{
    if (address.isEmpty() || m_phones.contains(address))
        return;
    m_phones.append(address);
    m_forgotten.removeAll(address);
    save();
}

bool SyncState::noteCompleted(const QString &channel)
{
    if (m_channels.contains(channel))
        return false;
    m_channels.insert(channel);
    save();
    return true;
}

void SyncState::forgetPhone(const QString &address)
{
    if (m_phones.removeAll(address) == 0)
        return;
    m_forgotten.append(address);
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
        {kPhones, QJsonArray::fromStringList(m_phones)},
        {kForgotten, QJsonArray::fromStringList(m_forgotten)}}));
}
