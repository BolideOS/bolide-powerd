/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "phonecalendar.h"

#include <KCalendarCore/Event>
#include <extendedcalendar.h>
#include <extendedstorage.h>

#include <QDebug>
#include <QHash>
#include <QJsonObject>
#include <QSet>
#include <QTimeZone>

namespace {

const QString kNotebookUid = QStringLiteral("bolide-phone-calendar");
// mkcal clears deleted events by id across calendars. With this prefix none of
// the user's own can be meant.
const QString kEventPrefix = QStringLiteral("bolide-phone:");

qint64 msOf(const QJsonObject &item, const QString &key)
{
    return static_cast<qint64>(item.value(key).toDouble());
}

void fill(KCalendarCore::Event &event, const QJsonObject &item)
{
    const QDateTime start = QDateTime::fromMSecsSinceEpoch(
        msOf(item, QStringLiteral("start_ms")), Qt::UTC);
    const QDateTime end = qMax(start, QDateTime::fromMSecsSinceEpoch(
        msOf(item, QStringLiteral("end_ms")), Qt::UTC));
    const bool allDay = item.value(QStringLiteral("all_day")).toBool();
    event.setAllDay(allDay);
    if (allDay) {
        // Days without a zone. The phone ends one at the next midnight, the
        // calendar on its last day.
        event.setDtStart(QDateTime(start.date(), QTime()));
        event.setDtEnd(QDateTime(
            qMax(start.date(), end.addMSecs(-1).date()), QTime()));
    } else {
        event.setDtStart(start);
        event.setDtEnd(end);
    }
    event.setSummary(item.value(QStringLiteral("title")).toString());
    event.setLocation(item.value(QStringLiteral("location")).toString());
    event.setDescription(item.value(QStringLiteral("description")).toString());
}

bool sameContent(const KCalendarCore::Event &a, const KCalendarCore::Event &b)
{
    return a.allDay() == b.allDay() && a.dtStart() == b.dtStart() &&
        a.dtEnd() == b.dtEnd() && a.summary() == b.summary() &&
        a.location() == b.location() && a.description() == b.description();
}

bool replaceEvents(const QJsonArray &items)
{
    const mKCal::ExtendedCalendar::Ptr calendar(
        new mKCal::ExtendedCalendar(QTimeZone::systemTimeZone()));
    const mKCal::ExtendedStorage::Ptr storage =
        mKCal::ExtendedCalendar::defaultStorage(calendar);
    if (!storage->open())
        return false;

    mKCal::Notebook::Ptr notebook = storage->notebook(kNotebookUid);
    if (!notebook) {
        notebook = mKCal::Notebook::Ptr(new mKCal::Notebook(
            kNotebookUid, QStringLiteral("Phone"), QString(),
            QStringLiteral("#2AA198"), false, true, false, true, true));
        if (!storage->addNotebook(notebook))
            return false;
    }
    if (!storage->loadNotebookIncidences(kNotebookUid))
        return false;

    QHash<QString, KCalendarCore::Event::Ptr> old;
    for (const KCalendarCore::Event::Ptr &event : calendar->rawEvents())
        old.insert(event->uid(), event);

    // mkcal does not write to a read-only calendar. This changes only our
    // copy: on disk it stays read-only for everyone else.
    notebook->setIsReadOnly(false);
    bool ok = true;
    QSet<QString> present;
    for (const QJsonValue &value : items) {
        const QJsonObject item = value.toObject();
        const QString id = item.value(QStringLiteral("id")).toString();
        const QString uid = kEventPrefix + id;
        if (id.isEmpty() || present.contains(uid))
            continue;
        present.insert(uid);
        const KCalendarCore::Event::Ptr event(new KCalendarCore::Event);
        event->setUid(uid);
        fill(*event, item);
        const KCalendarCore::Event::Ptr existing = old.take(uid);
        if (!existing) {
            ok = calendar->addEvent(event, kNotebookUid) && ok;
        } else if (!sameContent(*existing, *event)) {
            existing->startUpdates();
            fill(*existing, item);
            existing->endUpdates();
        }
    }
    for (const KCalendarCore::Event::Ptr &gone : qAsConst(old))
        ok = calendar->deleteEvent(gone) && ok;
    // Gone for good: these events are only a copy. mkcal saves in steps; what a
    // failure or crash leaves undone the next sync puts right.
    ok = ok && storage->save(mKCal::ExtendedStorage::PurgeDeleted);
    storage->close();
    return ok;
}

} // namespace

void PhoneCalendar::replace(const QJsonArray &items, Done done)
{
    const bool ok = replaceEvents(items);
    if (!ok)
        qWarning() << "Calendar: could not store the phone's events";
    done(ok);
}
