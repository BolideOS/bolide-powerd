#include "displaybrightness.h"
#include "statefile.h"

#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <utility>

namespace {

constexpr int kFallbackMaxBrightness = 255;
constexpr int kPersistDelayMs = 2000;

int readInt(const QString &path, bool *ok)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        *ok = false;
        return 0;
    }
    return QString::fromLatin1(file.read(32)).trimmed().toInt(ok);
}

} // namespace

DisplayBrightness::DisplayBrightness(
    QString ledDirectory, QString statePath, QObject *parent)
    : QObject(parent)
    , m_ledDirectory(std::move(ledDirectory))
    , m_statePath(std::move(statePath))
    , m_persistTimer(this)
{
    bool ok = false;
    const int stored = readInt(m_statePath, &ok);
    if (ok && stored >= kMinPercent && stored <= kMaxPercent)
        m_percent = stored;

    m_persistTimer.setSingleShot(true);
    m_persistTimer.setInterval(kPersistDelayMs);
    m_persistTimer.setTimerType(Qt::CoarseTimer);
    connect(&m_persistTimer, &QTimer::timeout, this, [this]() {
        persist();
    });
}

DisplayBrightness::~DisplayBrightness()
{
    flush();
}

int DisplayBrightness::clampPercent(int percent)
{
    return qBound<int>(kMinPercent, percent, kMaxPercent);
}

int DisplayBrightness::rawLevel(int percent, int maxBrightness)
{
    const int max = qMax(1, maxBrightness);
    const int scaled = (clampPercent(percent) * max + kMaxPercent / 2) / kMaxPercent;
    return qBound(1, scaled, max);
}

int DisplayBrightness::maxBrightness()
{
    if (m_maxBrightness > 0)
        return m_maxBrightness;
    bool ok = false;
    const int value = readInt(m_ledDirectory + QStringLiteral("/max_brightness"), &ok);
    m_maxBrightness = ok && value > 0 ? value : kFallbackMaxBrightness;
    return m_maxBrightness;
}

bool DisplayBrightness::setPercent(int percent)
{
    const int clamped = clampPercent(percent);
    if (clamped != m_percent) {
        m_percent = clamped;
        m_dirty = true;
        m_persistTimer.start();
    }
    return apply();
}

bool DisplayBrightness::apply()
{
    const int raw = rawLevel(m_percent, maxBrightness());
    const QString path = m_ledDirectory + QStringLiteral("/brightness");

    bool ok = false;
    if (readInt(path, &ok) == raw && ok)
        return true;

    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Unbuffered)) {
        qWarning().noquote() << "Backlight open failed for" << path << ":"
                             << file.errorString();
        return false;
    }
    const QByteArray value = QByteArray::number(raw);
    if (file.write(value) != value.size()) {
        qWarning().noquote() << "Backlight write failed for" << path << ":"
                             << file.errorString();
        return false;
    }
    return true;
}

void DisplayBrightness::flush()
{
    m_persistTimer.stop();
    if (m_dirty)
        persist();
}

bool DisplayBrightness::persist()
{
    m_dirty = false;
    QDir().mkpath(QFileInfo(m_statePath).absolutePath());
    QSaveFile file(m_statePath);
    if (!openStateFile(file)) {
        qWarning().noquote() << "Brightness state open failed for"
                             << m_statePath << ":" << file.errorString();
        return false;
    }
    file.write(QByteArray::number(m_percent) + '\n');
    if (!file.commit()) {
        qWarning().noquote() << "Brightness state write failed for"
                             << m_statePath << ":" << file.errorString();
        return false;
    }
    return true;
}
