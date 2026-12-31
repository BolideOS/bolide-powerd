#ifndef HEARTRATESTRAP_H
#define HEARTRATESTRAP_H

#include <QDBusConnection>
#include <QDBusObjectPath>
#include <QJsonObject>
#include <QMap>
#include <QObject>
#include <QTimer>
#include <QVariantMap>

#include <functional>
#include <memory>

class QDBusMessage;
class QDBusServiceWatcher;
class SubsystemController;

typedef QMap<QString, QVariantMap> StrapInterfaces;
typedef QMap<QDBusObjectPath, StrapInterfaces> StrapObjects;

// A Bluetooth LE heart rate strap (Heart Rate Service, 0x180D), used while a
// workout records heart rate continuously, or for a short check from Settings.
//
// Bluetooth is requested, BlueZ followed and the strap connected only for that
// time; otherwise nothing here runs. Everything is asynchronous. advance()
// looks at what BlueZ currently has and takes the next step, so a lost link, a
// restarted bluetoothd or a strap put on late need no handling of their own.
//
// Airplane mode denies the request for Bluetooth; readings then simply don't
// come, and the workout stays on the watch's own sensor.
class HeartRateStrap : public QObject
{
    Q_OBJECT

public:
    enum class Workout { None, Paused, Running };

    struct Timing {
        int checkMs = 60000;
        // A pause this long lets go of the strap and of Bluetooth.
        int pauseMs = 120000;
        // Bluetooth takes about 15 s to come up.
        int startMs = 40000;
        int searchMs = 30000;
        int retryMinMs = 5000;
        int retryMaxMs = 120000;
        // A strap sends about one reading a second.
        int readingMs = 10000;
    };

    HeartRateStrap(SubsystemController *subsystems,
                   const QString &settingsPath, const QDBusConnection &bus,
                   QObject *parent = nullptr);
    ~HeartRateStrap() override;

    // Uses this strap from now on and checks it; an empty address forgets the
    // one there is.
    bool setStrap(const QString &address, const QString &name);
    // Connects for a minute to show that the strap works.
    bool check();
    void setWorkout(Workout workout);

    // {address, name, state, bpm, last_check}. state is "none", "idle",
    // "starting", "searching", "connecting", "connected" or "unavailable" (no
    // Bluetooth). bpm is 0 without a current reading. last_check is "ok" once
    // the strap gave a reading, "failed" when a check ended without one.
    QJsonObject state() const;

    void setTiming(const Timing &timing);

    // The Heart Rate Measurement characteristic: the rate, or 0 when the strap
    // says it isn't touching skin or the value makes no sense.
    static int parseMeasurement(const QByteArray &value);

signals:
    // Anything in state() changed.
    void changed();
    void reading(int bpm, qint64 observedAtMs);

private slots:
    void onPropertiesChanged(const QDBusMessage &message);
    void onInterfacesAdded(const QDBusMessage &message);
    void onInterfacesRemoved(const QDBusMessage &message);

private:
    typedef std::function<void(bool ok, const QDBusMessage &reply)> Done;

    bool wanted() const;
    void advance();
    void tryNow();
    void retryLater();
    void follow();
    void release();
    void load();
    void forgetBluez();
    void subscribe(bool on);
    void startSearch(const QString &adapter);
    void stopSearch();
    void disconnectAndRetry(const QString &device);
    void onSilence();
    void onMeasurement(const QByteArray &value);
    void setStatus(const QString &status);
    void setBpm(int bpm);

    void addObject(const QString &path, const StrapInterfaces &interfaces);
    QString findObject(const QString &interface) const;
    QString findDevice() const;
    QString findMeasurement(const QString &device) const;
    QVariant property(const QString &path, const QString &interface,
                      const QString &name) const;
    void setProperty(const QString &path, const QString &interface,
                     const QString &name);

    // One call at a time. `late` runs instead of `done` when a call that was
    // given up on succeeds after all.
    void call(const QString &path, const QString &interface,
              const QString &method, const QVariantList &arguments,
              int timeoutMs, Done done,
              std::function<void()> late = nullptr);
    void send(const QString &path, const QString &interface,
              const QString &method);

    void restore();
    bool save(const QString &address, const QString &name) const;

    SubsystemController *m_subsystems;
    QString m_settingsPath;
    QDBusConnection m_bus;
    std::unique_ptr<QDBusServiceWatcher> m_watcher;
    Timing m_timing;

    QString m_address;
    QString m_name;
    QString m_status;
    QString m_lastCheck;
    int m_bpm = 0;

    Workout m_workout = Workout::None;
    QTimer m_checkTimer;
    QTimer m_pauseTimer;
    QTimer m_startTimer;
    QTimer m_searchTimer;
    QTimer m_retryTimer;
    QTimer m_readingTimer;
    int m_retryMs = 0;

    // What BlueZ has, while following it.
    QMap<QString, StrapInterfaces> m_objects;
    bool m_following = false;
    bool m_busy = false;
    bool m_searching = false;
    // The measurement characteristic BlueZ notifies us about.
    QString m_notifying;
    quint64 m_generation = 0;
};

#endif // HEARTRATESTRAP_H
