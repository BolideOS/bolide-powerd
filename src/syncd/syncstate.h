/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#ifndef SYNCSTATE_H
#define SYNCSTATE_H

#include <QJsonObject>
#include <QSet>
#include <QString>
#include <QStringList>

// What bolide-syncd remembers between runs: the digest of every set it stored,
// the channels that have completed a sync, and the phones they came from.
class SyncState
{
public:
    explicit SyncState(const QString &path);

    QJsonObject digests() const { return m_digests; }
    // An empty digest says the set is not stored, or not completely.
    bool setDigest(const QString &set, const QString &digest);

    QSet<QString> channels() const { return m_channels; }
    // Those that were let in while the user was pairing, or that have completed a
    // sync.
    QStringList phones() const { return m_phones; }
    void addPhone(const QString &address);
    // Whether that is a new one.
    bool noteCompleted(const QString &channel);
    void forgetPhone(const QString &address);
    bool wasForgotten(const QString &address) const
    {
        return m_forgotten.contains(address);
    }

private:
    bool save() const;

    QString m_path;
    QJsonObject m_digests;
    QSet<QString> m_channels;
    QStringList m_phones;
    QStringList m_forgotten;
};

#endif // SYNCSTATE_H
