#include "userlifecyclecontroller.h"

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QSet>
#include <unistd.h>

namespace {

const QStringList kKinds = {
    QStringLiteral("ui"),
    QStringLiteral("workout"),
    QStringLiteral("sync"),
    QStringLiteral("audio"),
    QStringLiteral("alarm"),
    QStringLiteral("communication"),
    QStringLiteral("settings"),
    QStringLiteral("pairing")
};

QString keyValue(bool first, const QString &key, const QString &value)
{
    Q_UNUSED(first);
    return key + QLatin1Char('=') + value + QLatin1Char('\n');
}

} // namespace

UserLifecycleController::UserLifecycleController(
    const QString &stateDir, QObject *parent)
    : QObject(parent)
    , m_stateDir(stateDir)
    , m_leaseDir(stateDir + QStringLiteral("/leases"))
    , m_requestPath(stateDir + QStringLiteral("/transaction.request"))
    , m_varDir(stateDir ==
            QLatin1String("/run/bolide/user-lifecycle")
        ? QStringLiteral("/var/lib/bolide/user-lifecycle")
        : stateDir + QStringLiteral("/var"))
    , m_stopLockPath(stateDir + QStringLiteral("/stop.lock"))
    , m_stopCancelPath(stateDir + QStringLiteral("/stop.cancel"))
    , m_timedExpectedPath(
          stateDir + QStringLiteral("/timed-loss.expected"))
    , m_stopInProgressPath(
          m_varDir + QStringLiteral("/stop-in-progress"))
    , m_runAlarmGenerationPath(
          stateDir + QStringLiteral("/alarm.generation"))
    , m_durableAlarmGenerationPath(
          m_varDir + QStringLiteral("/alarm.generation"))
    , m_lastRequestMs(0)
    , m_lastWeekEvaluationMs(0)
    , m_displayKnown(false)
    , m_displayOn(true)
    , m_alarmKnown(false)
    , m_alarmPresent(true)
    , m_timedServiceAvailable(false)
    , m_timedQueryPending(false)
    , m_alarmStatePreservedForWeek(false)
    , m_systemWakePending(false)
    , m_nativeWakeDisplayHandled(false)
    , m_leaseStorageReady(false)
    , m_started(false)
    , m_alarmLastVerifiedMs(0)
    , m_timedQueryLastAttemptMs(0)
    , m_preservedTimedStops(0)
    , m_lastCancelMs(0)
    , m_committedWeekReconstruction(false)
    , m_startupReconstructionPending(false)
    , m_mceQueryAttempts(0)
    , m_mceRetryCount(0)
    , m_mceDecision(QStringLiteral("not-started"))
    , m_stateWatcher(this)
    , m_policyRetryTimer(this)
    , m_leaseTimer(this)
    , m_mceRetryTimer(this)
    , m_timedWatcher(
          QStringLiteral("com.nokia.time"),
          QDBusConnection::systemBus(),
          QDBusServiceWatcher::WatchForRegistration |
              QDBusServiceWatcher::WatchForUnregistration,
          this)
{
    for (const QString &kind : kKinds)
        m_demands.insert(kind, false);
    m_demands[QStringLiteral("ui")] = true;
    m_demands[QStringLiteral("alarm")] = true;

    connect(&m_stateWatcher, &QFileSystemWatcher::directoryChanged,
            this, &UserLifecycleController::onStateDirectoryChanged);
    m_policyRetryTimer.setSingleShot(true);
    connect(&m_policyRetryTimer, &QTimer::timeout,
            this, &UserLifecycleController::evaluateNow);
    m_leaseTimer.setInterval(30000);
    m_leaseTimer.setTimerType(Qt::CoarseTimer);
    connect(&m_leaseTimer, &QTimer::timeout,
            this, &UserLifecycleController::renewLeases);
    m_mceRetryTimer.setSingleShot(true);
    connect(&m_mceRetryTimer, &QTimer::timeout,
            this, &UserLifecycleController::queryMceDisplayState);
    QDBusConnection::systemBus().connect(
        QStringLiteral("com.nokia.time"),
        QStringLiteral("/com/nokia/time"),
        QStringLiteral("com.nokia.time"),
        QStringLiteral("alarm_present_changed"),
        this, SLOT(onTimedAlarmPresentChanged(bool)));
    connect(&m_timedWatcher, &QDBusServiceWatcher::serviceRegistered,
            this, &UserLifecycleController::onTimedServiceRegistered);
    connect(&m_timedWatcher, &QDBusServiceWatcher::serviceUnregistered,
            this, &UserLifecycleController::onTimedServiceUnregistered);
}

void UserLifecycleController::start()
{
    if (m_started)
        return;
    m_started = true;
    QDir().mkpath(m_leaseDir);
    if (!ensureStateWatchers()) {
        qCritical()
            << "UserLifecycleController: state policy watcher unavailable;"
            << "event-driven recovery may be incomplete";
    }
    QString expectedGeneration;
    m_committedWeekReconstruction =
        expectedTimedLossValid(&expectedGeneration);
    if (m_committedWeekReconstruction) {
        m_lastRequestOperation = QStringLiteral("week-idle");
    }
    m_startupReconstructionPending = true;
    m_mceQueryAttempts = 0;
    m_mceRetryCount = 0;
    m_mceDecision = QStringLiteral("display-adapter-pending");
    if (m_displayKnown) {
        finishStartupReconstruction(
            m_displayOn ? QStringLiteral("on")
                        : QStringLiteral("off"),
            true);
    }
}

void UserLifecycleController::queryMceDisplayState()
{
    m_mceRetryTimer.stop();
    if (!m_startupReconstructionPending)
        return;
    ++m_mceQueryAttempts;
    m_mceDecision = QStringLiteral("display-adapter-wait-%1")
        .arg(m_mceQueryAttempts);
}

