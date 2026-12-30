#include <QtTest>

#include "bandcontroller.h"
#include "gnssreceiver.h"
#include "workouttrack.h"

#include <QFile>
#include <QTemporaryDir>

class TestGnssReceiver : public QObject
{
    Q_OBJECT

private slots:
    void init()
    {
        m_dir.reset(new QTemporaryDir);
        QVERIFY(m_dir->isValid());
        for (const char *name : {"wake_lock", "wake_unlock"}) {
            QFile file(m_dir->filePath(QString::fromLatin1(name)));
            QVERIFY(file.open(QIODevice::WriteOnly));
        }
    }

    void testContinuousRunsUntilTurnedOff();
    void testPeriodicRestsAfterAGoodFix();
    void testNoSignalRestsLongerEachTime();
    void testFailedReceiverIsRetried();
    void testTurnedOnAgainWhileStopping();
    void testStopWaitsForTheReceiverToSleep();

    void testDistanceIgnoresWanderAndJumps();
    void testInterruptedTrackDoesNotCount();
    void testPaceFollowsTheLastHalfMinute();
    void testClimbNeedsARealRise();
    void testHeightsCoverTheWholeWorkout();

private:
    // A stand-in for bolide-gnss: prints the lines, then waits for the end
    // of its input like the real one. Every start adds a line to "starts".
    void prepare(GnssReceiver *receiver, const QByteArray &lines,
                 const QByteArray &end = "cat >/dev/null\n")
    {
        const QString path = m_dir->filePath(QStringLiteral("fake-gnss.sh"));
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        file.write("#!/bin/sh\necho x >> " +
                   m_dir->filePath(QStringLiteral("starts")).toLocal8Bit() +
                   "\n" + lines + end);
        file.close();
        file.setPermissions(QFile::ReadOwner | QFile::WriteOwner |
                            QFile::ExeOwner);
        receiver->m_program = path;
        receiver->setWakeLockDirectory(m_dir->path());
    }

    QByteArray content(const char *name) const
    {
        QFile file(m_dir->filePath(QString::fromLatin1(name)));
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
    }

    int starts() const { return content("starts").count('x'); }

    QScopedPointer<QTemporaryDir> m_dir;
};

void TestGnssReceiver::testContinuousRunsUntilTurnedOff()
{
    GnssReceiver receiver;
    prepare(&receiver, "echo 'sats 9 5 34.0'\n"
                       "echo 'fix 46.85 -121.76 1024.5 6 1.5'\n"
                       "echo 'fix broken'\n"
                       "echo 'fix 46.86 -121.76 1025.0 7 1.5'\n");
    QSignalSpy fixes(&receiver, &GnssReceiver::fix);
    receiver.setInterval(1000);
    QTRY_COMPARE(fixes.count(), 2);
    QCOMPARE(fixes.at(0).at(0).toDouble(), 46.85);
    QCOMPARE(fixes.at(0).at(1).toDouble(), -121.76);
    QCOMPARE(fixes.at(0).at(2).toDouble(), 1024.5);
    QCOMPARE(fixes.at(0).at(3).toDouble(), 6.0);
    QVERIFY(receiver.running());
    QVERIFY(content("wake_lock").startsWith("bolide-gnss "));
    QVERIFY(content("wake_unlock").isEmpty());

    receiver.setInterval(0);
    QTRY_VERIFY(!receiver.running());
    QCOMPARE(content("wake_unlock"), QByteArray("bolide-gnss"));
    QCOMPARE(starts(), 1);
}

void TestGnssReceiver::testPeriodicRestsAfterAGoodFix()
{
    GnssReceiver receiver;
    receiver.m_settleMs = 50;
    prepare(&receiver, "echo 'fix 46.85 -121.76 1024.5 40 0'\n");
    QSignalSpy fixes(&receiver, &GnssReceiver::fix);
    receiver.setInterval(1500);
    // A rough fix gets a little longer to improve, then it is off.
    QTRY_VERIFY(fixes.count() == 1 && !receiver.running());
    QVERIFY(receiver.m_wakeAlarm->armed());
    QCOMPARE(content("wake_unlock"), QByteArray("bolide-gnss"));
    QTRY_COMPARE(fixes.count(), 2);
    receiver.setInterval(0);
    QVERIFY(!receiver.m_wakeAlarm->armed());
}

