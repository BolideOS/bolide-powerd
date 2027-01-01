/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "contactsink.h"
#include "notificationsink.h"
#include "phonecalendar.h"
#include "powerdclient.h"
#include "syncservice.h"
#include "systemclock.h"

#include <QCoreApplication>
#include <QDebug>
#include <QStandardPaths>

// Runs for one sync with the phone. powerd starts it once Bluetooth is up and
// hears from it when Bluetooth is no longer needed.
int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("bolide-syncd"));
    const QString dataPath =
        QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);

    PowerdClient powerd(QDBusConnection::systemBus());
    NotificationSink notifications(QDBusConnection::sessionBus(),
                                   dataPath + QLatin1String("/seen.json"));
    PhoneCalendar calendar;
    ContactSink contacts(dataPath + QLatin1String("/contacts.json"));

    SyncService service(QDBusConnection::systemBus(), dataPath, &powerd);
    service.link().setClock(SystemClock::follow);
    service.link().setSink(QStringLiteral("notifications"), &notifications);
    service.link().setSink(QStringLiteral("calendar"), &calendar);
    service.link().setSink(QStringLiteral("contacts"), &contacts);

    QObject::connect(&service, &SyncService::finished, &powerd,
                     [&powerd](const QString &result, bool phoneKnown) {
        powerd.finish(result, phoneKnown, [] { QCoreApplication::quit(); });
    });
    powerd.begin([&service](const PowerdClient::Terms *terms) {
        if (terms)
            service.start(*terms);
        else
            QCoreApplication::exit(1);
    });
    return app.exec();
}
