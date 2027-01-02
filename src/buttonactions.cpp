#include "buttonactions.h"

#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSaveFile>
#include <algorithm>
#include "statefile.h"

const QString ButtonActions::Screen = QStringLiteral("screen");
const QString ButtonActions::None = QStringLiteral("none");

namespace {
bool validAction(const QString &action)
{
    static const QRegularExpression pattern(
        QStringLiteral("\\A[a-z0-9._:-]{0,64}\\z"));
    return pattern.match(action).hasMatch();
}
} // namespace

ButtonActions::ButtonActions(const QString &path, QObject *parent)
    : QObject(parent)
    , m_path(path)
{
    QFile file(m_path);
    if (!file.open(QIODevice::ReadOnly))
        return;
    const QJsonObject saved =
        QJsonDocument::fromJson(file.readAll()).object();
    for (auto it = saved.begin(); it != saved.end(); ++it) {
        const int code = it.key().toInt();
        const QString action = it.value().toString();
        if (assignable(code) && validAction(action))
            m_actions.insert(code, action);
    }
}

bool ButtonActions::assignable(int code)
{
    // The stem keys of Android watches. input-event-codes.h lacks them.
    return code >= 750 && code <= 759;
}

void ButtonActions::setAvailable(QList<int> codes)
{
    std::sort(codes.begin(), codes.end());
    codes.erase(std::unique(codes.begin(), codes.end()), codes.end());
    if (codes == m_available)
        return;
    m_available = codes;
    emit changed();
}

bool ButtonActions::setAction(int code, const QString &action)
{
    if (!m_available.contains(code) || !validAction(action))
        return false;
    if (m_actions.value(code) == action)
        return true;
    QMap<int, QString> actions = m_actions;
    actions.insert(code, action);
    if (!save(actions))
        return false;
    m_actions = actions;
    emit changed();
    return true;
}

QString ButtonActions::toJson() const
{
    QJsonArray buttons;
    for (const int code : m_available) {
        buttons.append(QJsonObject{
            {QStringLiteral("code"), code},
            {QStringLiteral("action"), action(code)}});
    }
    return QString::fromUtf8(
        QJsonDocument(buttons).toJson(QJsonDocument::Compact));
}

bool ButtonActions::save(const QMap<int, QString> &actions) const
{
    QJsonObject saved;
    for (auto it = actions.begin(); it != actions.end(); ++it)
        saved.insert(QString::number(it.key()), it.value());
    QDir().mkpath(QFileInfo(m_path).absolutePath());
    QSaveFile file(m_path);
    if (openStateFile(file)) {
        file.write(QJsonDocument(saved).toJson(QJsonDocument::Compact));
        if (file.commit())
            return true;
    }
    qWarning() << "Buttons: cannot save," << file.errorString();
    return false;
}
