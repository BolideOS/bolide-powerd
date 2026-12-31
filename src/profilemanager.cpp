#include "profilemanager.h"
#include "common.h"
#include "statefile.h"
#include <QDir>
#include <QFile>
#include <QSaveFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QSet>
#include <QDateTime>
#include <QDebug>

namespace {

PowerProfile hikeBalancedProfile()
{
    PowerProfile profile;
    profile.id = QStringLiteral("hike_balanced");
    profile.name = QStringLiteral("Hike Balanced");
    profile.icon = QStringLiteral("ios-hiking");
    profile.color = QStringLiteral("#2E7D32");
    profile.builtin = true;
    profile.sensors = SensorConfig();
    profile.radios = RadioConfig();
    profile.system.background_sync = BackgroundSyncMode::Off;
    profile.system.always_on_display = false;
    profile.system.tilt_to_wake = false;
    profile.cpu.governor = CpuGovernor::Schedutil;
    profile.cpu.max_cores = 1;
    profile.cpu.screen_boost = false;
    profile.processes.audio_enabled = false;
    profile.processes.pulseaudio = ServiceState::Stopped;
    profile.processes.btsyncd = ServiceState::Stopped;
    profile.processes.sensorfwd = ServiceState::Auto;
    return profile;
}

bool readCanonicalProfiles(QJsonObject *root)
{
    if (!root)
        return false;
    QString path = QString::fromLocal8Bit(qgetenv("POWERD_DEFAULT_PROFILES"));
    if (path.isEmpty())
        path = QLatin1String(POWERD_DEFAULT_PROFILES_PATH);
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return false;
    QJsonParseError error;
    const QJsonDocument document =
        QJsonDocument::fromJson(file.readAll(), &error);
    file.close();
    if (error.error != QJsonParseError::NoError || !document.isObject())
        return false;
    *root = document.object();
    return true;
}

} // namespace

ProfileManager::ProfileManager(const QString &configDir, QObject *parent)
    : QObject(parent)
    , m_configDir(configDir)
{
}

QList<PowerProfile> ProfileManager::profiles() const
{
    return m_profiles;
}

PowerProfile ProfileManager::profile(const QString &id) const
{
    for (const auto &p : m_profiles) {
        if (p.id.compare(id, Qt::CaseInsensitive) == 0) {
            return p;
        }
    }
    return PowerProfile();
}

bool ProfileManager::hasProfile(const QString &id) const
{
    for (const auto &p : m_profiles) {
        if (p.id.compare(id, Qt::CaseInsensitive) == 0) {
            return true;
        }
    }
    return false;
}

bool ProfileManager::addProfile(const PowerProfile &profile)
{
    PowerProfile p = profile;
    
    // Auto-generate ID if empty
    if (p.id.isEmpty()) {
        p.id = generateProfileId();
    }
    
    // Check if profile is valid
    if (!p.isValid()) {
        qWarning() << "Cannot add invalid profile";
        return false;
    }
    
    // Check for duplicate ID
    if (hasProfile(p.id)) {
        qWarning() << "Profile with id" << p.id << "already exists";
        return false;
    }
    
    m_profiles.append(p);
    emit profilesChanged();
    return true;
}

bool ProfileManager::updateProfile(const PowerProfile &profile)
{
    if (!profile.isValid()) {
        qWarning() << "Cannot update with invalid profile";
        return false;
    }
    
    for (int i = 0; i < m_profiles.size(); ++i) {
        if (m_profiles[i].id.compare(profile.id, Qt::CaseInsensitive) == 0) {
            m_profiles[i] = profile;
            emit profilesChanged();
            return true;
        }
    }
    
    qWarning() << "Profile" << profile.id << "not found for update";
    return false;
}

