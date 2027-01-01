/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#ifndef SNAPSHOTSINK_H
#define SNAPSHOTSINK_H

#include <QJsonArray>
#include <functional>

// Where a complete set from the phone ends up on the watch.
class SnapshotSink
{
public:
    using Done = std::function<void(bool ok)>;

    virtual ~SnapshotSink() = default;
    // Makes the watch show exactly these items, or changes nothing and
    // reports failure. Calls done once, maybe before it returns.
    virtual void replace(const QJsonArray &items, Done done) = 0;
};

#endif // SNAPSHOTSINK_H
