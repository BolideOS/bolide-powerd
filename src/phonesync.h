#ifndef PHONESYNC_H
#define PHONESYNC_H

#include <QDBusServiceWatcher>
#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QTimer>
#include <functional>

class QDBusConnection;
class RadioController;
class SubsystemController;

// One sync with the phone, from turning Bluetooth on to turning it off again.
// The work is done by bolide-syncd, which runs only for that long: it is
// started once Bluetooth is up, asks for the terms with begin() and reports
// with finish(). A sync that goes silent is ended here.
//
// Bluetooth is switched off afterwards only if the sync switched it on and the
// user has not asked for it since.
class PhoneSync : public QObject
{
    Q_OBJECT
    Q_DISABLE_COPY(PhoneSync)

public:
    // "start" or "stop" the sync service.
    using Service = std::function<void(const QString &action)>;

    struct Timing {
        int bluetoothMs = 2 * 60 * 1000;
        int beginMs = 40 * 1000;
        // Past bolide-syncd's own limit of ten minutes.
        int syncMs = 11 * 60 * 1000;
    };

    PhoneSync(RadioController *radios, SubsystemController *subsystems,
              const QString &statePath, QObject *parent = nullptr);
    ~PhoneSync() override;

    void setService(Service service);
    void setTiming(const Timing &timing);
    // To notice when bolide-syncd dies without a word.
    void setBusConnection(const QDBusConnection &bus);
    // True while something else needs Bluetooth, such as playing audio.
    void setBusyGuard(std::function<bool()> busy);
    // The system would suspend in the middle of a sync. Timed, like every
    // lock powerd takes.
    void setWakeLockDirectory(const QString &directory);

    // Reason is "scheduled" or "manual". Returns what happened to Bluetooth:
    // "started", "already_on", "airplane" or "failed"; or "running".
    QString request(const QString &reason);
    bool active() const { return m_stage != Stage::Idle; }

    // For bolide-syncd. The reply says why it runs.
    QJsonObject begin(const QString &caller);
    // Result is "synced", "incomplete", "no_phone" or "failed". phoneKnown
    // says whether a paired phone is worth waiting for when the user turns
    // Bluetooth on.
    void finish(const QString &result, bool phoneKnown);

    QJsonObject toJson() const;

signals:
    void changed();
    void finished();

private:
    enum class Stage { Idle, WaitingForBluetooth, Starting, Syncing };

    void load();
    void save() const;
    void enter(Stage stage, int limitMs);
    void startService(const QString &reason);
    void end(const QString &result);
    void onBluetoothState(const QString &state);
    void holdWakeLock(int ms);
    void releaseWakeLock();

    RadioController *m_radios;
    SubsystemController *m_subsystems;
    QString m_statePath;
    Service m_service;
    Timing m_timing;
    std::function<bool()> m_busy;
    QDBusServiceWatcher m_watcher;
    QString m_wakeLockDirectory;
    bool m_wakeLockHeld = false;

    Stage m_stage = Stage::Idle;
    QTimer m_limit;
    QString m_reason;

    bool m_phoneKnown = false;
    QString m_lastResult;
    qint64 m_lastMs = 0;
    // The last time data was exchanged, whatever happened since.
    qint64 m_lastSyncedMs = 0;
};

#endif // PHONESYNC_H
