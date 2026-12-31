#ifndef DISPLAYBRIGHTNESS_H
#define DISPLAYBRIGHTNESS_H

#include <QObject>
#include <QString>
#include <QTimer>

// Owns the panel backlight level now that native mce is not running.
//
// The Beluga MDSS driver restores the last level written to the LED class
// device on every unblank, and the first frame after boot bypasses that
// bookkeeping. With no writer the saved level stays 0 and the panel is black
// while powerd reports it on. Levels use the mce scale, from a floor that can
// still be read indoors; the raw value written to the kernel is never 0.
class DisplayBrightness final : public QObject
{
    Q_OBJECT

public:
    enum : int {
        kMinPercent = 10,
        kMaxPercent = 100,
        kDefaultPercent = 100,
    };

    explicit DisplayBrightness(
        QString ledDirectory = QStringLiteral("/sys/class/leds/lcd-backlight"),
        QString statePath = QStringLiteral("/var/lib/bolide/display-brightness"),
        QObject *parent = nullptr);
    ~DisplayBrightness() override;

    int percent() const { return m_percent; }

    // Clamps, schedules persistence and applies the level.
    bool setPercent(int percent);
    // Writes the level only when the kernel does not already report it.
    bool apply();
    // Persists immediately when a change is pending.
    void flush();

    static int clampPercent(int percent);
    static int rawLevel(int percent, int maxBrightness);

private:
    int maxBrightness();
    bool persist();

    QString m_ledDirectory;
    QString m_statePath;
    int m_percent = kDefaultPercent;
    int m_maxBrightness = 0;
    bool m_dirty = false;
    QTimer m_persistTimer;
};

#endif // DISPLAYBRIGHTNESS_H