void TestGnssReceiver::testNoSignalRestsLongerEachTime()
{
    GnssReceiver receiver;
    receiver.m_firstSearchLimitMs = 100;
    prepare(&receiver, "echo 'sats 0 0 0.0'\n");
    QSignalSpy faults(&receiver, &GnssReceiver::fault);
    receiver.setInterval(60000);
    QTRY_COMPARE(faults.count(), 1);
    QCOMPARE(faults.at(0).at(0).toString(), QStringLiteral("gps_no_signal"));
    QCOMPARE(receiver.m_restMs, 120000);
    QTRY_VERIFY(!receiver.running());

    receiver.begin();
    QTRY_COMPARE(faults.count(), 2);
    QCOMPARE(receiver.m_restMs, 240000);
}

void TestGnssReceiver::testFailedReceiverIsRetried()
{
    GnssReceiver receiver;
    receiver.m_firstRetryMs = 50;
    prepare(&receiver, QByteArray(), "exit 3\n");
    QSignalSpy faults(&receiver, &GnssReceiver::fault);
    receiver.setInterval(1000);
    QTRY_VERIFY(faults.count() >= 2);
    QCOMPARE(faults.at(0).at(0).toString(),
             QStringLiteral("gps_receiver_failed"));
    receiver.setInterval(0);

    receiver.m_program = m_dir->filePath(QStringLiteral("missing"));
    faults.clear();
    receiver.setInterval(1000);
    QTRY_VERIFY(faults.count() >= 1);
}

void TestGnssReceiver::testTurnedOnAgainWhileStopping()
{
    GnssReceiver receiver;
    prepare(&receiver, "echo 'fix 46.85 -121.76 1024.5 6 0'\n");
    QSignalSpy fixes(&receiver, &GnssReceiver::fix);
    QSignalSpy faults(&receiver, &GnssReceiver::fault);
    receiver.setInterval(1000);
    QTRY_COMPARE(fixes.count(), 1);
    receiver.setInterval(0);
    receiver.setInterval(1000);
    QTRY_COMPARE(fixes.count(), 2);
    QCOMPARE(starts(), 2);
    QCOMPARE(faults.count(), 0);
}

void TestGnssReceiver::testStopWaitsForTheReceiverToSleep()
{
    const QByteArray sleepy = "trap 'echo x >> " +
        m_dir->filePath(QStringLiteral("hurried")).toLocal8Bit() +
        "; exit 0' TERM\ncat >/dev/null\nsleep 1 & wait\n";
    GnssReceiver receiver;
    prepare(&receiver, "echo 'fix 46.85 -121.76 1024.5 6 0'\n", sleepy);
    QSignalSpy fixes(&receiver, &GnssReceiver::fix);
    receiver.setInterval(1000);
    QTRY_COMPARE(fixes.count(), 1);
    receiver.setInterval(0);
    QTest::qWait(300);
    QVERIFY(receiver.running());
    QVERIFY(content("wake_unlock").isEmpty());
    QTRY_VERIFY(!receiver.running());
    QCOMPARE(content("wake_unlock"), QByteArray("bolide-gnss"));
    QVERIFY(content("hurried").isEmpty());

    // Wanted again before it sleeps: no need to wait for that.
    receiver.setInterval(1000);
    QTRY_COMPARE(fixes.count(), 2);
    receiver.setInterval(0);
    QTest::qWait(100);
    receiver.setInterval(1000);
    QTRY_COMPARE(fixes.count(), 3);
    QCOMPARE(content("hurried").count('x'), 1);
}

// One degree of latitude is 111195 m on the sphere used.
static double north(double metres) { return 46.0 + metres / 111195.0; }

