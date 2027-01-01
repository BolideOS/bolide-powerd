/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "notificationsink.h"

#include "privatefile.h"

#include <QCryptographicHash>
#include <QDBusArgument>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDateTime>
#include <QDebug>
#include <QSharedPointer>
#include <QTimer>

namespace {

const QString kService = QStringLiteral("org.freedesktop.Notifications");
const QString kPath = QStringLiteral("/org/freedesktop/Notifications");
const QString kOwner = QStringLiteral("bolide-syncd");
const QString kPhoneIdHint = QStringLiteral("x-bolide-phone-id");
const QString kFingerprintHint = QStringLiteral("x-bolide-fingerprint");

constexpr int kMaxNotifications = 50;
constexpr int kMaxTextLength = 500;
constexpr int kRetryMs = 1000;

// Counts the calls a snapshot takes and reports once, when all are answered.
struct Pending {
    SnapshotSink::Done done;
    QJsonObject seen;
    int calls = 0;
    bool ok = true;
};

} // namespace

struct NotificationSink::Notification {
    explicit Notification(const QJsonObject &item)
        : id(item.value(QStringLiteral("id")).toString())
        , app(shortened(item.value(QStringLiteral("app")).toString()))
        , title(shortened(item.value(QStringLiteral("title")).toString()))
        , text(shortened(item.value(QStringLiteral("text")).toString()))
        , timeMs(static_cast<qint64>(
              item.value(QStringLiteral("time_ms")).toDouble()))
        , silent(item.value(QStringLiteral("silent")).toBool())
    {
        const QByteArray content = QJsonDocument(QJsonArray{
            app, title, text, static_cast<double>(timeMs)}).toJson();
        fingerprint = QString::fromLatin1(
            QCryptographicHash::hash(content, QCryptographicHash::Sha256)
                .toHex().left(16));
    }

    static QString shortened(const QString &text)
    {
        if (text.size() <= kMaxTextLength)
            return text;
        // Not through the middle of an emoji.
        const int length = text.at(kMaxTextLength - 1).isHighSurrogate()
            ? kMaxTextLength - 1 : kMaxTextLength;
        return text.left(length);
    }

    QVariantMap hints(bool vibrate) const
    {
        QVariantMap hints{
            {QStringLiteral("x-nemo-owner"), kOwner},
            {QStringLiteral("x-nemo-timestamp"),
             QDateTime::fromMSecsSinceEpoch(timeMs, Qt::UTC)
                 .toString(Qt::ISODate)},
            {kPhoneIdHint, id},
            {kFingerprintHint, fingerprint}};
        if (vibrate) {
            hints.insert(QStringLiteral("x-nemo-feedback"),
                         QStringLiteral("notif_strong"));
            // Lipstick pops up what has a preview.
            hints.insert(QStringLiteral("x-nemo-preview-summary"), title);
            hints.insert(QStringLiteral("x-nemo-preview-body"), text);
        }
        return hints;
    }

    QString id;
    QString app;
    QString title;
    QString text;
    qint64 timeMs;
    bool silent;
    QString fingerprint;
};

NotificationSink::NotificationSink(const QDBusConnection &session,
                                   const QString &seenPath, QObject *parent)
    : QObject(parent)
    , m_bus(session)
    , m_seenPath(seenPath)
{
}

void NotificationSink::replace(const QJsonArray &items, Done done)
{
    replaceBy(QDeadlineTimer(m_patienceMs), items, done);
}

void NotificationSink::replaceBy(const QDeadlineTimer &deadline,
                                 const QJsonArray &items, Done done)
{
    if (!m_bus.isConnected()) {
        // A connection that failed is never tried again under its name.
        const QString name = QStringLiteral("notifications");
        QDBusConnection::disconnectFromBus(name);
        m_bus = QDBusConnection::connectToBus(QDBusConnection::SessionBus,
                                              name);
    }
    call(QStringLiteral("GetNotifications"), {kOwner}, deadline,
         [this, deadline, items, done](const QDBusMessage &reply) {
        const QDBusError::ErrorType error = QDBusError(reply).type();
        if ((error == QDBusError::ServiceUnknown ||
             error == QDBusError::Disconnected) && !deadline.hasExpired()) {
            QTimer::singleShot(kRetryMs, this, [this, deadline, items, done] {
                replaceBy(deadline, items, done);
            });
            return;
        }
        ShownMap shown;
        QList<uint> strays;
        if (!readShown(reply, &shown, &strays)) {
            done(false);
            return;
        }
        apply(items, shown, strays, deadline, done);
    });
}