void UserLifecycleController::handleMceDisplayResult(
    const QString &displayState, bool completed,
    bool ownerUnavailable, const QString &errorName)
{
    if (!m_startupReconstructionPending)
        return;
    if (!completed && ownerUnavailable &&
        m_mceQueryAttempts < MCE_MAX_QUERY_ATTEMPTS) {
        ++m_mceRetryCount;
        m_mceDecision = QStringLiteral(
            "mce-owner-unavailable-retry-%1").arg(m_mceRetryCount);
        m_mceRetryTimer.start(MCE_RETRY_DELAY_MS);
        return;
    }
    if (!completed) {
        m_mceDecision = ownerUnavailable
            ? QStringLiteral("mce-owner-unavailable-timeout")
            : QStringLiteral("mce-query-failed:") + errorName;
    }
    finishStartupReconstruction(displayState, completed);
}

void UserLifecycleController::finishStartupReconstruction(
    const QString &displayState, bool completed)
{
    if (!m_startupReconstructionPending)
        return;
    m_mceRetryTimer.stop();
    m_startupReconstructionPending = false;
    m_displayKnown = completed &&
        (displayState == QLatin1String("off") ||
         displayState == QLatin1String("on"));
    m_displayOn = !m_displayKnown || displayState == QLatin1String("on");
    m_demands[QStringLiteral("ui")] = m_displayOn || m_displayInputDemand;
    if (m_displayKnown)
        m_mceDecision = QStringLiteral("display-") + displayState;
    else if (completed)
        m_mceDecision = QStringLiteral("display-state-invalid");

    QString expectedAlarmGeneration;
    QString durableAlarmGeneration;
    const bool committedEvidenceStillValid =
        m_committedWeekReconstruction && m_displayKnown &&
        !m_displayOn &&
        expectedTimedLossValid(
            nullptr, &expectedAlarmGeneration) &&
        loadDurableAlarmGeneration(&durableAlarmGeneration) &&
        expectedAlarmGeneration == durableAlarmGeneration &&
        restoreRunAlarmGeneration(durableAlarmGeneration);
    if (committedEvidenceStillValid) {
        m_alarmGeneration = durableAlarmGeneration;
        m_alarmKnown = true;
        m_alarmPresent = false;
        m_timedServiceAvailable = false;
        m_alarmStatePreservedForWeek = true;
        m_demands[QStringLiteral("alarm")] = false;
        m_alarmLastVerifiedMs = QDateTime::currentMSecsSinceEpoch();
    } else if (m_committedWeekReconstruction || !m_alarmKnown) {
        m_alarmKnown = false;
        m_alarmPresent = true;
        m_alarmStatePreservedForWeek = false;
        m_demands[QStringLiteral("alarm")] = true;
    }
    m_leaseStorageReady = writeLeaseFiles();
    updateLeaseRenewal();
    if (!m_alarmStatePreservedForWeek)
        queryTimedAlarmState();
    evaluatePolicy();
}

void UserLifecycleController::setActiveProfile(const QString &profileId)
{
    if (m_activeProfileId == profileId)
        return;
    m_activeProfileId = profileId;
    reconcileUnavailableTimedAlarm();
    evaluateNow();
}

void UserLifecycleController::setDisplayState(const QString &state)
{
    const QString normalized = state.trimmed().toLower();
    if (normalized != QLatin1String("off") &&
        normalized != QLatin1String("on") &&
        normalized != QLatin1String("dim") &&
        normalized != QLatin1String("lpm") &&
        normalized != QLatin1String("ambient")) {
        qWarning() << "UserLifecycleController: invalid display state"
                   << state;
        return;
    }
    m_displayKnown = true;
    m_displayOn = normalized != QLatin1String("off") &&
        !reassertDisplayOffForWeekStop();
    if (m_startupReconstructionPending) {
        finishStartupReconstruction(
            m_displayOn ? QStringLiteral("on")
                        : QStringLiteral("off"),
            true);
        return;
    }
    setDemand(QStringLiteral("ui"), m_displayOn || m_displayInputDemand);
    reconcileUnavailableTimedAlarm();
}

void UserLifecycleController::setDisplayInputDemand(bool active)
{
    if (m_displayInputDemand == active)
        return;
    m_displayInputDemand = active;
    setDemand(QStringLiteral("ui"), active || m_displayOn);
}

void UserLifecycleController::notePhysicalWakeInput() noexcept
{
    m_systemWakePending.store(true);
}

void UserLifecycleController::handleSystemWake(bool displayHandled)
{
    m_nativeWakeDisplayHandled = displayHandled;
    notePhysicalWakeInput();
    if (m_startupReconstructionPending)
        finishStartupReconstruction(QStringLiteral("on"), true);
    m_displayKnown = true;
    m_displayOn = true;
    setDemand(QStringLiteral("ui"), true);
    reconcileUnavailableTimedAlarm();
    evaluateNow();
}

void UserLifecycleController::setDemand(
    const QString &kind, bool active, int ttlSeconds)
{
    if (!kKinds.contains(kind)) {
        qWarning() << "UserLifecycleController: unsupported demand kind"
                   << kind;
        return;
    }
    if (m_demands.value(kind) == active &&
        ttlSeconds <= 0 &&
        !m_demandExpiryMs.contains(kind)) {
        return;
    }
    const bool demandChanged = m_demands.value(kind) != active;
    m_demands[kind] = active;
    if (active && ttlSeconds > 0) {
        m_demandExpiryMs[kind] =
            QDateTime::currentMSecsSinceEpoch() + ttlSeconds * 1000;
    } else {
        m_demandExpiryMs.remove(kind);
    }
    if (m_started && !m_startupReconstructionPending) {
        if (!writeLease(kind, active))
            m_leaseStorageReady = false;
        updateLeaseRenewal();
        reconcileStopLock();
    }
    QTimer::singleShot(0, this, &UserLifecycleController::evaluateNow);
    if (demandChanged)
        emit demandsChanged();
}