void TestGnssReceiver::testDistanceIgnoresWanderAndJumps()
{
    WorkoutTrack track;
    track.start(12.0);
    double total = 0;
    qint64 ms = 1000000;
    for (int i = 0; i < 300; ++i)
        total += track.addFix(ms += 1000, north(i % 2 ? 3 : -1), 7.0, 5.0);
    QCOMPARE(total, 0.0);

    for (int i = 1; i <= 100; ++i)
        total += track.addFix(ms += 1000, north(i * 3), 7.0, 5.0);
    QVERIFY2(qAbs(total - 300) < 8, qPrintable(QString::number(total)));

    const double before = total;
    total += track.addFix(ms += 1000, north(900), 7.0, 5.0);
    total += track.addFix(ms += 1000, north(306), 7.0, 80.0);
    QCOMPARE(total, before);
    total += track.addFix(ms += 1000, north(309), 7.0, 5.0);
    QVERIFY2(qAbs(total - 309) < 8, qPrintable(QString::number(total)));
}

void TestGnssReceiver::testInterruptedTrackDoesNotCount()
{
    WorkoutTrack track;
    track.start(12.0);
    track.addFix(1000000, north(0), 7.0, 5.0);
    track.interrupt();
    QCOMPARE(track.addFix(1100000, north(500), 7.0, 5.0), 0.0);
    QVERIFY(track.addFix(1110000, north(520), 7.0, 5.0) > 19);

    WorkoutTrack restarted;
    restarted.start(12.0);
    restarted.resumeFrom(1110000, north(520), 7.0);
    QVERIFY(restarted.addFix(1130000, north(560), 7.0, 5.0) > 39);
}

void TestGnssReceiver::testPaceFollowsTheLastHalfMinute()
{
    WorkoutTrack track;
    track.start(12.0);
    qint64 ms = 1000000;
    double metres = 0;
    for (int i = 0; i < 60; ++i)
        track.addFix(ms += 1000, north(metres += 3), 7.0, 5.0);
    QVERIFY2(qAbs(track.paceSecondsPerKm() - 333) < 30,
             qPrintable(QString::number(track.paceSecondsPerKm())));
    for (int i = 0; i < 40; ++i)
        track.addFix(ms += 1000, north(metres), 7.0, 5.0);
    QCOMPARE(track.paceSecondsPerKm(), 0.0);
    QCOMPARE(track.speedMps(), 0.0);
}

void TestGnssReceiver::testClimbNeedsARealRise()
{
    WorkoutTrack track;
    track.start(12.0);
    double climbed = 0;
    for (int i = 0; i < 200; ++i)
        climbed += track.addGpsAltitude(500 + (i % 2 ? 6 : -6));
    QCOMPARE(climbed, 0.0);

    // Pressure takes over from the noisier GPS altitude: about 100 m up,
    // 100 m down.
    for (int i = 0; i <= 100; ++i)
        climbed += track.addPressure(95000 - i * 11.2);
    for (int i = 0; i <= 100; ++i) {
        climbed += track.addPressure(95000 - (100 - i) * 11.2);
        climbed += track.addGpsAltitude(2000);
    }
    QVERIFY2(qAbs(climbed - 100) < 6, qPrintable(QString::number(climbed)));
}

void TestGnssReceiver::testHeightsCoverTheWholeWorkout()
{
    WorkoutTrack track;
    track.start(12.0);
    track.addGpsAltitude(0);
    track.recordHeight(1000);
    QVERIFY(track.heights().isEmpty());

    // Two hours, 1 m up per second.
    for (int second = 0; second <= 7200; ++second) {
        track.addGpsAltitude(500 + second);
        track.recordHeight(1000000 + second * 1000LL);
    }
    const QVector<double> heights = track.heights();
    QVERIFY2(heights.size() > 60 && heights.size() <= 120,
             qPrintable(QString::number(heights.size())));
    QCOMPARE(heights.first(), 500.0);
    QVERIFY(heights.last() > 7500);
    QVERIFY(qAbs(heights.at(heights.size() / 2) - 4100) < 200);

    // Pressure heights have another zero, so the two are never mixed.
    track.addPressure(95000);
    track.recordHeight(9000000);
    QCOMPARE(track.heights().size(), 1);
    QVERIFY(track.heights().first() < 600);
}

QTEST_GUILESS_MAIN(TestGnssReceiver)
#include "tst_gnss.moc"
