#include <QtTest/QtTest>
#include <QDBusConnection>

#include "wakeleasemanager.h"

class TestWakeLease : public QObject
{
    Q_OBJECT

private slots:
    void testLeaseHoldsTimedWakeLockUntilLastRelease();
    void testExpiryDropsLockAndDisarmsTimer();
    void testTtlClampAndRenew();
    void testRejectsInvalidArgumentsAndLimitsLeases();
    void testLeaseDroppedWhenCallerVanishes();

private:
    static QString idOf(const QJsonObject &reply)
    {
        return reply.value(QStringLiteral("leaseId")).toString();
    }
    static bool ok(const QJsonObject &reply)
    {
        return reply.value(QStringLiteral("ok")).toBool();
    }
    static QString reason(const QJsonObject &reply)
    {
        return reply.value(QStringLiteral("reason")).toString();
    }
    static bool lockHeld(const WakeLeaseManager &wake)
    {
        return wake.diagnostics().value(QStringLiteral("wake_lock_held"))
            .toBool();
    }
    static bool timerActive(const WakeLeaseManager &wake)
    {
        return wake.diagnostics().value(QStringLiteral("expiry_timer_active"))
            .toBool();
    }
    // The fake wake_lock file is not truncated by a rewrite, so every test
    // empties it before an action whose result it reads back.
    static QByteArray take(const QTemporaryDir &dir, const char *name)
    {
        QFile file(dir.filePath(QString::fromLatin1(name)));
        if (!file.open(QIODevice::ReadWrite))
            return QByteArray();
        const QByteArray data = file.readAll();
        file.resize(0);
        return data;
    }
    // Timeout in ms of the last "bolide_wake_lease <ns>" write, or -1.
    static qint64 lockTimeoutMs(const QByteArray &written)
    {
        const QList<QByteArray> parts = written.split(' ');
        if (parts.size() != 2 || parts.at(0) != "bolide_wake_lease")
            return -1;
        return parts.at(1).toLongLong() / 1000000;
    }
    static bool makeLockFiles(const QTemporaryDir &dir)
    {
        for (const char *name : {"wake_lock", "wake_unlock"}) {
            QFile file(dir.filePath(QString::fromLatin1(name)));
            if (!file.open(QIODevice::WriteOnly))
                return false;
        }
        return true;
    }
};

void TestWakeLease::testLeaseHoldsTimedWakeLockUntilLastRelease()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QVERIFY(makeLockFiles(dir));
    WakeLeaseManager wake;
    wake.setWakeLockDirectory(dir.path());

    // Nothing is held or armed while no lease exists.
    QVERIFY(take(dir, "wake_lock").isEmpty());
    QVERIFY(!lockHeld(wake));
    QVERIFY(!timerActive(wake));
    QVERIFY(!wake.leaseState().value(QStringLiteral("active")).toBool());

    // A lease takes a timed lock that outlives the lease by a margin.
    const QJsonObject first = wake.acquire(
        QStringLiteral("client"), QStringLiteral("songs-upload"), 30000);
    QVERIFY(ok(first));
    QCOMPARE(first.value(QStringLiteral("ttlMs")).toInt(), 30000);
    QVERIFY(!idOf(first).isEmpty());
    const qint64 firstMs = lockTimeoutMs(take(dir, "wake_lock"));
    QVERIFY2(firstMs > 30000 && firstMs <= 32000,
             qPrintable(QString::number(firstMs)));
    QVERIFY(lockHeld(wake));
    QVERIFY(timerActive(wake));

    // The lock follows the latest expiry among all leases.
    const QJsonObject second = wake.acquire(
        QStringLiteral("client"), QStringLiteral("sync"), 120000);
    QVERIFY(ok(second));
    const qint64 secondMs = lockTimeoutMs(take(dir, "wake_lock"));
    QVERIFY2(secondMs > 120000 && secondMs <= 122000,
             qPrintable(QString::number(secondMs)));

    // It stays held until the last lease is gone.
    QVERIFY(ok(wake.release(QStringLiteral("other"), idOf(second))));
    QVERIFY(take(dir, "wake_unlock").isEmpty());
    QVERIFY(lockHeld(wake));
    QVERIFY(timerActive(wake));
    QVERIFY(ok(wake.release(QStringLiteral("client"), idOf(first))));
    QCOMPARE(take(dir, "wake_unlock"), QByteArray("bolide_wake_lease"));
    QVERIFY(!lockHeld(wake));
    QVERIFY(!timerActive(wake));
    QCOMPARE(wake.leaseCount(), 0);

    // Releasing again is rejected and does not touch the lock.
    QCOMPARE(reason(wake.release(QStringLiteral("client"), idOf(first))),
             QStringLiteral("unknown-lease"));
    QVERIFY(take(dir, "wake_unlock").isEmpty());
}