void UserLifecycleController::setAlarmPresent(bool present)
{
    m_timedServiceAvailable = true;
    if (!present && !ensureAlarmGeneration()) {
        m_alarmKnown = false;
        m_alarmPresent = true;
        m_alarmStatePreservedForWeek = false;
        setDemand(QStringLiteral("alarm"), true);
        return;
    }
    m_alarmKnown = true;
    m_alarmPresent = present;
    m_alarmLastVerifiedMs = QDateTime::currentMSecsSinceEpoch();
    setDemand(QStringLiteral("alarm"), present);
}

void UserLifecycleController::onTimedAlarmPresentChanged(bool present)
{
    m_timedServiceAvailable = true;
    m_alarmStatePreservedForWeek = false;
    setAlarmPresent(present);
}

void UserLifecycleController::onTimedServiceRegistered(const QString &)
{
    m_timedServiceAvailable = true;
    m_alarmStatePreservedForWeek = false;
    queryTimedAlarmState(true);
}

void UserLifecycleController::onTimedServiceUnregistered(const QString &)
{
    m_timedServiceAvailable = false;
    reconcileUnavailableTimedAlarm();
}

void UserLifecycleController::queryTimedAlarmState(bool force)
{
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    if (m_timedQueryPending ||
        (!force && nowMs - m_timedQueryLastAttemptMs < 1000)) {
        return;
    }
    m_timedQueryPending = true;
    m_timedQueryLastAttemptMs = nowMs;
    QDBusMessage message = QDBusMessage::createMethodCall(
        QStringLiteral("com.nokia.time"),
        QStringLiteral("/com/nokia/time"),
        QStringLiteral("com.nokia.time"),
        QStringLiteral("get_alarm_present"));
    auto *watcher = new QDBusPendingCallWatcher(
        QDBusConnection::systemBus().asyncCall(message), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this](QDBusPendingCallWatcher *replyWatcher) {
        m_timedQueryPending = false;
        QDBusPendingReply<bool> reply = *replyWatcher;
        if (reply.isValid()) {
            m_timedServiceAvailable = true;
            setAlarmPresent(reply.value());
        } else {
            m_timedServiceAvailable = false;
            reconcileUnavailableTimedAlarm();
        }
        replyWatcher->deleteLater();
    });
}

bool UserLifecycleController::expectedTimedStopAfterWeek() const
{
    if (QFile::exists(m_stopLockPath) ||
        QFile::exists(m_stopInProgressPath)) {
        return false;
    }
    QString expectedGeneration;
    return statusValue(QStringLiteral("mode")) == QLatin1String("week") &&
        statusValue(QStringLiteral("applied")) == QLatin1String("off") &&
        m_activeProfileId == QLatin1String("week") &&
        m_displayKnown && !m_displayOn &&
        expectedTimedLossValid(&expectedGeneration) &&
        !m_alarmGeneration.isEmpty() &&
        m_alarmKnown && !m_alarmPresent && m_alarmLastVerifiedMs > 0;
}

bool UserLifecycleController::preStopTimedLossMarkerValid() const
{
    QString expectedGeneration;
    QString expectedPhase;
    QString expectedAlarmGeneration;
    if (!timedLossMarkerValid(
            QStringLiteral("stopping"),
            &expectedGeneration,
            &expectedPhase,
            &expectedAlarmGeneration)) {
        return false;
    }
    QString lockGeneration;
    QString lockPhase;
    if (!readStopLock(
            &lockGeneration, &lockPhase, nullptr) ||
        expectedGeneration != lockGeneration ||
        expectedPhase != QLatin1String("stopping") ||
        (lockPhase != QLatin1String("checking") &&
         lockPhase != QLatin1String("stopping"))) {
        return false;
    }
    return m_activeProfileId == QLatin1String("week") &&
        m_alarmKnown && !m_alarmPresent &&
        m_alarmLastVerifiedMs > 0 &&
        !m_alarmGeneration.isEmpty() &&
        expectedAlarmGeneration == m_alarmGeneration &&
        [&]() {
            QString durableAlarmGeneration;
            return loadDurableAlarmGeneration(
                       &durableAlarmGeneration) &&
                expectedAlarmGeneration == durableAlarmGeneration;
        }();
}

bool UserLifecycleController::reassertDisplayOffForWeekStop() const
{
    if (m_systemWakePending || m_displayInputDemand)
        return false;
    return preStopTimedLossMarkerValid() ||
        expectedTimedStopAfterWeek() ||
        (m_activeProfileId == QLatin1String("week") &&
         QFile::exists(m_stateDir + QStringLiteral("/warmup.lock")));
}

bool UserLifecycleController::expectedPreStopTimedLoss() const
{
    return m_displayKnown && !m_displayOn &&
        preStopTimedLossMarkerValid();
}

void UserLifecycleController::reconcileUnavailableTimedAlarm()
{
    if (m_timedServiceAvailable)
        return;
    if (expectedTimedStopAfterWeek() ||
        expectedPreStopTimedLoss()) {
        if (!m_alarmStatePreservedForWeek)
            ++m_preservedTimedStops;
        m_alarmStatePreservedForWeek = true;
        setDemand(QStringLiteral("alarm"), false);
        return;
    }
    m_alarmStatePreservedForWeek = false;
    setDemand(QStringLiteral("alarm"), true);
}

bool UserLifecycleController::writeAtomic(
    const QString &path, const QString &contents) const
{
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return false;
    if (file.write(contents.toUtf8()) != contents.toUtf8().size())
        return false;
    const bool committed = file.commit();
    if (committed) {
        QFile::setPermissions(
            path,
            QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                QFileDevice::ReadGroup | QFileDevice::ReadOther);
    }
    return committed;
}

