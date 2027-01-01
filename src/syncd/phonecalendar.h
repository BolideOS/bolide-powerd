/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#ifndef PHONECALENDAR_H
#define PHONECALENDAR_H

#include "snapshotsink.h"

// Keeps the phone's events in a read-only calendar of their own, "Phone",
// next to the user's. Only what changed is written.
class PhoneCalendar : public SnapshotSink
{
public:
    void replace(const QJsonArray &items, Done done) override;
};

#endif // PHONECALENDAR_H