bool ProfileManager::deleteProfile(const QString &id)
{
    // Cannot delete active profile
    if (m_activeProfileId.compare(id, Qt::CaseInsensitive) == 0) {
        qWarning() << "Cannot delete active profile" << id;
        return false;
    }
    
    for (int i = 0; i < m_profiles.size(); ++i) {
        if (m_profiles[i].id.compare(id, Qt::CaseInsensitive) == 0) {
            if (m_profiles[i].builtin) {
                qWarning() << "Cannot delete built-in profile" << id;
                return false;
            }
            m_profiles.removeAt(i);
            emit profilesChanged();
            return true;
        }
    }
    
    qWarning() << "Profile" << id << "not found for deletion";
    return false;
}

QString ProfileManager::activeProfileId() const
{
    return m_activeProfileId;
}

PowerProfile ProfileManager::activeProfile() const
{
    return profile(m_activeProfileId);
}

bool ProfileManager::setActiveProfile(const QString &id)
{
    if (!hasProfile(id)) {
        qWarning() << "Cannot set active profile to non-existent" << id;
        return false;
    }
    
    if (m_activeProfileId.compare(id, Qt::CaseInsensitive) != 0) {
        m_activeProfileId = id;
        PowerProfile p = profile(id);
        emit activeProfileChanged(id, p.name);
    }
    
    return true;
}

QMap<QString, QString> ProfileManager::workoutProfiles() const
{
    return m_workoutProfiles;
}

bool ProfileManager::setWorkoutProfile(const QString &workoutType, const QString &profileId)
{
    if (!profileId.isEmpty() && !hasProfile(profileId)) {
        qWarning() << "Cannot assign non-existent profile" << profileId << "to workout" << workoutType;
        return false;
    }
    
    if (profileId.isEmpty()) {
        m_workoutProfiles.remove(workoutType);
    } else {
        m_workoutProfiles[workoutType] = profileId;
    }
    
    return true;
}

QString ProfileManager::workoutProfileId(const QString &workoutType) const
{
    return m_workoutProfiles.value(workoutType, QString());
}