bool UserLifecycleController::validAlarmGeneration(
    const QString &generation) const
{
    if (generation.isEmpty() || generation.size() > 128)
        return false;
    for (const QChar &character : generation) {
        const ushort value = character.unicode();
        if (!((value >= 'A' && value <= 'Z') ||
              (value >= 'a' && value <= 'z') ||
              (value >= '0' && value <= '9') ||
              value == '-' || value == '_' ||
              value == '.' || value == ':')) {
            return false;
        }
    }
    return true;
}

bool UserLifecycleController::readAlarmGeneration(
    const QString &path, QString *generation) const
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
        return false;
    const QByteArray contents = file.readAll();
    if (contents.isEmpty() ||
        contents.at(contents.size() - 1) != '\n' ||
        contents.count('\n') != 1) {
        return false;
    }
    const QString value =
        QString::fromUtf8(contents.left(contents.size() - 1));
    if (!validAlarmGeneration(value))
        return false;
    if (generation)
        *generation = value;
    return true;
}

bool UserLifecycleController::loadDurableAlarmGeneration(
    QString *generation) const
{
    return readAlarmGeneration(
        m_durableAlarmGenerationPath, generation);
}

bool UserLifecycleController::restoreRunAlarmGeneration(
    const QString &generation)
{
    if (!validAlarmGeneration(generation) ||
        !QDir().mkpath(m_stateDir)) {
        return false;
    }
    return writeAtomic(
        m_runAlarmGenerationPath,
        generation + QLatin1Char('\n'));
}

bool UserLifecycleController::ensureAlarmGeneration()
{
    QString durableGeneration;
    QString runGeneration;
    const bool durableAvailable =
        loadDurableAlarmGeneration(&durableGeneration);
    const bool runAvailable =
        readAlarmGeneration(
            m_runAlarmGenerationPath, &runGeneration);
    QString generation = durableAvailable
        ? durableGeneration
        : runGeneration;
    if (!runAvailable && !durableAvailable) {
        generation = QStringLiteral("alarm-%1-%2")
            .arg(QDateTime::currentSecsSinceEpoch())
            .arg(static_cast<qint64>(getpid()));
    }
    if (!QDir().mkpath(m_varDir) ||
        !writeAtomic(
            m_durableAlarmGenerationPath,
            generation + QLatin1Char('\n')) ||
        !restoreRunAlarmGeneration(generation)) {
        return false;
    }
    m_alarmGeneration = generation;
    return true;
}

bool UserLifecycleController::writeLease(
    const QString &kind, bool active)
{
    if (!kKinds.contains(kind))
        return false;
    QDir().mkpath(m_leaseDir);
    const qint64 expires =
        QDateTime::currentSecsSinceEpoch() + LEASE_TTL_SECONDS;
    QString body;
    body += keyValue(true, QStringLiteral("version"),
                     QStringLiteral("1"));
    body += keyValue(false, QStringLiteral("owner"),
                     QStringLiteral("bolide-powerd"));
    body += keyValue(false, QStringLiteral("kind"), kind);
    body += keyValue(false, QStringLiteral("active"),
                     active ? QStringLiteral("1") : QStringLiteral("0"));
    body += keyValue(false, QStringLiteral("expires_unix"),
                     QString::number(expires));
    return writeAtomic(
        m_leaseDir + QLatin1Char('/') +
            QStringLiteral("bolide-powerd-") + kind +
            QStringLiteral(".lease"),
        body);
}

bool UserLifecycleController::writeLeaseFiles()
{
    bool success = true;
    for (const QString &kind : kKinds)
        success &= writeLease(kind, m_demands.value(kind));
    return success;
}

void UserLifecycleController::updateLeaseRenewal()
{
    if (m_leaseStorageReady && !m_demands.values().contains(true)) {
        m_leaseTimer.stop();
    } else if (!m_leaseTimer.isActive()) {
        m_leaseTimer.start();
    }
}

void UserLifecycleController::renewLeases()
{
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    QStringList expired;
    bool demandReleased = false;
    for (auto it = m_demandExpiryMs.begin();
         it != m_demandExpiryMs.end();) {
        if (it.value() <= nowMs) {
            demandReleased |= m_demands.value(it.key());
            m_demands[it.key()] = false;
            expired.append(it.key());
            it = m_demandExpiryMs.erase(it);
        } else {
            ++it;
        }
    }
    if (demandReleased)
        emit demandsChanged();
    const bool wasReady = m_leaseStorageReady;
    if (!wasReady) {
        m_leaseStorageReady = writeLeaseFiles();
    } else {
        for (auto it = m_demands.cbegin(); it != m_demands.cend(); ++it) {
            if (it.value() || expired.contains(it.key()))
                m_leaseStorageReady &= writeLease(it.key(), it.value());
        }
    }
    updateLeaseRenewal();
    if (m_leaseStorageReady && (!wasReady || !expired.isEmpty()))
        evaluateNow();
}

QMap<QString, QString> UserLifecycleController::parseLines(
    const QString &path) const
{
    QMap<QString, QString> result;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
        return result;
    for (const QByteArray &raw : file.readAll().split('\n')) {
        const QString line = QString::fromUtf8(raw);
        if (line.isEmpty())
            continue;
        const int separator = line.indexOf(QLatin1Char('='));
        if (separator <= 0) {
            result.clear();
            return result;
        }
        const QString key = line.left(separator);
        if (result.contains(key)) {
            result.clear();
            return result;
        }
        result[key] = line.mid(separator + 1);
    }
    return result;
}

QString UserLifecycleController::statusValue(const QString &name) const
{
    QFile file(m_stateDir + QLatin1Char('/') + name);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
        return QStringLiteral("unknown");
    return QString::fromUtf8(file.readAll()).trimmed();
}

