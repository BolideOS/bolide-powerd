#include "sensorfwbackend.h"
#include <QCoreApplication>
#include <QDateTime>
#include <QFile>
#include <QStorageInfo>
#include <QTemporaryDir>
#include <csignal>
#include <sys/stat.h>
#include <time.h>

using Reading = SensorController::SensorReading;
static volatile sig_atomic_t stopping = 0;
static void stop(int) { stopping = 1; }

static qint64 elapsedClock()
{
    timespec t{};
    clock_gettime(CLOCK_BOOTTIME, &t); // includes time suspended
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

static qint64 sysfsNumber(const char *name)
{
    QFile f(QStringLiteral("/sys/class/power_supply/battery/") + name);
    if (!f.open(QIODevice::ReadOnly)) return -1;
    bool ok;
    const qint64 n = f.readAll().trimmed().toLongLong(&ok);
    return ok && n >= 0 ? n : -1;
}

static int battery()
{
    const qint64 n = sysfsNumber("capacity");
    return n <= 100 ? int(n) : -1;
}

// Both files accept one token; the lock expires by itself if we are killed.
static bool powerControl(const char *path, const QByteArray &token)
{
    QFile f(path);
    return f.open(QIODevice::WriteOnly | QIODevice::Unbuffered)
        && f.write(token) == token.size();
}

struct Capture {
    QFile file;
    int motion = 0, goodHr = 0;
    bool failed = false;
    qint64 limit = 384 * 1024 * 1024; // 12 h of 100 Hz motion is about 290 MB

    bool start(const QString &path)
    {
        file.setFileName(path);
        if (!file.open(QIODevice::WriteOnly | QIODevice::NewOnly)) return false;
        write("utc_ms,type,sensor_us,x,y,z,bpm,quality,valid,battery_pct,charge_uah");
        return !failed;
    }
    void write(QByteArray row)
    {
        row += '\n';
        if (!failed && (file.pos() + row.size() > limit || file.write(row) != row.size()))
            failed = true;
    }
    void accel(const Reading &r)
    {
        if (!r.valid || !r.fresh) return;
        write(QByteArray::number(r.observedAtMs) + ",acc," + QByteArray::number(r.hardwareTimestampUs)
              + ',' + QByteArray::number(r.x, 'g', 9) + ',' + QByteArray::number(r.y, 'g', 9)
              + ',' + QByteArray::number(r.z, 'g', 9) + ",,,1,,");
        ++motion;
    }
    void hr(const Reading &r)
    {
        // Only called on live signals. Equal consecutive BPMs are useful too.
        write(QByteArray::number(r.observedAtMs) + ",hr,,,,," + QByteArray::number(r.value)
              + ',' + QByteArray::number(r.quality) + (r.valid ? ",1,," : ",0,,"));
        if (r.valid) ++goodHr;
    }
    bool checkpoint(int level, qint64 chargeUah)
    {
        write(QByteArray::number(QDateTime::currentMSecsSinceEpoch()) + ",battery,,,,,,,,"
              + QByteArray::number(level) + ',' + QByteArray::number(chargeUah));
        return file.flush() && !failed && level > 20;
    }
};

static int simulate()
{
    QTemporaryDir dir;
    Capture c, duplicate;
    if (!dir.isValid() || !c.start(dir.filePath("test.csv")) || duplicate.start(c.file.fileName())) return 1;
    Reading r;
    r.valid = true;
    c.accel(r);
    r.fresh = true;
    r.x = -0.5;
    r.value = 63;
    r.quality = 0;
    for (int i = 0; i < 8 * 3600 * 5; ++i) {
        r.observedAtMs = 1798500000000LL + i * 200LL;
        r.hardwareTimestampUs = i * 200000ULL;
        c.accel(r);
        if (i % 5 == 0) c.hr(r);
    }
    r.fresh = false;
    c.hr(r);
    r.valid = false;
    c.hr(r);
    if (c.motion != 144000 || c.goodHr != 28801 || !c.checkpoint(21, 64000)
        || c.checkpoint(20, -1)) return 2;
    c.limit = c.file.pos();
    if (c.checkpoint(90, 280000) || !c.failed) return 3;
    QFile in(c.file.fileName());
    if (!in.open(QIODevice::ReadOnly)) return 4;
    int lines = 0;
    QByteArray last;
    while (!in.atEnd()) {
        const auto row = in.readLine();
        if (row.count(',') != 10 || (lines == 1 && !row.contains(",acc,0,-0.5,0,0,,,1,,"))
            || (lines == 2 && !row.contains(",hr,,,,,63,0,1,,"))) return 5;
        last = row;
        ++lines;
    }
    if (!last.endsWith(",20,-1\n")) return 7;
    return lines == 172805 ? 0 : 6;
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    umask(0077);
    if (argc == 2 && app.arguments()[1] == "--self-test") return simulate();
    const QStringList args = app.arguments();
    const int minutes = argc >= 3 ? args[1].toInt() : 0;
    const int motionMs = argc >= 4 ? args[3].toInt() : 200;
    const bool keepAwake = argc >= 5 && args[4] == "awake";
    const bool noHr = argc == 6 && args[5] == "nohr";
    if (minutes < 1 || minutes > 720 || motionMs < 10 || motionMs > 1000
        || argc > 6 || (argc >= 5 && !keepAwake) || (argc == 6 && !noHr)) {
        qCritical("Usage: night-logger MINUTES(1..720) NEW_FILE.csv [MOTION_MS(10..1000) [awake [nohr]]]");
        return 1;
    }
    Capture data;
    if (battery() <= 20 || !data.start(args[2])) {
        qCritical("Check battery (>20%%) and choose a new writable file");
        return 2;
    }
    std::signal(SIGINT, stop);
    std::signal(SIGTERM, stop);
    const qint64 start = elapsedClock();
    const qint64 end = start + minutes * 60000LL;
    if (keepAwake && !powerControl("/sys/power/wake_lock",
            "night-logger " + QByteArray::number((minutes + 1) * 60000000000LL))) {
        qCritical("Cannot take the wake lock");
        return 2;
    }
    SensorFwBackend sensors;
    bool active = false;
    QObject::connect(&sensors, &SensorController::accelerometerReadingAvailable,
                     &app, [&](const Reading &r) { data.accel(r); });
    QObject::connect(&sensors, &SensorController::heartRateReadingAvailable,
                     &app, [&](const Reading &r) { data.hr(r); });
    QObject::connect(&sensors, &SensorController::discoveryFinished, &app, [&](bool ready) {
        active = ready && sensors.setSensorInterval("accelerometer", motionMs)
                       && (noHr || sensors.setSensorInterval("heart_rate", 1000));
        if (!active) {
            qCritical("SensorFW could not start the sensor sessions");
            app.exit(3);
        }
    });
    QTimer check;
    qint64 nextCheck = start;
    QObject::connect(&check, &QTimer::timeout, &app, [&] {
        const qint64 now = elapsedClock();
        if (now >= nextCheck || now >= end || stopping || data.failed) {
            nextCheck = now + 30000;
            if (!data.checkpoint(battery(), sysfsNumber("charge_counter"))
                || QStorageInfo(data.file.fileName()).bytesAvailable() < 16 * 1024 * 1024) {
                qCritical("Stopped: battery, free space or output limit");
                app.exit(4);
                return;
            }
        }
        if (stopping || now >= end) app.exit(data.motion && (noHr || data.goodHr) ? 0 : 5);
        else if (!active && now - start > 20000) app.exit(3);
    });
    check.start(1000);
    const int rc = app.exec();
    if (keepAwake) powerControl("/sys/power/wake_unlock", "night-logger");
    qInfo("Ended: %d motion samples, %d accepted HR signals", data.motion, data.goodHr);
    return rc;
}