bool ProfileManager::loadProfiles()
{
    QString filePath = profilesFilePath();
    QFile file(filePath);
    
    if (!file.exists()) {
        qInfo() << "Profiles file does not exist, loading defaults";
        loadDefaultProfiles();
        return true;
    }
    
    if (!file.open(QIODevice::ReadOnly)) {
        qWarning() << "Failed to open profiles file:" << filePath;
        loadDefaultProfiles();
        return false;
    }
    
    QByteArray data = file.readAll();
    file.close();
    
    QJsonParseError parseError;
    QJsonDocument doc = QJsonDocument::fromJson(data, &parseError);
    
    if (parseError.error != QJsonParseError::NoError) {
        qWarning() << "Failed to parse profiles JSON:" << parseError.errorString();
        loadDefaultProfiles();
        return false;
    }
    
    if (!doc.isObject()) {
        qWarning() << "Profiles JSON is not an object";
        loadDefaultProfiles();
        return false;
    }
    
    QJsonObject root = doc.object();
    
    // Load profiles array
    m_profiles.clear();
    QSet<QString> profilesMissingSampling;
    QSet<QString> profilesMissingFeatures;
    QJsonArray profilesArray = root.value(QStringLiteral("profiles")).toArray();
    for (const auto &v : profilesArray) {
        const QJsonObject profileJson = v.toObject();
        PowerProfile p = PowerProfile::fromJson(profileJson);
        if (p.isValid()) {
            m_profiles.append(p);
            const QString profileKey = p.id.toLower();
            if (!profileJson.contains(QStringLiteral("sampling")))
                profilesMissingSampling.insert(profileKey);
            if (!profileJson.contains(QStringLiteral("features")))
                profilesMissingFeatures.insert(profileKey);
        } else {
            qWarning() << "Skipping invalid profile in JSON";
        }
    }
    QJsonObject canonical;
    const bool haveCanonical = readCanonicalProfiles(&canonical);
    QList<PowerProfile> canonicalProfiles;
    if (haveCanonical) {
        const QJsonArray canonicalArray =
            canonical.value(QStringLiteral("profiles")).toArray();
        for (const auto &value : canonicalArray) {
            const PowerProfile profile =
                PowerProfile::fromJson(value.toObject());
            if (!profile.isValid())
                continue;
            canonicalProfiles.append(profile);
            if (!hasProfile(profile.id))
                m_profiles.append(profile);
            for (PowerProfile &saved : m_profiles) {
                if (saved.id.compare(
                        profile.id, Qt::CaseInsensitive) != 0) {
                    continue;
                }
                const QString profileKey = saved.id.toLower();
                if (profilesMissingSampling.contains(profileKey))
                    saved.sampling = profile.sampling;
                if (profilesMissingFeatures.contains(profileKey))
                    saved.features = profile.features;
                if (saved.builtin && saved.description.isEmpty())
                    saved.description = profile.description;
                if (profile.id == QLatin1String("week") &&
                    saved.builtin) {
                    saved.cpu.screen_boost =
                        profile.cpu.screen_boost;
                    if (saved.name == QLatin1String("Week"))
                        saved.name = profile.name;
                }
                break;
            }
        }
    }

    const QString savedActive =
        root.value(QStringLiteral("active_profile")).toString();
    bool migrateLegacyDefaultActive = false;
    if (savedActive == QLatin1String("smartwatch_indoor")) {
        const PowerProfile saved = profile(savedActive);
        for (const PowerProfile &defaults : canonicalProfiles) {
            if (defaults.id == savedActive &&
                saved.isValid() && saved == defaults) {
                migrateLegacyDefaultActive = true;
                break;
            }
        }
    }
    
    // Load active profile
    m_activeProfileId = migrateLegacyDefaultActive
        ? QStringLiteral("week") : savedActive;
    if (m_activeProfileId.isEmpty() || !hasProfile(m_activeProfileId)) {
        qWarning() << "Invalid active profile, defaulting to week";
        m_activeProfileId = QStringLiteral("week");
        if (!hasProfile(m_activeProfileId) && !m_profiles.isEmpty()) {
            m_activeProfileId = m_profiles.first().id;
        }
    }
    
    // Load workout profiles
    m_workoutProfiles.clear();
    QJsonObject workoutObj = root.value(QStringLiteral("workout_profiles")).toObject();
    for (auto it = workoutObj.constBegin(); it != workoutObj.constEnd(); ++it) {
        m_workoutProfiles[it.key()] = it.value().toString();
    }
    if (haveCanonical) {
        const QJsonObject canonicalWorkouts =
            canonical.value(QStringLiteral("workout_profiles")).toObject();
        for (auto it = canonicalWorkouts.constBegin();
             it != canonicalWorkouts.constEnd(); ++it) {
            if (!m_workoutProfiles.contains(it.key()))
                m_workoutProfiles[it.key()] = it.value().toString();
        }
        m_workoutProfiles.remove(QStringLiteral("hiking"));
    }
    
    qInfo() << "Loaded" << m_profiles.size() << "profiles from" << filePath;
    return true;
}

bool ProfileManager::saveProfiles()
{
    ensureConfigDir();
    
    QJsonObject root;
    
    // Save active profile
    root[QStringLiteral("active_profile")] = m_activeProfileId;
    
    // Save workout profiles
    QJsonObject workoutObj;
    for (auto it = m_workoutProfiles.constBegin(); it != m_workoutProfiles.constEnd(); ++it) {
        workoutObj[it.key()] = it.value();
    }
    root[QStringLiteral("workout_profiles")] = workoutObj;
    
    // Save profiles array
    QJsonArray profilesArray;
    for (const auto &p : m_profiles) {
        profilesArray.append(p.toJson());
    }
    root[QStringLiteral("profiles")] = profilesArray;
    
    QJsonDocument doc(root);
    
    QString filePath = profilesFilePath();
    QSaveFile file(filePath);
    
    if (!openStateFile(file)) {
        qWarning() << "Failed to open profiles file for writing:" << filePath;
        return false;
    }
    
    file.write(doc.toJson(QJsonDocument::Indented));
    
    if (!file.commit()) {
        qWarning() << "Failed to write profiles file";
        return false;
    }
    
    qInfo() << "Saved" << m_profiles.size() << "profiles to" << filePath;
    return true;
}