bool UserLifecycleController::validLeaseFile(
    const QString &path, QString *vetoReason) const
{
    const QMap<QString, QString> values = parseLines(path);
    if (values.size() != 5 ||
        !values.contains(QStringLiteral("version")) ||
        !values.contains(QStringLiteral("owner")) ||
        !values.contains(QStringLiteral("kind")) ||
        !values.contains(QStringLiteral("active")) ||
        !values.contains(QStringLiteral("expires_unix"))) {
        if (vetoReason)
            *vetoReason = QStringLiteral("invalid:") + QFileInfo(path).fileName();
        return false;
    }
    if (values.value(QStringLiteral("version")) != QLatin1String("1") ||
        values.value(QStringLiteral("owner")).isEmpty() ||
        !kKinds.contains(values.value(QStringLiteral("kind")))) {
        if (vetoReason)
            *vetoReason = QStringLiteral("invalid:") + QFileInfo(path).fileName();
        return false;
    }
    const QString active = values.value(QStringLiteral("active"));
    bool expiryOk = false;
    const qint64 expiry =
        values.value(QStringLiteral("expires_unix")).toLongLong(&expiryOk);
    if (!expiryOk || (active != QLatin1String("0") &&
                      active != QLatin1String("1"))) {
        if (vetoReason)
            *vetoReason = QStringLiteral("invalid:") + QFileInfo(path).fileName();
        return false;
    }
    if (active == QLatin1String("1") &&
        expiry > QDateTime::currentSecsSinceEpoch()) {
        if (vetoReason) {
            *vetoReason = values.value(QStringLiteral("kind")) +
                QLatin1Char(':') + values.value(QStringLiteral("owner"));
        }
        return false;
    }
    return true;
}

bool UserLifecycleController::leasesClear(QString *vetoReason) const
{
    QDir dir(m_leaseDir);
    if (!dir.exists()) {
        if (vetoReason)
            *vetoReason = QStringLiteral("lease-directory-unavailable");
        return false;
    }
    for (const QFileInfo &entry :
         dir.entryInfoList({QStringLiteral("*.lease")},
                           QDir::Files | QDir::NoDotAndDotDot)) {
        QString reason;
        if (!validLeaseFile(entry.absoluteFilePath(), &reason)) {
            if (vetoReason)
                *vetoReason = reason;
            return false;
        }
    }
    return true;
}

bool UserLifecycleController::nonAlarmLeaseActive(
    const QStringList &ignored) const
{
    const QString alarm = QStringLiteral("alarm");
    for (auto it = m_demands.constBegin(); it != m_demands.constEnd(); ++it) {
        if (it.key() != alarm && it.value() && !ignored.contains(it.key()))
            return true;
    }
    QDir dir(m_leaseDir);
    if (!dir.exists())
        return true;
    for (const QFileInfo &entry :
         dir.entryInfoList({QStringLiteral("*.lease")},
                           QDir::Files | QDir::NoDotAndDotDot)) {
        const QMap<QString, QString> values =
            parseLines(entry.absoluteFilePath());
        const QString kind = values.value(QStringLiteral("kind"));
        // powerd's own leases mirror m_demands, which was checked above.
        if (values.value(QStringLiteral("owner")) ==
                QLatin1String("bolide-powerd") && kKinds.contains(kind)) {
            continue;
        }
        QString reason;
        if (validLeaseFile(entry.absoluteFilePath(), &reason))
            continue;
        if (kind != alarm || reason.startsWith(QLatin1String("invalid:")))
            return true;
    }
    return false;
}

bool UserLifecycleController::validGeneration(
    const QString &generation) const
{
    const QStringList parts = generation.split(QLatin1Char('-'));
    if (parts.size() != 3)
        return false;
    bool issuedOk = false;
    bool expiresOk = false;
    bool pidOk = false;
    const qint64 issued =
        parts.at(0).toLongLong(&issuedOk);
    const qint64 expires =
        parts.at(1).toLongLong(&expiresOk);
    const qint64 pid =
        parts.at(2).toLongLong(&pidOk);
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    return issuedOk && expiresOk && pidOk &&
        issued > 0 && issued <= 2147483647 &&
        expires > 0 && expires <= 2147483647 &&
        issued <= now && expires > now &&
        expires >= issued && pid > 0 &&
        expires - issued <= 300;
}

bool UserLifecycleController::validCommittedGeneration(
    const QString &generation) const
{
    if (generation.startsWith(QLatin1String("boot-"))) {
        bool ok = false;
        const qint64 epoch =
            generation.mid(5).toLongLong(&ok);
        return ok && epoch > 0 && epoch <= 2147483647;
    }
    const QStringList parts = generation.split(QLatin1Char('-'));
    if (parts.size() != 3)
        return false;
    bool issuedOk = false;
    bool expiresOk = false;
    bool pidOk = false;
    const qint64 issued = parts.at(0).toLongLong(&issuedOk);
    const qint64 expires = parts.at(1).toLongLong(&expiresOk);
    const qint64 pid = parts.at(2).toLongLong(&pidOk);
    return issuedOk && expiresOk && pidOk &&
        issued > 0 && issued <= 2147483647 &&
        expires >= issued && expires <= 2147483647 && pid > 0;
}

bool UserLifecycleController::timedLossMarkerValid(
    const QString &applied, QString *generation,
    QString *phase, QString *alarmGeneration) const
{
    const QMap<QString, QString> values =
        parseLines(m_timedExpectedPath);
    if (values.size() != 6 ||
        values.value(QStringLiteral("version")) != QLatin1String("1") ||
        values.value(QStringLiteral("mode")) != QLatin1String("week") ||
        values.value(QStringLiteral("applied")) != applied) {
        return false;
    }
    const QString markerGeneration =
        values.value(QStringLiteral("generation"));
    const QString markerPhase =
        values.value(QStringLiteral("phase"));
    const QString markerAlarmGeneration =
        values.value(QStringLiteral("alarm_generation"));
    if (!validCommittedGeneration(markerGeneration) ||
        (markerPhase != QLatin1String("stopping") &&
         markerPhase != QLatin1String("committed") &&
         markerPhase != QLatin1String("boot")) ||
        !validAlarmGeneration(markerAlarmGeneration)) {
        return false;
    }
    if (generation)
        *generation = markerGeneration;
    if (phase)
        *phase = markerPhase;
    if (alarmGeneration)
        *alarmGeneration = markerAlarmGeneration;
    return true;
}

