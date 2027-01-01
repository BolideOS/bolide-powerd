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
// An instant sync (setLive) is the one without an end. Bluetooth is then on as
// the user's own request and stays on; while that is switched off, or in
// airplane mode, the sync is paused. bolide-syncd keeps running and asks with
// hold() for the system to stay awake, only while the phone is talking.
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
    };
    // Tells whether anything is connected to Bluetooth or looking for it.
    using Probe =
        std::function<void(std::function<void(HelperProbe::Activity)>)>;

    struct Timing {
        int bluetoothMs = 2 * 60 * 1000;
        int beginMs = 40 * 1000;
        // Past bolide-syncd's own limit of ten minutes.
        int syncMs = 11 * 60 * 1000;
        // To turn Bluetooth off again.
        int closingMs = 30 * 1000;
        // Before an instant sync that broke is started again; doubles each
        // time up to the longest.
        int retryMs = 5 * 1000;
        int longestRetryMs = 15 * 60 * 1000;
        // Between two healthChanged() that are not urgent.
        int healthMs = 15 * 60 * 1000;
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
    // pair and for that ends any other sync first. Returns what happened to Bluetooth:
    // "started", "already_on", "airplane" or "failed"; or "running".
    // "manual" and "pairing" interrupt an instant sync, which then goes on.
    QString request(const QString &reason);
    void setLive(bool wanted);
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
    // Bluetooth on. "synced" does not end an
    // instant sync, only the hold() on it.
    void finish(const QString &caller, const QString &result,
                const QStringList &apps);
    // Keeps the system and the user's session up this much longer, from now.
    void hold(int ms);
    // There is health data the phone has not seen.
    void noteHealthData(bool urgent);

    QJsonObject toJson() const;

signals:
    void changed();
    void finished();
    void healthChanged();

private:
    enum class Stage {
        Idle, WaitingForBluetooth, Starting, Syncing, Closing,
        // An instant sync only.
        Live, Retrying
    };

    void load();
    void save() const;
    void enter(Stage stage, int limitMs);
    void startService();
    void end(const QString &result);
    void fail(const char *why);
    void record(const QString &result);
    void onLimit();
    bool isLive() const;
    void goLive();
    void startLive();
    void stopLive();
    void retryLive();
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
    bool m_bluetoothUp = false;
    bool m_opened = false;

    bool m_live = false;
    // Requested for when the running one has ended.
    QString m_next;
    int m_failures = 0;
    qint64 m_healthToldMs = 0;

    bool m_phoneKnown = false;
    QStringList m_apps;
    QString m_lastResult;
    qint64 m_lastMs = 0;
    // The last time data was exchanged, whatever happened since.
    qint64 m_lastSyncedMs = 0;
};

#endif // PHONESYNC_H