void TestWakeLease::testExpiryDropsLockAndDisarmsTimer()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QVERIFY(makeLockFiles(dir));
    WakeLeaseManager wake;
    wake.setWakeLockDirectory(dir.path());

    const QString id = idOf(wake.acquire(
        QStringLiteral("client"), QStringLiteral("songs-upload"), 60000));
    QVERIFY(!id.isEmpty());
    QSignalSpy expired(&wake, &WakeLeaseManager::leaseExpired);

    // The timer is armed for the earliest expiry and fires without polling.
    wake.m_leases[id].expiresAtMs = WakeLeaseManager::nowMs() + 50;
    wake.update();
    QVERIFY(wake.m_expiryTimer.remainingTime() <= 60);
    QTRY_COMPARE_WITH_TIMEOUT(wake.leaseCount(), 0, 3000);
    QCOMPARE(expired.count(), 1);
    QCOMPARE(expired.constFirst().at(0).toString(), id);
    QCOMPARE(expired.constFirst().at(1).toString(),
             QStringLiteral("songs-upload"));
    QVERIFY(!timerActive(wake));
    QVERIFY(!lockHeld(wake));
    QCOMPARE(take(dir, "wake_unlock"), QByteArray("bolide_wake_lease"));

    // An expired lease can be neither renewed nor released.
    QCOMPARE(reason(wake.renew(QStringLiteral("client"), id, 5000)),
             QStringLiteral("unknown-lease"));
    QCOMPARE(reason(wake.release(QStringLiteral("client"), id)),
             QStringLiteral("unknown-lease"));
}

void TestWakeLease::testTtlClampAndRenew()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QVERIFY(makeLockFiles(dir));
    WakeLeaseManager wake;
    wake.setWakeLockDirectory(dir.path());

    // The TTL is clamped to 1 s..10 min and reported back.
    const QJsonObject shortLease = wake.acquire(
        QStringLiteral("client"), QStringLiteral("sync"), 10);
    QCOMPARE(shortLease.value(QStringLiteral("ttlMs")).toInt(), 1000);
    const QString id = idOf(shortLease);
    const qint64 shortExpiry = wake.m_leases.value(id).expiresAtMs;
    const qint64 shortMs = lockTimeoutMs(take(dir, "wake_lock"));
    QVERIFY2(shortMs > 1000 && shortMs <= 3000,
             qPrintable(QString::number(shortMs)));

    // Renewing extends the lease, the timer and the kernel lock.
    const QJsonObject renewed = wake.renew(
        QStringLiteral("someone-else"), id, 120000);
    QVERIFY(ok(renewed));
    QCOMPARE(renewed.value(QStringLiteral("ttlMs")).toInt(), 120000);
    QVERIFY(wake.m_leases.value(id).expiresAtMs > shortExpiry + 100000);
    QVERIFY(wake.m_expiryTimer.remainingTime() > 100000);
    const qint64 renewedMs = lockTimeoutMs(take(dir, "wake_lock"));
    QVERIFY2(renewedMs > 120000 && renewedMs <= 122000,
             qPrintable(QString::number(renewedMs)));

    const QJsonObject clamped = wake.renew(
        QStringLiteral("client"), id, 24 * 60 * 60 * 1000);
    QCOMPARE(clamped.value(QStringLiteral("ttlMs")).toInt(), 10 * 60 * 1000);
    QCOMPARE(wake.leaseCount(), 1);
    QCOMPARE(reason(wake.renew(QStringLiteral("client"),
                               QStringLiteral("no-such-lease"), 5000)),
             QStringLiteral("unknown-lease"));
}