bool UserLifecycleController::readStopLock(
    QString *generation, QString *phase, bool *malformed) const
{
    if (malformed)
        *malformed = false;
    if (!QFile::exists(m_stopLockPath))
        return false;
    const QMap<QString, QString> values =
        parseLines(m_stopLockPath);
    const QString markerGeneration =
        values.value(QStringLiteral("generation"));
    if (values.size() != 5 ||
        values.value(QStringLiteral("version")) != QLatin1String("1") ||
        values.value(QStringLiteral("mode")) != QLatin1String("week") ||
        (values.value(QStringLiteral("phase")) != QLatin1String("checking") &&
         values.value(QStringLiteral("phase")) != QLatin1String("stopping")) ||
        markerGeneration.startsWith(QLatin1String("boot-")) ||
        !validCommittedGeneration(markerGeneration)) {
        if (malformed)
            *malformed = true;
        return false;
    }
    bool updatedOk = false;
    const qint64 updated =
        values.value(QStringLiteral("updated_unix")).toLongLong(&updatedOk);
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    if (!updatedOk) {
        if (malformed)
            *malformed = true;
        return false;
    }
    if (!validGeneration(markerGeneration) ||
        updated > now + 5 || now - updated > 300) {
        return false;
    }
    if (generation)
        *generation = markerGeneration;
    if (phase)
        *phase = values.value(QStringLiteral("phase"));
    return true;
}

bool UserLifecycleController::writeStopCancel(
    const QString &generation, const QString &reason)
{
    if (!validGeneration(generation))
        return false;
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    QString body;
    body += keyValue(true, QStringLiteral("version"), QStringLiteral("1"));
    body += keyValue(false, QStringLiteral("generation"), generation);
    body += keyValue(false, QStringLiteral("reason"), reason);
    body += keyValue(false, QStringLiteral("issued_unix"),
                     QString::number(now));
    if (!writeAtomic(m_stopCancelPath, body))
        return false;
    m_lastCancelGeneration = generation;
    m_lastCancelMs = now * 1000;
    return true;
}

void UserLifecycleController::reconcileStopLock()
{
    QString generation;
    QString phase;
    bool malformed = false;
    const bool valid = readStopLock(&generation, &phase, &malformed);
    const bool present = QFile::exists(m_stopLockPath);
    if (valid) {
        m_stopLockGeneration = generation;
        m_stopLockPhase = phase;
    } else {
        m_stopLockPhase.clear();
        if (present) {
            m_stopDecision = malformed
                ? QStringLiteral("malformed-lock-veto")
                : QStringLiteral("stale-lock-veto");
            return;
        }
    }

    QStringList activeKinds;
    if (valid) {
        for (const QString &kind : kKinds) {
            if (m_demands.value(kind)) {
                if (!writeLease(kind, true)) {
                    m_stopDecision =
                        QStringLiteral("lease-write-failed");
                    return;
                }
                activeKinds.append(kind);
            }
        }
        if (!activeKinds.isEmpty()) {
            const QString reason =
                activeKinds.join(QLatin1Char(',')) +
                QStringLiteral("-demand");
            if (m_lastCancelGeneration == generation &&
                QDateTime::currentMSecsSinceEpoch() - m_lastCancelMs < 2000) {
                m_stopDecision = QStringLiteral("cancel-current");
                return;
            }
            if (writeStopCancel(generation, reason))
                m_stopDecision =
                    QStringLiteral("cancel:") + reason;
            else
                m_stopDecision =
                    QStringLiteral("cancel-write-failed");
            return;
        }
        m_stopDecision = QStringLiteral("no-demand");
    } else if (!present) {
        m_stopDecision = QStringLiteral("no-lock");
    }
}

bool UserLifecycleController::expectedTimedLossValid(
    QString *generation, QString *alarmGeneration) const
{
    QString expectedGeneration;
    QString expectedPhase;
    QString expectedAlarmGeneration;
    if (!timedLossMarkerValid(
            QStringLiteral("off"),
            &expectedGeneration,
            &expectedPhase,
            &expectedAlarmGeneration)) {
        return false;
    }
    const bool bootGeneration =
        expectedGeneration.startsWith(QLatin1String("boot-"));
    if ((!bootGeneration &&
         expectedPhase != QLatin1String("committed")) ||
        (bootGeneration &&
         expectedPhase != QLatin1String("boot") &&
         expectedPhase != QLatin1String("committed"))) {
        return false;
    }
    QString durableAlarmGeneration;
    if (!loadDurableAlarmGeneration(&durableAlarmGeneration) ||
        expectedAlarmGeneration != durableAlarmGeneration ||
        (!m_alarmGeneration.isEmpty() &&
         expectedAlarmGeneration != m_alarmGeneration) ||
        (!m_stopLockGeneration.isEmpty() &&
         expectedGeneration != m_stopLockGeneration) ||
        QFile::exists(m_stopLockPath) ||
        QFile::exists(m_stopInProgressPath)) {
        return false;
    }
    if (generation)
        *generation = expectedGeneration;
    if (alarmGeneration)
        *alarmGeneration = expectedAlarmGeneration;
    return m_activeProfileId == QLatin1String("week") &&
        statusValue(QStringLiteral("mode")) == QLatin1String("week") &&
        statusValue(QStringLiteral("applied")) == QLatin1String("off");
}

