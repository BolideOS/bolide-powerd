#ifndef CLOCKSETTINGSWATCHER_H
#define CLOCKSETTINGSWATCHER_H

#include <QDBusConnection>
#include <QObject>

// Says when timed has changed the time or the time zone.
class ClockSettingsWatcher : public QObject
{
    Q_OBJECT
    Q_DISABLE_COPY(ClockSettingsWatcher)

public:
    explicit ClockSettingsWatcher(QDBusConnection bus,
                                  QObject *parent = nullptr)
        : QObject(parent)
    {
        bus.connect(QString(), QStringLiteral("/com/nokia/time"),
                    QStringLiteral("com.nokia.time"),
                    QStringLiteral("settings_changed"),
                    this, SIGNAL(changed()));
    }

signals:
    void changed();
};

#endif // CLOCKSETTINGSWATCHER_H