void TestWakeLease::testRejectsInvalidArgumentsAndLimitsLeases()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QVERIFY(makeLockFiles(dir));
    WakeLeaseManager wake;
    wake.setWakeLockDirectory(dir.path());

    QCOMPARE(reason(wake.acquire(QString(), QStringLiteral("sync"), 5000)),
             QStringLiteral("caller-required"));
    QCOMPARE(reason(wake.acquire(QStringLiteral("  "),
                                 QStringLiteral("sync"), 5000)),
             QStringLiteral("caller-required"));
    for (const QString &purpose :
         {QString(), QStringLiteral("has space"), QStringLiteral("-lead"),
          QStringLiteral("semi;colon"), QString(65, QLatin1Char('a'))}) {
        const QJsonObject rejected =
            wake.acquire(QStringLiteral("client"), purpose, 5000);
        QVERIFY(!ok(rejected));
        QCOMPARE(reason(rejected), QStringLiteral("invalid-purpose"));
    }
    QCOMPARE(wake.leaseCount(), 0);
    QVERIFY(!lockHeld(wake));

    // 64 characters is the longest accepted purpose.
    const QString longId = idOf(wake.acquire(
        QStringLiteral("client"), QString(64, QLatin1Char('a')), 5000));
    QVERIFY(!longId.isEmpty());
    QVERIFY(ok(wake.release(QStringLiteral("client"), longId)));

    // The cap rejects only the extra lease and leaves the lock alone.
    const int cap = WakeLeaseManager::MAX_LEASES;
    QStringList ids;
    for (int i = 0; i < cap; ++i) {
        const QJsonObject lease = wake.acquire(
            QStringLiteral("client"), QStringLiteral("sync"), 5000);
        QVERIFY(ok(lease));
        ids.append(idOf(lease));
    }
    QCOMPARE(wake.leaseCount(), cap);
    take(dir, "wake_lock");
    const QJsonObject overflow = wake.acquire(
        QStringLiteral("client"), QStringLiteral("sync"), 5000);
    QVERIFY(!ok(overflow));
    QCOMPARE(reason(overflow), QStringLiteral("too-many-leases"));
    QCOMPARE(wake.leaseCount(), cap);
    QVERIFY(take(dir, "wake_lock").isEmpty());

    QVERIFY(ok(wake.release(QStringLiteral("client"), ids.takeFirst())));
    QVERIFY(ok(wake.acquire(QStringLiteral("client"),
                            QStringLiteral("sync"), 5000)));
}

void TestWakeLease::testLeaseDroppedWhenCallerVanishes()
{
    QDBusConnection session = QDBusConnection::sessionBus();
    if (!session.isConnected())
        QSKIP("no D-Bus session bus (run under dbus-run-session)");

    const QString connectionA = QStringLiteral("wake-lease-caller-a");
    const QString connectionB = QStringLiteral("wake-lease-caller-b");
    QString callerA;
    QString callerB;
    {
        QDBusConnection a = QDBusConnection::connectToBus(
            QDBusConnection::SessionBus, connectionA);
        QDBusConnection b = QDBusConnection::connectToBus(
            QDBusConnection::SessionBus, connectionB);
        QVERIFY(a.isConnected() && b.isConnected());
        callerA = a.baseService();
        callerB = b.baseService();
    }
    QVERIFY(callerA.startsWith(QLatin1Char(':')));
    QVERIFY(callerA != callerB);

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QVERIFY(makeLockFiles(dir));
    WakeLeaseManager wake;
    wake.setBusConnection(session);
    wake.setWakeLockDirectory(dir.path());

    QVERIFY(ok(wake.acquire(callerA, QStringLiteral("upload"), 60000)));
    QVERIFY(ok(wake.acquire(callerA, QStringLiteral("sync"), 60000)));
    QVERIFY(ok(wake.acquire(callerB, QStringLiteral("backup"), 60000)));
    QCOMPARE(wake.m_callerWatcher.watchedServices().size(), 2);

    // A crashed caller loses its leases; another caller keeps the lock.
    QDBusConnection::disconnectFromBus(connectionA);
    QTRY_COMPARE_WITH_TIMEOUT(wake.leaseCount(), 1, 5000);
    QCOMPARE(wake.leaseState().value(QStringLiteral("leases")).toArray()
                 .first().toObject().value(QStringLiteral("caller"))
                 .toString(), callerB);
    QVERIFY(!wake.m_callerWatcher.watchedServices().contains(callerA));
    QVERIFY(lockHeld(wake));
    QVERIFY(take(dir, "wake_unlock").isEmpty());

    QDBusConnection::disconnectFromBus(connectionB);
    QTRY_COMPARE_WITH_TIMEOUT(wake.leaseCount(), 0, 5000);
    QVERIFY(!timerActive(wake));
    QVERIFY(!lockHeld(wake));
    QVERIFY(wake.m_callerWatcher.watchedServices().isEmpty());
    QCOMPARE(take(dir, "wake_unlock"), QByteArray("bolide_wake_lease"));
}

QTEST_MAIN(TestWakeLease)
#include "tst_wakelease.moc"