void ProfileManager::loadDefaultProfiles()
{
    m_profiles.clear();
    m_workoutProfiles.clear();

    // Allow override via environment variable (for testing)
    QString defaultsPath = QString::fromLocal8Bit(qgetenv("POWERD_DEFAULT_PROFILES"));
    if (defaultsPath.isEmpty()) {
        defaultsPath = QLatin1String(POWERD_DEFAULT_PROFILES_PATH);
    }
    QFile file(defaultsPath);

    if (!file.open(QIODevice::ReadOnly)) {
        qWarning() << "Cannot open default profiles:" << defaultsPath;
        // Absolute minimum fallback — single usable profile
        PowerProfile p;
        p.id = QStringLiteral("week");
        p.name = QStringLiteral("Week");
        p.icon = QStringLiteral("ios-calendar");
        p.color = QStringLiteral("#4CAF50");
        p.builtin = true;
        p.sensors = SensorConfig();
        p.system.always_on_display = false;
        p.system.tilt_to_wake = false;
        p.system.background_sync = BackgroundSyncMode::Off;
        p.cpu.governor = CpuGovernor::Schedutil;
        p.cpu.max_cores = 1;
        p.cpu.screen_boost = true;
        p.processes.audio_enabled = false;
        p.processes.pulseaudio = ServiceState::Stopped;
        p.processes.btsyncd = ServiceState::Stopped;
        p.processes.sensorfwd = ServiceState::Auto;
        m_profiles.append(p);
        m_profiles.append(hikeBalancedProfile());
        m_workoutProfiles[QStringLiteral("hike")] =
            QStringLiteral("hike_balanced");
        m_activeProfileId = p.id;
        qInfo() << "Using minimal fallback profile";
        return;
    }

    QJsonParseError err;
    QJsonDocument doc = QJsonDocument::fromJson(file.readAll(), &err);
    file.close();

    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        qWarning() << "Failed to parse default profiles:" << err.errorString();
        return;
    }

    QJsonObject root = doc.object();

    // Load profiles
    QJsonArray arr = root.value(QStringLiteral("profiles")).toArray();
    for (const auto &v : arr) {
        PowerProfile p = PowerProfile::fromJson(v.toObject());
        if (p.isValid()) {
            m_profiles.append(p);
        }
    }
    if (!hasProfile(QStringLiteral("hike_balanced")))
        m_profiles.append(hikeBalancedProfile());

    // Active profile
    m_activeProfileId = root.value(QStringLiteral("active_profile")).toString();
    if (m_activeProfileId.isEmpty() && !m_profiles.isEmpty()) {
        m_activeProfileId = m_profiles.first().id;
    }

    // Workout profiles
    QJsonObject wpObj = root.value(QStringLiteral("workout_profiles")).toObject();
    for (auto it = wpObj.constBegin(); it != wpObj.constEnd(); ++it) {
        m_workoutProfiles[it.key()] = it.value().toString();
    }
    m_workoutProfiles.remove(QStringLiteral("hiking"));
    if (!m_workoutProfiles.contains(QStringLiteral("hike")))
        m_workoutProfiles[QStringLiteral("hike")] =
            QStringLiteral("hike_balanced");

    qInfo() << "Loaded" << m_profiles.size() << "default profiles from" << defaultsPath;
}

QString ProfileManager::generateProfileId() const
{
    QString base = QStringLiteral("custom_profile_");
    qint64 timestamp = QDateTime::currentMSecsSinceEpoch();
    return base + QString::number(timestamp);
}

QString ProfileManager::profilesFilePath() const
{
    return m_configDir + QLatin1Char('/') + QLatin1String(POWERD_PROFILES_FILE);
}

void ProfileManager::ensureConfigDir()
{
    QDir dir(m_configDir);
    if (!dir.exists()) {
        if (dir.mkpath(QStringLiteral("."))) {
            qInfo() << "Created config directory:" << m_configDir;
        } else {
            qWarning() << "Failed to create config directory:" << m_configDir;
        }
    }
}