bool NotificationSink::readShown(const QDBusMessage &reply, ShownMap *shown,
                                 QList<uint> *strays) const
{
    if (reply.type() != QDBusMessage::ReplyMessage ||
        reply.signature() != QLatin1String("a(susssasa{sv}i)"))
        return false;
    const QDBusArgument list =
        reply.arguments().constFirst().value<QDBusArgument>();
    list.beginArray();
    while (!list.atEnd()) {
        QString text;
        QStringList actions;
        QVariantMap hints;
        int timeout = 0;
        Shown entry;
        list.beginStructure();
        list >> text >> entry.watchId >> text >> text >> text >> actions
             >> hints >> timeout;
        list.endStructure();
        entry.fingerprint = hints.value(kFingerprintHint).toString();
        const QString id = hints.value(kPhoneIdHint).toString();
        if (id.isEmpty() || shown->contains(id))
            strays->append(entry.watchId);
        else
            shown->insert(id, entry);
    }
    list.endArray();
    return true;
}

void NotificationSink::apply(const QJsonArray &items, const ShownMap &shown,
                             const QList<uint> &strays,
                             const QDeadlineTimer &deadline, Done done)
{
    const QJsonObject seenBefore = PrivateFile::read(m_seenPath);
    const auto pending = QSharedPointer<Pending>::create();
    pending->done = done;

    QList<QPair<Notification, uint>> toShow;
    ShownMap toClose = shown;
    int vibrating = -1;
    for (const QJsonValue &item : items) {
        const Notification notification(item.toObject());
        if (notification.id.isEmpty() ||
            pending->seen.contains(notification.id))
            continue;
        if (pending->seen.size() == kMaxNotifications)
            break;
        const Shown current = toClose.take(notification.id);
        const bool isNew = current.watchId == 0 &&
            !seenBefore.contains(notification.id);
        const QString before = current.watchId
            ? current.fingerprint
            : seenBefore.value(notification.id).toString();
        pending->seen.insert(notification.id, notification.fingerprint);
        if (before == notification.fingerprint)
            continue;
        // The phone lists the newest first.
        if (isNew && !notification.silent && vibrating < 0)
            vibrating = toShow.size();
        toShow.append({notification, current.watchId});
    }

    // Held until every call has been made, so no early answer ends it.
    pending->calls = 1;
    const auto answered = [this, pending](bool ok) {
        pending->ok = pending->ok && ok;
        if (--pending->calls > 0)
            return;
        // After a failure the same snapshot comes again. Without the record
        // what did get shown is still recognised by its hints.
        if (pending->ok)
            pending->ok = PrivateFile::write(
                m_seenPath, QJsonDocument(pending->seen));
        pending->done(pending->ok);
    };
    QList<uint> closing = strays;
    for (const Shown &gone : qAsConst(toClose))
        closing.append(gone.watchId);
    for (uint watchId : qAsConst(closing)) {
        ++pending->calls;
        call(QStringLiteral("CloseNotification"), {watchId}, deadline,
             [answered](const QDBusMessage &reply) {
            answered(reply.type() == QDBusMessage::ReplyMessage);
        });
    }
    // Oldest first, as if they had just come in.
    for (int i = toShow.size() - 1; i >= 0; --i) {
        ++pending->calls;
        notify(toShow.at(i).first, toShow.at(i).second, i == vibrating,
               deadline, answered);
    }
    answered(true);
}

void NotificationSink::notify(const Notification &notification,
                              uint replaces, bool vibrate,
                              const QDeadlineTimer &deadline,
                              std::function<void(bool)> answered)
{
    call(QStringLiteral("Notify"),
         {notification.app, replaces, QStringLiteral("ios-mail-outline"),
          notification.title, notification.text, QStringList(),
          notification.hints(vibrate), -1}, deadline,
         [=](const QDBusMessage &reply) {
        const bool ok = reply.type() == QDBusMessage::ReplyMessage;
        // Zero: the one to replace was dismissed a moment ago. Its new content
        // has not been seen yet.
        if (ok && replaces && reply.arguments().value(0).toUInt() == 0)
            notify(notification, 0, vibrate, deadline, answered);
        else
            answered(ok);
    });
}

void NotificationSink::call(
    const QString &method, const QVariantList &arguments,
    const QDeadlineTimer &deadline,
    std::function<void(const QDBusMessage &)> handler)
{
    QDBusMessage message =
        QDBusMessage::createMethodCall(kService, kPath, kService, method);
    message.setArguments(arguments);
    auto *watcher =
        new QDBusPendingCallWatcher(m_bus.asyncCall(
            message, qMax(1, int(deadline.remainingTime()))), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [method, handler](QDBusPendingCallWatcher *finished) {
        finished->deleteLater();
        const QDBusMessage reply = finished->reply();
        if (reply.type() != QDBusMessage::ReplyMessage)
            qWarning().noquote() << "Notifications:" << method << "failed,"
                                 << reply.errorName();
        handler(reply);
    });
}