bool UserLifecycleController::internalWeekIdleSafe() const
{
    if (m_systemWakePending.load() || !m_leaseStorageReady ||
        m_activeProfileId != QLatin1String("week") ||
        !m_displayKnown || m_displayOn || !m_alarmKnown) {
        return false;
    }
    if (QFile::exists(m_stopLockPath) ||
        QFile::exists(m_stopInProgressPath)) {
        return false;
    }
    for (const QString &kind : kKinds) {
        if (m_demands.value(kind))
            return false;
    }
    return true;
}

bool UserLifecycleController::requestCompat()
{
    const qint64 nowSeconds = QDateTime::currentSecsSinceEpoch();
    const qint64 nowMs = nowSeconds * 1000;
    if (m_lastRequestOperation == QLatin1String("compat") &&
        nowMs - m_lastRequestMs < 5000) {
        schedulePolicyRetry(
            5000 - static_cast<int>(nowMs - m_lastRequestMs));
        return false;
    }
    QString body;
    body += keyValue(true, QStringLiteral("version"), QStringLiteral("1"));
    body += keyValue(false, QStringLiteral("operation"),
                     QStringLiteral("compat"));
    body += keyValue(false, QStringLiteral("profile"),
                     QStringLiteral("compat"));
    const bool wakeDisplay = !m_displayKnown ||
        (!m_nativeWakeDisplayHandled &&
         (m_displayOn || m_displayInputDemand || m_systemWakePending.load() ||
          m_demands.value(QStringLiteral("ui"))));
    body += keyValue(false, QStringLiteral("display"),
                     wakeDisplay ? QStringLiteral("on")
                                 : QStringLiteral("preserve"));
    body += keyValue(false, QStringLiteral("issued_unix"),
                     QString::number(nowSeconds));
    body += keyValue(false, QStringLiteral("expires_unix"),
                     QString::number(nowSeconds + REQUEST_TTL_SECONDS));
    if (!writeAtomic(m_requestPath, body))
        return false;
    m_lastRequestOperation = QStringLiteral("compat");
    m_lastRequestMs = nowMs;
    m_policyRetryTimer.stop();
    return true;
}

bool UserLifecycleController::requestWeekIdle()
{
    QString veto;
    if (!internalWeekIdleSafe() || !leasesClear(&veto))
        return false;
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    if (nowMs - m_lastWeekEvaluationMs < WEEK_RETRY_DELAY_MS) {
        schedulePolicyRetry(
            WEEK_RETRY_DELAY_MS -
            static_cast<int>(nowMs - m_lastWeekEvaluationMs));
        return false;
    }
    const qint64 nowSeconds = nowMs / 1000;
    QString body;
    body += keyValue(true, QStringLiteral("version"), QStringLiteral("1"));
    body += keyValue(false, QStringLiteral("operation"),
                     QStringLiteral("week-idle"));
    body += keyValue(false, QStringLiteral("profile"),
                     QStringLiteral("week"));
    body += keyValue(false, QStringLiteral("issued_unix"),
                     QString::number(nowSeconds));
    body += keyValue(false, QStringLiteral("expires_unix"),
                     QString::number(nowSeconds + REQUEST_TTL_SECONDS));
    body += keyValue(false, QStringLiteral("display"),
                     QStringLiteral("off"));
    for (const QString &kind : kKinds)
        body += keyValue(false, kind, QStringLiteral("idle"));
    if (!writeAtomic(m_requestPath, body))
        return false;
    m_lastRequestOperation = QStringLiteral("week-idle");
    m_lastRequestMs = nowMs;
    m_lastWeekEvaluationMs = nowMs;
    m_policyRetryTimer.stop();
    return true;
}

void UserLifecycleController::observeLastRequestResult()
{
    if (m_lastRequestOperation.isEmpty())
        return;
    const QString mode = statusValue(QStringLiteral("mode"));
    const QString reason = statusValue(QStringLiteral("reason"));
    const QString applied = statusValue(QStringLiteral("applied"));
    if (m_lastRequestOperation == QLatin1String("week-idle") &&
        (mode == QLatin1String("week") && applied ==
            QLatin1String("off"))) {
        m_policyRetryTimer.stop();
        return;
    }
    if (m_lastRequestOperation == QLatin1String("week-idle") &&
        (reason.contains(QStringLiteral("week request rejected")) ||
         mode == QLatin1String("compat-emergency"))) {
        requestCompat();
    }
}

void UserLifecycleController::evaluatePolicy()
{
    reconcileStopLock();
    if (m_systemWakePending &&
        statusValue(QStringLiteral("mode")) != QLatin1String("week") &&
        !QFile::exists(m_stopLockPath) &&
        !QFile::exists(m_stopInProgressPath)) {
        m_systemWakePending = false;
    }
    if (!m_systemWakePending.load() && !m_displayOn)
        m_nativeWakeDisplayHandled = false;
    if (!m_timedServiceAvailable &&
        !expectedTimedStopAfterWeek() &&
        !expectedPreStopTimedLoss()) {
        queryTimedAlarmState();
    }
    reconcileUnavailableTimedAlarm();
    observeLastRequestResult();
    if (QFile::exists(m_stopLockPath) ||
        QFile::exists(m_stopInProgressPath)) {
        m_stopDecision = m_stopDecision.isEmpty()
            ? QStringLiteral("consumer-stop-in-flight")
            : m_stopDecision;
        return;
    }
    const QString mode = statusValue(QStringLiteral("mode"));
    QString veto;
    const bool canWeek =
        internalWeekIdleSafe() && leasesClear(&veto);
    if (!canWeek || m_activeProfileId != QLatin1String("week")) {
        if (mode == QLatin1String("week") ||
            statusValue(QStringLiteral("applied")) ==
                QLatin1String("off") ||
            mode == QLatin1String("unknown") ||
            mode == QLatin1String("compat-emergency")) {
            requestCompat();
        }
        return;
    }
    if (mode == QLatin1String("week") &&
        statusValue(QStringLiteral("applied")) ==
            QLatin1String("off")) {
        return;
    }
    requestWeekIdle();
}

