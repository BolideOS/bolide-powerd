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
#include "unixsignalnotifier.h"

#include <QCoreApplication>
#include <QDebug>
#include <QStandardPaths>

// Runs for one sync with the phone. powerd starts it once Bluetooth is up and
// hears from it when Bluetooth is no longer needed; it ends an instant sync
// itself.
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

    bool stopped = false;
    QObject::connect(&service, &SyncService::finished, &powerd,
                     [&](const QString &result, const QStringList &apps) {
        // Whoever stopped it is not waiting for a result.
        if (stopped)
            QCoreApplication::quit();
        else
            powerd.finish(result, apps, [] { QCoreApplication::quit(); });
    });
    QObject::connect(&service, &SyncService::synced, &powerd,
                     [&powerd](const QStringList &apps) {
        powerd.finish(QStringLiteral("synced"), apps, [] {});
    });
    QObject::connect(&service, &SyncService::hold, &powerd,
                     [&powerd, &service](int ms) {
        powerd.hold(ms, [&service](int battery) {
            service.setBattery(battery);
        });
    });
    QObject::connect(&powerd, &PowerdClient::healthChanged,
                     &service, &SyncService::noteHealthData);
    QObject::connect(&service, &SyncService::searching, &powerd,
                     [&powerd, &service](bool searching) {
        powerd.setSearching(searching, [&service, searching] {
            if (searching)
                service.advertiseAgain();
        });
    });
    QObject::connect(&powerd, &PowerdClient::searchSlowed,
                     &service, &SyncService::advertiseAgain);
    service.setLiveCheck([&powerd](std::function<void(bool)> handler) {
        powerd.askLive(std::move(handler));
    });
    UnixSignalNotifier termination;
    QObject::connect(&termination, &UnixSignalNotifier::shutdownRequested,
                     &service, [&] {
        stopped = true;
        service.stop();
    });
    powerd.begin([&service](const PowerdClient::Terms *terms) {
        if (terms)
            service.start(*terms);
        else
            QCoreApplication::exit(1);
    });
    return app.exec();
}
