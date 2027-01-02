#ifndef PHONESYNC_H
#define PHONESYNC_H

#include "helperprobe.h"

#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <functional>

class RadioController;
class SubsystemController;

// One sync with the phone, from turning Bluetooth on to turning it off again.
// The work is done by bolide-syncd, which runs only for that long: it is
// started once Bluetooth is up, asks for the terms with begin() and reports
// with finish(). A sync that goes silent is ended here.
//
// The sync has a Bluetooth requirement of its own, so what the user, a workout
// or a profile asked for is never touched. If something else has come to use
// Bluetooth by the end, such as headphones, it is left to the idle shutdown.
//
// An instant sync (setLive) is the one without an end. bolide-syncd keeps running
// and asks with hold() for the system and the session to stay up, only while the
// phone is talking. The sync is paused, with its requirement gone, in airplane
// mode, while Bluetooth is switched off, while setYield() says so, and after it
// failed three times.
//
// A new phone can pair only for five minutes after request("pairing"). That time
// is kept here, and never extended.
class PhoneSync : public QObject
{
    Q_OBJECT
    Q_DISABLE_COPY(PhoneSync)

public:
    struct Service {
        // Starts the sync service and calls back once it has ended, or could
        // not start.
        std::function<void(std::function<void()> ended)> start;
        std::function<void()> stop;
        // A new phone can pair from now on, for this long at most.
        std::function<void(int seconds, std::function<void()> failed)>
            openPairing;
        // No new phone can pair any more, whatever the service did.
        std::function<void()> endPairing;
        // How easily a phone finds the watch: often, for this long (0: until
        // told otherwise), or rarely.
        std::function<void(bool often, int limitMs)> search;
        // Whether a phone that connects may be as fast as it likes.
        std::function<void(bool may)> fastPhone;
    };
    // Tells whether anything but the phone is connected to Bluetooth or looking
    // for it.
    using Probe =
        std::function<void(std::function<void(HelperProbe::Activity)>)>;

    struct Timing {
        int bluetoothMs = 2 * 60 * 1000;
        int beginMs = 40 * 1000;
        // Past bolide-syncd's own limit of ten minutes.
        int syncMs = 11 * 60 * 1000;
        // For the service to end, and then to turn Bluetooth off.
        int closingMs = 30 * 1000;
        // Before asking again what uses Bluetooth, when that is not clear.
        int probeMs = 2 * 1000;
        int pairingMs = 5 * 60 * 1000;
        // An instant sync is easy to find for this long.
        int searchMs = 2 * 60 * 1000;
    };

    PhoneSync(RadioController *radios, SubsystemController *subsystems,
              const QString &statePath, QObject *parent = nullptr);
    ~PhoneSync() override;

    void setService(Service service);
    void setTiming(const Timing &timing);
    void setProbe(Probe probe);
    // The system would suspend in the middle of a sync. Timed, like every
    // lock powerd takes.
    void setWakeLockDirectory(const QString &directory);

    // Reason is "scheduled", "manual" or "pairing", which lets a new phone
    // pair and for that ends any other sync first. Returns what happened to
    // Bluetooth: "started", "already_on", "airplane" or "failed"; or "running".
    QString request(const QString &reason);
    void cancelPairing();
    void setLive(bool wanted);
    // Why an instant sync has to wait now, such as "low_battery"; empty when it
    // need not.
    void setYield(const QString &why);
    // The watch is in use: an instant sync that gave up gets another try.
    void wake();
    // Data is moving, or Bluetooth is starting or stopping for it.
    bool active() const;

    // For bolide-syncd. Only the first to begin after the service was started
    // is listened to, by its unique bus name; begin() gives anyone else an
    // empty object. The terms are the reason ("instant" too), as "opened"
    // whether Bluetooth is on only for this sync, and as "live" whether an
    // instant one runs or follows.
    QJsonObject begin(const QString &caller);
    // Whether the caller is in charge of the running sync.
    bool servedBy(const QString &caller) const;
    // Result is "synced", "incomplete", "no_phone" or "failed"; anything else
    // counts as "failed". Apps are those that have synced with a phone that is
    // still paired; with any, it is worth waiting for when the user turns
    // Bluetooth on. "synced" does not end an instant sync, only the hold() on it.
    void finish(const QString &caller, const QString &result,
                const QStringList &apps);
    // Keeps the system and the user's session up this much longer, from now.
    void hold(int ms);
    // An instant sync has lost its phone, or got it back.
    void setSearching(bool searching);
    // There is health data the phone has not seen.
    void noteHealthData(bool urgent);

    QJsonObject toJson() const;

signals:
    void changed();
    void finished();
    // For the phone, soon if it is urgent. Only during an instant sync.
    void healthChanged(bool urgent);

private:
    enum class Stage {
        Idle, WaitingForBluetooth, Starting, Syncing, Closing,
        // An instant sync only.
        Live
    };

    void load();
    void save() const;
    void enter(Stage stage, int limitMs);
    void startService();
    void end(const QString &result);
    void fail(const char *why);
    void record(const QString &result);
    void onLimit();
    QString start(const QString &reason);
    void stop(const QString &result);
    void endPairing(const QString &result);
    bool isLive() const;
    QString whyPaused() const;
    bool canGoLive() const { return m_live && whyPaused().isEmpty(); }
    void updateLive();
    void search(bool often);
    void serviceEnded();
    void probe(int triesLeft);
    void releaseBluetooth(bool inUse);
    void close();
    void onBluetoothState(const QString &state);
    void holdWakeLock(int ms);
    void releaseWakeLock();

    RadioController *m_radios;
    SubsystemController *m_subsystems;
    QString m_statePath;
    Service m_service;
    Timing m_timing;
    Probe m_probe;
    QString m_wakeLockDirectory;
    bool m_wakeLockHeld = false;

    Stage m_stage = Stage::Idle;
    QTimer m_limit;
    QString m_reason;
    QString m_caller;
    // Tells an answer to this sync from one to an earlier sync.
    quint64 m_serial = 0;
    bool m_serviceRuns = false;
    bool m_failed = false;
    bool m_bluetoothUp = false;
    bool m_opened = false;

    // Runs while a new phone can pair, or will once Bluetooth is up.
    QTimer m_pairing;
    bool m_live = false;
    bool m_switchedOff = false;
    bool m_handingOver = false;
    QString m_yield;
    int m_failures = 0;

    bool m_phoneKnown = false;
    QStringList m_apps;
    QString m_lastResult;
    qint64 m_lastMs = 0;
    // The last time data was exchanged, whatever happened since.
    qint64 m_lastSyncedMs = 0;
};

#endif // PHONESYNC_H