void UserLifecycleController::onStateDirectoryChanged(const QString &)
{
    ensureStateWatchers();
    QTimer::singleShot(
        0, this, &UserLifecycleController::evaluateNow);
    // Another process wrote or removed a lease.
    emit demandsChanged();
}

bool UserLifecycleController::ensureStateWatchers()
{
    bool ready = true;
    const QStringList paths = {m_stateDir, m_leaseDir};
    for (const QString &path : paths) {
        if (m_stateWatcher.directories().contains(path))
            continue;
        if (!m_stateWatcher.addPath(path)) {
            qWarning() << "UserLifecycleController: cannot watch"
                       << path;
            ready = false;
        }
    }
    return ready;
}

void UserLifecycleController::schedulePolicyRetry(int delayMs)
{
    if (delayMs <= 0)
        return;
    if (!m_policyRetryTimer.isActive() ||
        m_policyRetryTimer.remainingTime() > delayMs) {
        m_policyRetryTimer.start(delayMs);
    }
}

void UserLifecycleController::evaluateNow()
{
    if (!m_started || m_startupReconstructionPending)
        return;
    evaluatePolicy();
}

QJsonObject UserLifecycleController::diagnostics() const
{
    QJsonObject result;
    result[QStringLiteral("started")] = m_started;
    result[QStringLiteral("startup_reconstruction_pending")] =
        m_startupReconstructionPending;
    result[QStringLiteral("system_wake_pending")] =
        m_systemWakePending.load();
    result[QStringLiteral("warmup_pending")] =
        QFile::exists(m_stateDir + QStringLiteral("/warmup.lock"));
    result[QStringLiteral("committed_week_reconstruction")] =
        m_committedWeekReconstruction;
    result[QStringLiteral("mce_query_attempts")] = m_mceQueryAttempts;
    result[QStringLiteral("mce_retry_count")] = m_mceRetryCount;
    result[QStringLiteral("mce_retry_scheduled")] =
        m_mceRetryTimer.isActive();
    result[QStringLiteral("mce_reconstruction_state")] =
        m_mceDecision;
    result[QStringLiteral("active_profile")] = m_activeProfileId;
    result[QStringLiteral("display_known")] = m_displayKnown;
    result[QStringLiteral("display_on")] = m_displayOn;
    result[QStringLiteral("alarm_known")] = m_alarmKnown;
    result[QStringLiteral("alarm_present")] = m_alarmPresent;
    result[QStringLiteral("alarm_service_available")] =
        m_timedServiceAvailable;
    result[QStringLiteral("timed_query_pending")] =
        m_timedQueryPending;
    result[QStringLiteral("alarm_last_verified_ms")] =
        static_cast<double>(m_alarmLastVerifiedMs);
    result[QStringLiteral("alarm_state_preserved_for_week")] =
        m_alarmStatePreservedForWeek;
    result[QStringLiteral("preserved_timed_stops")] =
        m_preservedTimedStops;
    result[QStringLiteral("oscillation_guard")] =
        m_alarmStatePreservedForWeek
        ? (expectedPreStopTimedLoss()
            ? QStringLiteral("confirmed-pre-stop-timed-disappearance")
            : QStringLiteral("confirmed-week-timed-disappearance"))
        : QStringLiteral("none");
    QJsonObject demands;
    for (auto it = m_demands.constBegin(); it != m_demands.constEnd(); ++it)
        demands[it.key()] = it.value();
    result[QStringLiteral("demands")] = demands;
    result[QStringLiteral("desired")] = statusValue(QStringLiteral("desired"));
    result[QStringLiteral("applied")] = statusValue(QStringLiteral("applied"));
    result[QStringLiteral("mode")] = statusValue(QStringLiteral("mode"));
    result[QStringLiteral("reason")] = statusValue(QStringLiteral("reason"));
    result[QStringLiteral("updated")] = statusValue(QStringLiteral("updated"));
    result[QStringLiteral("last_request_operation")] =
        m_lastRequestOperation;
    result[QStringLiteral("last_request_ms")] =
        static_cast<double>(m_lastRequestMs);
    result[QStringLiteral("stop_lock_present")] =
        QFile::exists(m_stopLockPath);
    result[QStringLiteral("stop_lock_generation")] =
        m_stopLockGeneration;
    result[QStringLiteral("stop_lock_phase")] =
        m_stopLockPhase;
    result[QStringLiteral("stop_cancel_generation")] =
        m_lastCancelGeneration;
    result[QStringLiteral("stop_cancel_ms")] =
        static_cast<double>(m_lastCancelMs);
    result[QStringLiteral("stop_in_progress")] =
        QFile::exists(m_stopInProgressPath);
    result[QStringLiteral("stop_decision")] =
        m_stopDecision;
    QString expectedGen;
    QString expectedAlarmGen;
    const bool timedLossExpected =
        expectedTimedLossValid(&expectedGen, &expectedAlarmGen);
    result[QStringLiteral("timed_loss_expected")] =
        timedLossExpected;
    result[QStringLiteral("pre_stop_timed_loss_expected")] =
        expectedPreStopTimedLoss();
    result[QStringLiteral("expected_timed_loss_generation")] =
        expectedGen;
    result[QStringLiteral("expected_timed_loss_alarm_generation")] =
        expectedAlarmGen;
    result[QStringLiteral("alarm_generation")] =
        statusValue(QStringLiteral("alarm.generation"));
    QString durableAlarmGen;
    loadDurableAlarmGeneration(&durableAlarmGen);
    result[QStringLiteral("durable_alarm_generation")] =
        durableAlarmGen;
    QString veto;
    result[QStringLiteral("leases_clear")] = leasesClear(&veto);
    result[QStringLiteral("lease_veto")] = veto;
    result[QStringLiteral("week_safe")] = internalWeekIdleSafe();
    result[QStringLiteral("lease_storage_ready")] =
        m_leaseStorageReady;
    return result;
}
