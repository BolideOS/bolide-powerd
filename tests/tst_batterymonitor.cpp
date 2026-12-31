#include <QtTest/QtTest>
#include <QTemporaryDir>
#include <QFile>
#include <QDir>
#include <QDateTime>
#include <QDataStream>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include "batterymonitor.h"
#include "common.h"

class TestBatteryMonitor : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase();
    void cleanupTestCase();
    void init();
    void cleanup();

    void testInitialization();
    void testRingBufferAddEntries();
    void testRingBufferHistoryRetrieval();
    void testRingBufferTrimOldEntries();
    void testPredictionLinearDrain();
    void testPredictionCharging();
    void testPredictionInsufficientData();
    void testPredictionConfidenceLevels();
    void testChangeBasedRecording();
    void testHeartbeatRecording();
    void testHeartbeatSchedulesOnlyOnDemand();
    void testHistoryPersistence();
    void testHistoryPersistenceRoundTrip();
    void testMissingBatterySysfs();
    void testSysfsReading();
    void testHistoryDaysConfiguration();
    void testAdaptivePollInterval();
    void testWorkoutPollSwitch();
    void testDetachedScreenOffStopsBatteryPolling();
    void testPredictionNoVectorCopy();
    void testBelugaRevisionCapacityMapping();
    void testChargerConnectionIsIndependentOfCharging();
    void testBoundaryPersistenceWithoutLevelDrop();
    void testChargeLimitPausesAndResumesWithHysteresis();
    void testStaleChargerSuspendIsReleased();
    void testLegacyHistoryVersionOneStillLoads();

    // Battery health tests
    void testHealthReadFromSysfs();
    void testHealthUnavailableWithoutSysfs();
    void testHealthEmaSmoothing();
    void testHealthPersistence();
    void testHealthConfidenceLevels();
    void testHealthInfoJson();

    // Coulomb counting fallback tests
    void testCoulombFallbackActivatesWhenChargeFullMissing();
    void testCoulombAccumulationDuringDischarge();
    void testCoulombEstimateProduced();
    void testCoulombResetOnCharging();
    void testCoulombIgnoredWhenChargeFullAvailable();
    void testCoulombSanityCheckRejectsOutliers();
    void testCoulombPersistence();
    void testCoulombSkipsLargeGaps();

private:
    void createMockSysfs(const QString &path, int capacity, const QString &status);
    void createMockHealthSysfs(const QString &path, int capacity, const QString &status,
                               int chargeFullUah, int chargeFullDesignUah,
                               int voltageUv, int currentUa, int tempDeci, int cycles);
    QTemporaryDir *m_tempDir;
    QString m_configDir;
    QString m_mockSysfsDir;
};

void TestBatteryMonitor::initTestCase()
{
    m_tempDir = new QTemporaryDir();
    QVERIFY(m_tempDir->isValid());
}

void TestBatteryMonitor::cleanupTestCase()
{
    delete m_tempDir;
}

void TestBatteryMonitor::init()
{
    m_configDir = m_tempDir->path() + "/config";
    m_mockSysfsDir = m_tempDir->path() + "/sysfs";
    QDir().mkpath(m_configDir);
    QDir().mkpath(m_mockSysfsDir);
}

void TestBatteryMonitor::cleanup()
{
    QDir configDir(m_configDir);
    configDir.removeRecursively();
    QDir sysfsDir(m_mockSysfsDir);
    sysfsDir.removeRecursively();
}

void TestBatteryMonitor::testBelugaRevisionCapacityMapping()
{
    QCOMPARE(BatteryMonitor::designCapacityForBelugaRevision(QStringLiteral("3")), 435000);
    QCOMPARE(BatteryMonitor::designCapacityForBelugaRevision(QStringLiteral("4")), 435000);
    QCOMPARE(BatteryMonitor::designCapacityForBelugaRevision(QStringLiteral("5")), 435000);
    QCOMPARE(BatteryMonitor::designCapacityForBelugaRevision(QStringLiteral("A")), 300000);
    QCOMPARE(BatteryMonitor::designCapacityForBelugaRevision(QStringLiteral("b")), 300000);
    QCOMPARE(BatteryMonitor::designCapacityForBelugaRevision(QStringLiteral("unknown")), 0);

    QByteArray rawRevision;
    QDataStream stream(&rawRevision, QIODevice::WriteOnly);
    stream.setByteOrder(QDataStream::BigEndian);
    stream << quint32(10);
    QCOMPARE(BatteryMonitor::normalizeHardwareRevision(rawRevision),
             QStringLiteral("A"));
    QCOMPARE(BatteryMonitor::normalizeHardwareRevisionName(QStringLiteral("10")),
             QStringLiteral("A"));
    QCOMPARE(BatteryMonitor::normalizeHardwareRevisionName(QStringLiteral("0x0b")),
             QStringLiteral("B"));

    BatteryMonitor monitor(m_configDir);
    monitor.m_hostname = QStringLiteral("beluga");
    monitor.m_hardwareRevision = QStringLiteral("3");
    QCOMPARE(monitor.knownDesignCapacityUah(), 435000);
    monitor.m_hardwareRevision = QStringLiteral("B");
    QCOMPARE(monitor.knownDesignCapacityUah(), 300000);
    monitor.m_hardwareRevision = QStringLiteral("unknown");
    QCOMPARE(monitor.knownDesignCapacityUah(), 0);

    const QString batteryPath = m_mockSysfsDir + QStringLiteral("/beluga-a");
    createMockHealthSysfs(batteryPath, 100, QStringLiteral("Charging"),
                          307000, 307000, 3900000, 0, 270, 0);
    monitor.m_hostname = QStringLiteral("beluga");
    monitor.m_hardwareRevision = QStringLiteral("A");
    monitor.m_powerSupplyPath = batteryPath;
    monitor.m_healthSourcePaths = QStringList() << batteryPath;
    monitor.readBatteryHealth();
    QCOMPARE(monitor.designCapacityMah(), 300);
    QCOMPARE(monitor.learnedCapacityMah(), 307);
    QCOMPARE(monitor.capacitySource(),
             QStringLiteral("beluga_hardware_revision"));
    QVERIFY(monitor.healthInfo()
                .value(QStringLiteral("charge_full_available")).toBool());

    monitor.m_hardwareRevision.clear();
    monitor.readBatteryHealth();
    QCOMPARE(monitor.designCapacityMah(), -1);
    QCOMPARE(monitor.learnedCapacityMah(), 307);
    QCOMPARE(monitor.capacitySource(),
             QStringLiteral("fuel_gauge_echo_unverified"));
    QCOMPARE(monitor.healthConfidence(), QStringLiteral("low"));
    QCOMPARE(monitor.healthPercent(), -1);

    QFile legacyHealth(m_configDir + QStringLiteral("/battery_health.json"));
    QVERIFY(legacyHealth.open(QIODevice::WriteOnly | QIODevice::Text));
    legacyHealth.write(QJsonDocument(QJsonObject{
        {QStringLiteral("design_uah"), 430000}
    }).toJson(QJsonDocument::Compact));
    legacyHealth.close();
    monitor.m_designCapacityUah = 0;
    monitor.m_capacitySource.clear();
    monitor.m_hardwareRevision.clear();
    monitor.loadHealthData();
    QCOMPARE(monitor.m_designCapacityUah, 0);
}

void TestBatteryMonitor::createMockSysfs(const QString &path, int capacity, const QString &status)
{
    QDir().mkpath(path);
    
    QFile typeFile(path + "/type");
    QVERIFY(typeFile.open(QIODevice::WriteOnly | QIODevice::Text));
    typeFile.write("Battery\n");
    typeFile.close();

    QFile capacityFile(path + "/capacity");
    QVERIFY(capacityFile.open(QIODevice::WriteOnly | QIODevice::Text));
    capacityFile.write(QByteArray::number(capacity) + "\n");
    capacityFile.close();

    QFile statusFile(path + "/status");
    QVERIFY(statusFile.open(QIODevice::WriteOnly | QIODevice::Text));
    statusFile.write(status.toLatin1() + "\n");
    statusFile.close();
}

void TestBatteryMonitor::createMockHealthSysfs(const QString &path, int capacity,
    const QString &status, int chargeFullUah, int chargeFullDesignUah,
    int voltageUv, int currentUa, int tempDeci, int cycles)
{
    createMockSysfs(path, capacity, status);

    auto writeFile = [&](const char *name, int value) {
        QFile f(path + "/" + name);
        if (f.open(QIODevice::WriteOnly | QIODevice::Text))
            f.write(QByteArray::number(value) + "\n");
    };

    writeFile("charge_full", chargeFullUah);
    writeFile("charge_full_design", chargeFullDesignUah);
    writeFile("voltage_now", voltageUv);
    writeFile("current_now", currentUa);
    writeFile("temp", tempDeci);
    writeFile("cycle_count", cycles);
}

void TestBatteryMonitor::testInitialization()
{
    BatteryMonitor monitor(m_configDir);
    
    QCOMPARE(monitor.level(), 100);
    QCOMPARE(monitor.charging(), false);
    QCOMPARE(monitor.historyDays(), DEFAULT_BATTERY_HISTORY_DAYS);
}

void TestBatteryMonitor::testRingBufferAddEntries()
{
    BatteryMonitor monitor(m_configDir);
    monitor.setActiveProfile("test_profile");

    qint64 baseTime = QDateTime::currentSecsSinceEpoch();
    
    for (int i = 0; i < 10; ++i) {
        BatteryMonitor::BatteryEntry entry(baseTime + i * 300, 90 - i, false, "test_profile", false, false);
        monitor.m_history.append(entry);
    }

    QCOMPARE(monitor.m_history.size(), 10);
    QCOMPARE(monitor.m_history.first().level, 90);
    QCOMPARE(monitor.m_history.last().level, 81);
}

void TestBatteryMonitor::testRingBufferHistoryRetrieval()
{
    BatteryMonitor monitor(m_configDir);
    
    qint64 now = QDateTime::currentSecsSinceEpoch();
    qint64 fiveHoursAgo = now - (5 * 3600);
    qint64 twoHoursAgo = now - (2 * 3600);
    qint64 oneHourAgo = now - (1 * 3600);

    BatteryMonitor::BatteryEntry oldEntry(fiveHoursAgo, 95, false, "profile1", false, false);
    BatteryMonitor::BatteryEntry medEntry(twoHoursAgo, 85, false, "profile1", false, false);
    BatteryMonitor::BatteryEntry recentEntry(oneHourAgo, 75, false, "profile1", false, false);

    monitor.m_history.append(oldEntry);
    monitor.m_history.append(medEntry);
    monitor.m_history.append(recentEntry);

    QVector<BatteryMonitor::BatteryEntry> last3Hours = monitor.history(3);
    QCOMPARE(last3Hours.size(), 2);
    QCOMPARE(last3Hours[0].level, 85);
    QCOMPARE(last3Hours[1].level, 75);

    QVector<BatteryMonitor::BatteryEntry> last10Hours = monitor.history(10);
    QCOMPARE(last10Hours.size(), 3);
}

void TestBatteryMonitor::testRingBufferTrimOldEntries()
{
    BatteryMonitor monitor(m_configDir);
    monitor.setHistoryDays(7);

    qint64 now = QDateTime::currentSecsSinceEpoch();
    qint64 tenDaysAgo = now - (10 * 86400);
    qint64 fiveDaysAgo = now - (5 * 86400);
    qint64 oneDayAgo = now - (1 * 86400);

    BatteryMonitor::BatteryEntry oldEntry(tenDaysAgo, 100, false, "profile1", false, false);
    BatteryMonitor::BatteryEntry medEntry(fiveDaysAgo, 80, false, "profile1", false, false);
    BatteryMonitor::BatteryEntry recentEntry(oneDayAgo, 60, false, "profile1", false, false);

    monitor.m_history.append(oldEntry);
    monitor.m_history.append(medEntry);
    monitor.m_history.append(recentEntry);

    QCOMPARE(monitor.m_history.size(), 3);

    monitor.trimHistory();

    QCOMPARE(monitor.m_history.size(), 2);
    QCOMPARE(monitor.m_history.first().level, 80);
    QCOMPARE(monitor.m_history.last().level, 60);
}

void TestBatteryMonitor::testPredictionLinearDrain()
{
    BatteryMonitor monitor(m_configDir);
    monitor.m_level = 50;
    monitor.m_charging = false;

    qint64 now = QDateTime::currentSecsSinceEpoch();
    
    BatteryMonitor::BatteryEntry entry1(now - 7200, 70, false, "profile1", false, false);
    BatteryMonitor::BatteryEntry entry2(now - 3600, 60, false, "profile1", false, false);
    BatteryMonitor::BatteryEntry entry3(now, 50, false, "profile1", false, false);

    monitor.m_history.append(entry1);
    monitor.m_history.append(entry2);
    monitor.m_history.append(entry3);

    QJsonObject prediction = monitor.prediction();

    QVERIFY(prediction.contains("hours_remaining"));
    QVERIFY(prediction.contains("drain_rate_per_hour"));
    QVERIFY(prediction.contains("confidence"));

    double drainRate = prediction["drain_rate_per_hour"].toDouble();
    QVERIFY(drainRate > 9.0 && drainRate < 11.0);

    double hoursRemaining = prediction["hours_remaining"].toDouble();
    QVERIFY(hoursRemaining > 4.0 && hoursRemaining < 6.0);

    QString confidence = prediction["confidence"].toString();
    QCOMPARE(confidence, QString("medium"));
}

void TestBatteryMonitor::testPredictionCharging()
{
    BatteryMonitor monitor(m_configDir);
    monitor.m_level = 60;
    monitor.m_charging = true;

    qint64 now = QDateTime::currentSecsSinceEpoch();
    
    BatteryMonitor::BatteryEntry entry1(now - 7200, 40, true, "profile1", false, false);
    BatteryMonitor::BatteryEntry entry2(now - 3600, 50, true, "profile1", false, false);
    BatteryMonitor::BatteryEntry entry3(now, 60, true, "profile1", false, false);

    monitor.m_history.append(entry1);
    monitor.m_history.append(entry2);
    monitor.m_history.append(entry3);

    QJsonObject prediction = monitor.prediction();

    QVERIFY(prediction.contains("charging"));
    QCOMPARE(prediction["charging"].toBool(), true);
    QVERIFY(prediction.contains("hours_to_full"));

    double hoursToFull = prediction["hours_to_full"].toDouble();
    QVERIFY(hoursToFull > 3.0 && hoursToFull < 5.0);

    // Charging ends at the limit: 20 percent to go instead of 40.
    monitor.m_chargeLimitEnabled = true;
    monitor.m_chargeLimitPercent = 80;
    QCOMPARE(monitor.prediction()["hours_to_full"].toDouble(), hoursToFull / 2);
}

void TestBatteryMonitor::testPredictionInsufficientData()
{
    BatteryMonitor monitor(m_configDir);
    monitor.m_level = 50;
    monitor.m_charging = false;

    QJsonObject prediction = monitor.prediction();

    QVERIFY(prediction.contains("hours_remaining"));
    QCOMPARE(prediction["hours_remaining"].toInt(), -1);
    QVERIFY(prediction.contains("confidence"));
    QCOMPARE(prediction["confidence"].toString(), QString("low"));
}

void TestBatteryMonitor::testPredictionConfidenceLevels()
{
    BatteryMonitor monitor(m_configDir);
    monitor.m_level = 50;
    monitor.m_charging = false;

    qint64 now = QDateTime::currentSecsSinceEpoch();

    monitor.m_history.clear();
    BatteryMonitor::BatteryEntry entry1(now - 1800, 52, false, "profile1", false, false);
    BatteryMonitor::BatteryEntry entry2(now, 50, false, "profile1", false, false);
    monitor.m_history.append(entry1);
    monitor.m_history.append(entry2);

    QJsonObject predictionLow = monitor.prediction();
    QCOMPARE(predictionLow["confidence"].toString(), QString("low"));

    monitor.m_history.clear();
    BatteryMonitor::BatteryEntry entry3(now - 7200, 58, false, "profile1", false, false);
    BatteryMonitor::BatteryEntry entry4(now - 3600, 54, false, "profile1", false, false);
    BatteryMonitor::BatteryEntry entry5(now, 50, false, "profile1", false, false);
    monitor.m_history.append(entry3);
    monitor.m_history.append(entry4);
    monitor.m_history.append(entry5);

    QJsonObject predictionMed = monitor.prediction();
    QCOMPARE(predictionMed["confidence"].toString(), QString("medium"));

    // Note: prediction() uses a 2-hour window, so max confidence from
    // 2 hours of data is "medium" (1-4h range). "high" requires >4h which
    // exceeds the prediction window. Verify we get the expected "medium" here.
    monitor.m_history.clear();
    for (int i = 0; i <= 5; ++i) {
        BatteryMonitor::BatteryEntry entry(now - (5 - i) * 3600, 70 - i * 4, false, "profile1", false, false);
        monitor.m_history.append(entry);
    }

    QJsonObject predictionHigh = monitor.prediction();
    // Only ~2 hours of data are within the prediction window
    QCOMPARE(predictionHigh["confidence"].toString(), QString("medium"));
}

void TestBatteryMonitor::testChangeBasedRecording()
{
    BatteryMonitor monitor(m_configDir);
    monitor.setActiveProfile("test_profile");

    monitor.m_level = 80;
    monitor.m_lastRecordedLevel = 80;
    monitor.m_history.clear();

    monitor.m_level = 81;
    monitor.recordEntry();
    QCOMPARE(monitor.m_history.size(), 1);

    monitor.m_lastRecordedLevel = 81;
    monitor.m_level = 79;
    monitor.recordEntry();
    QCOMPARE(monitor.m_history.size(), 2);

    monitor.m_lastRecordedLevel = 79;
    monitor.m_level = 80;
    monitor.recordEntry();
    QCOMPARE(monitor.m_history.size(), 3);
}

void TestBatteryMonitor::testHeartbeatRecording()
{
    BatteryMonitor monitor(m_configDir);
    monitor.setActiveProfile("test_profile");

    int initialSize = monitor.m_history.size();

    monitor.heartbeat();

    QCOMPARE(monitor.m_history.size(), initialSize + 1);
    QCOMPARE(monitor.m_history.last().level, monitor.level());
    QCOMPARE(monitor.m_history.last().charging, monitor.charging());
    QCOMPARE(monitor.m_history.last().activeProfile, QString("test_profile"));
}

void TestBatteryMonitor::testHeartbeatSchedulesOnlyOnDemand()
{
    const QString usb = m_mockSysfsDir + QStringLiteral("/usb");
    const QString battery = m_mockSysfsDir + QStringLiteral("/battery");
    QVERIFY(QDir().mkpath(usb));
    auto writeUsb = [&usb](const QString &name, const QByteArray &value) {
        QFile file(usb + QLatin1Char('/') + name);
        return file.open(QIODevice::WriteOnly) && file.write(value) == value.size();
    };
    QVERIFY(writeUsb(QStringLiteral("type"), "USB\n"));
    QVERIFY(writeUsb(QStringLiteral("online"), "1\n"));
    createMockSysfs(battery, 85, QStringLiteral("Not charging"));

    BatteryMonitor monitor(m_configDir, m_mockSysfsDir);
    monitor.start();
    monitor.onDisplayStateChanged(QStringLiteral("off"));
    QVERIFY(monitor.m_heartbeatTimer->isActive());
    QVERIFY(monitor.m_pollTimer->isActive());

    QVERIFY(writeUsb(QStringLiteral("online"), "0\n"));
    createMockSysfs(battery, 85, QStringLiteral("Discharging"));
    monitor.pollBattery();
    QVERIFY(!monitor.m_heartbeatTimer->isActive());
    QVERIFY(!monitor.m_pollTimer->isActive());
    QVERIFY(monitor.m_usbUnplugTimer->isActive());
    QVERIFY(!monitor.m_history.last().chargerConnected);

    monitor.setWorkoutActive(true);
    QVERIFY(monitor.m_heartbeatTimer->isActive());
    monitor.setWorkoutActive(false);
    QVERIFY(!monitor.m_heartbeatTimer->isActive());
    monitor.onDisplayStateChanged(QStringLiteral("on"));
    QVERIFY(monitor.m_heartbeatTimer->isActive());
    monitor.onDisplayStateChanged(QStringLiteral("off"));
    QVERIFY(!monitor.m_heartbeatTimer->isActive());

    QVERIFY(writeUsb(QStringLiteral("online"), "1\n"));
    createMockSysfs(battery, 85, QStringLiteral("Not charging"));
    monitor.pollBattery();
    QVERIFY(monitor.m_heartbeatTimer->isActive());
    QVERIFY(monitor.m_pollTimer->isActive());
    QVERIFY(!monitor.m_usbUnplugTimer->isActive());
    QVERIFY(monitor.m_history.last().chargerConnected);
    QVERIFY(!monitor.m_history.last().charging);

    monitor.stop();
    monitor.setWorkoutActive(true);
    QVERIFY(!monitor.m_heartbeatTimer->isActive());
}

void TestBatteryMonitor::testHistoryPersistence()
{
    QString historyPath = m_configDir + "/" + QString::fromLatin1(POWERD_BATTERY_FILE);

    {
        BatteryMonitor monitor(m_configDir);
        monitor.setActiveProfile("profile_alpha");
        
        qint64 now = QDateTime::currentSecsSinceEpoch();
        BatteryMonitor::BatteryEntry entry1(now - 3600, 90, false, "profile_alpha", false, false);
        BatteryMonitor::BatteryEntry entry2(now - 1800, 85, false, "profile_beta", false, true);
        BatteryMonitor::BatteryEntry entry3(now, 80, true, "profile_gamma", true, false);

        monitor.m_history.append(entry1);
        monitor.m_history.append(entry2);
        monitor.m_history.append(entry3);

        monitor.saveHistory();
    }

    QVERIFY(QFile::exists(historyPath));

    {
        BatteryMonitor monitor(m_configDir);
        monitor.loadHistory();

        QCOMPARE(monitor.m_history.size(), 3);
        QCOMPARE(monitor.m_history[0].level, 90);
        QCOMPARE(monitor.m_history[0].charging, false);
        QCOMPARE(monitor.m_history[0].activeProfile, QString("profile_alpha"));
        QCOMPARE(monitor.m_history[0].workoutActive, false);

        QCOMPARE(monitor.m_history[1].level, 85);
        QCOMPARE(monitor.m_history[1].charging, false);
        QCOMPARE(monitor.m_history[1].activeProfile, QString("profile_beta"));
        QCOMPARE(monitor.m_history[1].workoutActive, true);

        QCOMPARE(monitor.m_history[2].level, 80);
        QCOMPARE(monitor.m_history[2].charging, true);
        QCOMPARE(monitor.m_history[2].activeProfile, QString("profile_gamma"));
        QCOMPARE(monitor.m_history[2].screenOn, true);
    }
}

void TestBatteryMonitor::testHistoryPersistenceRoundTrip()
{
    BatteryMonitor monitor(m_configDir);
    
    qint64 now = QDateTime::currentSecsSinceEpoch();
    
    for (int i = 0; i < 100; ++i) {
        BatteryMonitor::BatteryEntry entry(
            now - (100 - i) * 600,
            100 - i,
            i % 3 == 0,
            QString("profile_%1").arg(i % 5),
            i % 2 == 0,
            i % 7 == 0
        );
        monitor.m_history.append(entry);
    }

    monitor.saveHistory();

    BatteryMonitor monitor2(m_configDir);
    monitor2.loadHistory();

    QCOMPARE(monitor2.m_history.size(), 100);
    
    for (int i = 0; i < 100; ++i) {
        QCOMPARE(monitor2.m_history[i].timestamp, monitor.m_history[i].timestamp);
        QCOMPARE(monitor2.m_history[i].level, monitor.m_history[i].level);
        QCOMPARE(monitor2.m_history[i].charging, monitor.m_history[i].charging);
        QCOMPARE(monitor2.m_history[i].activeProfile, monitor.m_history[i].activeProfile);
        QCOMPARE(monitor2.m_history[i].screenOn, monitor.m_history[i].screenOn);
        QCOMPARE(monitor2.m_history[i].workoutActive, monitor.m_history[i].workoutActive);
    }
}

void TestBatteryMonitor::testMissingBatterySysfs()
{
    BatteryMonitor monitor(m_configDir);

    QCOMPARE(monitor.level(), 100);
    QCOMPARE(monitor.charging(), false);

    monitor.readBatteryLevel();

    QCOMPARE(monitor.level(), 100);
    QCOMPARE(monitor.charging(), false);
}

void TestBatteryMonitor::testSysfsReading()
{
    QString mockBatteryPath = m_mockSysfsDir + "/battery";
    createMockSysfs(mockBatteryPath, 73, "Discharging");

    BatteryMonitor monitor(m_configDir);
    monitor.m_powerSupplyPath = mockBatteryPath;

    monitor.readBatteryLevel();

    QCOMPARE(monitor.level(), 73);
    QCOMPARE(monitor.charging(), false);

    createMockSysfs(mockBatteryPath, 85, "Charging");
    monitor.readBatteryLevel();

    QCOMPARE(monitor.level(), 85);
    QCOMPARE(monitor.charging(), true);

    createMockSysfs(mockBatteryPath, 100, "Full");
    monitor.readBatteryLevel();

    QCOMPARE(monitor.level(), 100);
    QCOMPARE(monitor.charging(), true);

    createMockSysfs(mockBatteryPath, 42, "Not charging");
    monitor.readBatteryLevel();

    QCOMPARE(monitor.level(), 42);
    QCOMPARE(monitor.charging(), false);
}

void TestBatteryMonitor::testChargerConnectionIsIndependentOfCharging()
{
    const QString batteryPath =
        m_mockSysfsDir + QStringLiteral("/battery");
    createMockSysfs(
        batteryPath, 100, QStringLiteral("Not charging"));
    const QString pcPort =
        m_mockSysfsDir + QStringLiteral("/pc_port");
    const QString usb =
        m_mockSysfsDir + QStringLiteral("/usb");
    QDir().mkpath(pcPort);
    QDir().mkpath(usb);
    auto writeText = [](const QString &path,
                        const QString &value) {
        QFile file(path);
        QVERIFY(file.open(
            QIODevice::WriteOnly | QIODevice::Text |
            QIODevice::Truncate));
        file.write(value.toUtf8());
    };
    writeText(pcPort + QStringLiteral("/type"),
              QStringLiteral("Unknown\n"));
    writeText(pcPort + QStringLiteral("/online"),
              QStringLiteral("1\n"));
    writeText(usb + QStringLiteral("/type"),
              QStringLiteral("USB\n"));
    writeText(usb + QStringLiteral("/online"),
              QStringLiteral("0\n"));

    BatteryMonitor monitor(m_configDir, m_mockSysfsDir);
    QVERIFY(!monitor.chargerConnected());
    monitor.readBatteryLevel();
    QVERIFY(!monitor.charging());
    QVERIFY(monitor.chargerConnected());
    monitor.m_chargingSuspended = true;
    monitor.onUsbUnplugTimeout();
    QVERIFY(!monitor.m_usbWakeupDisabled);
    QVERIFY(monitor.chargerConnected());

    createMockSysfs(
        batteryPath, 100, QStringLiteral("Full"));
    monitor.readBatteryLevel();
    QVERIFY(monitor.charging());
    QVERIFY(monitor.chargerConnected());

    writeText(pcPort + QStringLiteral("/online"),
              QStringLiteral("0\n"));
    createMockSysfs(
        batteryPath, 95, QStringLiteral("Discharging"));
    QSignalSpy connectedChanged(
        &monitor, &BatteryMonitor::chargerConnectedChanged);
    monitor.pollBattery();
    QVERIFY(!monitor.charging());
    QVERIFY(!monitor.chargerConnected());
    QCOMPARE(connectedChanged.count(), 1);
    QVERIFY(!connectedChanged.first().first().toBool());
}

void TestBatteryMonitor::testChargeLimitPausesAndResumesWithHysteresis()
{
    const QString batteryPath =
        m_mockSysfsDir + QStringLiteral("/battery");
    createMockSysfs(batteryPath, 80, QStringLiteral("Charging"));
    const QString suspendPath =
        batteryPath + QStringLiteral("/input_suspend");
    auto writeSuspend = [&](const char *value) {
        QFile file(suspendPath);
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        file.write(value);
    };
    auto readSuspend = [&]() {
        QFile file(suspendPath);
        return file.open(QIODevice::ReadOnly)
            ? file.readAll().trimmed() : QByteArray("?");
    };
    writeSuspend("0");

    BatteryMonitor monitor(m_configDir, m_mockSysfsDir);
    monitor.setChargeLimitPercent(85);
    monitor.setChargeLimitEnabled(true);
    monitor.m_chargerConnected = true;

    monitor.m_level = 84;
    monitor.enforceChargeLimit();
    QVERIFY(!monitor.chargingPaused());
    QCOMPARE(readSuspend(), QByteArray("0"));

    monitor.m_level = 85;
    monitor.enforceChargeLimit();
    QVERIFY(monitor.chargingPaused());
    QCOMPARE(readSuspend(), QByteArray("1"));

    // Inside the hysteresis band the charger stays held off.
    monitor.m_level = 84;
    monitor.enforceChargeLimit();
    QVERIFY(monitor.chargingPaused());

    monitor.m_level = 83;
    monitor.enforceChargeLimit();
    QVERIFY(!monitor.chargingPaused());
    QCOMPARE(readSuspend(), QByteArray("0"));
    // The top-up that follows is still "full" for the user.
    QVERIFY(monitor.heldAtChargeLimit());
    monitor.m_level = 80;
    monitor.enforceChargeLimit();
    QVERIFY(!monitor.heldAtChargeLimit());

    // Choosing 100 % (limit off) always releases the charger.
    monitor.m_level = 90;
    monitor.enforceChargeLimit();
    QVERIFY(monitor.chargingPaused());
    monitor.setChargeLimitEnabled(false);
    QVERIFY(!monitor.chargingPaused());
    QCOMPARE(readSuspend(), QByteArray("0"));
}

void TestBatteryMonitor::testStaleChargerSuspendIsReleased()
{
    const QString batteryPath =
        m_mockSysfsDir + QStringLiteral("/battery");
    createMockSysfs(batteryPath, 70, QStringLiteral("Not charging"));
    const QString suspendPath =
        batteryPath + QStringLiteral("/input_suspend");
    QFile file(suspendPath);
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    file.write("1");
    file.close();

    // No limit configured: a suspend left by a crashed run is cleared.
    {
        BatteryMonitor monitor(m_configDir, m_mockSysfsDir);
        monitor.start();
        QVERIFY(!monitor.chargingPaused());
        monitor.stop();
    }
    QVERIFY(file.open(QIODevice::ReadOnly));
    QCOMPARE(file.readAll().trimmed(), QByteArray("0"));
    file.close();

    // Limit configured: powerd adopts it so the hysteresis can release it.
    createMockSysfs(batteryPath, 89, QStringLiteral("Not charging"));
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    file.write("1");
    file.close();
    BatteryMonitor limited(m_configDir, m_mockSysfsDir);
    limited.setChargeLimitPercent(90);
    limited.setChargeLimitEnabled(true);
    limited.start();
    QVERIFY(limited.chargingPaused());
    limited.m_chargerConnected = true;
    limited.m_level = 70;
    limited.enforceChargeLimit();
    QVERIFY(!limited.chargingPaused());
    QVERIFY(file.open(QIODevice::ReadOnly));
    QCOMPARE(file.readAll().trimmed(), QByteArray("0"));
    file.close();
    limited.stop();
}

void TestBatteryMonitor::testBoundaryPersistenceWithoutLevelDrop()
{
    const QString batteryPath = m_mockSysfsDir + QStringLiteral("/battery");
    const QString usbPath = m_mockSysfsDir + QStringLiteral("/usb");
    createMockSysfs(batteryPath, 100, QStringLiteral("Charging"));
    QDir().mkpath(usbPath);

    QFile usbType(usbPath + QStringLiteral("/type"));
    QVERIFY(usbType.open(
        QIODevice::WriteOnly | QIODevice::Text | QIODevice::Truncate));
    usbType.write("USB\n");
    usbType.close();
    const QString usbOnlinePath = usbPath + QStringLiteral("/online");
    QFile usbOnline(usbOnlinePath);
    QVERIFY(usbOnline.open(
        QIODevice::WriteOnly | QIODevice::Text | QIODevice::Truncate));
    usbOnline.write("1\n");
    usbOnline.close();

    BatteryMonitor monitor(m_configDir, m_mockSysfsDir);
    monitor.m_level = 100;
    monitor.m_charging = true;
    monitor.m_chargerConnected = true;
    monitor.m_lastRecordedLevel = 100;
    monitor.m_history.clear();

    QVERIFY(usbOnline.open(
        QIODevice::WriteOnly | QIODevice::Text | QIODevice::Truncate));
    usbOnline.write("0\n");
    usbOnline.close();
    createMockSysfs(batteryPath, 100, QStringLiteral("Discharging"));
    monitor.pollBattery();

    QCOMPARE(monitor.m_history.size(), 1);
    QCOMPARE(monitor.m_history[0].level, 100);
    QCOMPARE(monitor.m_history[0].charging, false);
    QCOMPARE(monitor.m_history[0].chargerConnected, false);
    QVERIFY(QFile::exists(
        m_configDir + QStringLiteral("/") +
        QString::fromLatin1(POWERD_BATTERY_FILE)));

    monitor.onDisplayStateChanged(QStringLiteral("off"));
    monitor.onDisplayStateChanged(QStringLiteral("on"));
    QCOMPARE(monitor.m_history.size(), 2);
    QCOMPARE(monitor.m_history[1].level, 100);
    QCOMPARE(monitor.m_history[1].charging, false);
    QCOMPARE(monitor.m_history[1].chargerConnected, false);
    QCOMPARE(monitor.m_history[1].screenOn, true);

    QVERIFY(usbOnline.open(
        QIODevice::WriteOnly | QIODevice::Text | QIODevice::Truncate));
    usbOnline.write("1\n");
    usbOnline.close();
    createMockSysfs(batteryPath, 100, QStringLiteral("Charging"));
    monitor.pollBattery();

    QCOMPARE(monitor.m_history.size(), 3);
    QCOMPARE(monitor.m_history[2].level, 100);
    QCOMPARE(monitor.m_history[2].charging, true);
    QCOMPARE(monitor.m_history[2].chargerConnected, true);

    BatteryMonitor reloaded(m_configDir, m_mockSysfsDir);
    QCOMPARE(reloaded.m_history.size(), 3);
    QCOMPARE(reloaded.m_history[0].chargerConnected, false);
    QCOMPARE(reloaded.m_history[1].chargerConnected, false);
    QCOMPARE(reloaded.m_history[2].chargerConnected, true);
}

void TestBatteryMonitor::testLegacyHistoryVersionOneStillLoads()
{
    const QString historyPath =
        m_configDir + QStringLiteral("/") +
        QString::fromLatin1(POWERD_BATTERY_FILE);
    QFile file(historyPath);
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    QDataStream stream(&file);
    stream.setByteOrder(QDataStream::LittleEndian);
    const QByteArray profile("week");
    stream.writeRawData("BATT", 4);
    stream << quint16(1);
    stream << quint32(1);
    stream << quint32(1);
    stream << qint64(QDateTime::currentSecsSinceEpoch());
    stream << qint32(77);
    stream << quint8(1);
    stream << quint8(1);
    stream << quint8(0);
    stream << quint32(profile.size());
    stream.writeRawData(profile.constData(), profile.size());
    file.close();

    BatteryMonitor monitor(m_configDir);
    QCOMPARE(monitor.m_history.size(), 1);
    QCOMPARE(monitor.m_history[0].level, 77);
    QCOMPARE(monitor.m_history[0].charging, true);
    QCOMPARE(monitor.m_history[0].chargerConnected, true);
    QCOMPARE(monitor.m_history[0].activeProfile, QString("week"));
}

void TestBatteryMonitor::testHistoryDaysConfiguration()
{
    BatteryMonitor monitor(m_configDir);

    QCOMPARE(monitor.historyDays(), DEFAULT_BATTERY_HISTORY_DAYS);

    monitor.setHistoryDays(7);
    QCOMPARE(monitor.historyDays(), 7);

    qint64 now = QDateTime::currentSecsSinceEpoch();
    qint64 tenDaysAgo = now - (10 * 86400);
    qint64 fiveDaysAgo = now - (5 * 86400);

    BatteryMonitor::BatteryEntry oldEntry(tenDaysAgo, 100, false, "profile1", false, false);
    BatteryMonitor::BatteryEntry recentEntry(fiveDaysAgo, 80, false, "profile1", false, false);

    monitor.m_history.append(oldEntry);
    monitor.m_history.append(recentEntry);

    QCOMPARE(monitor.m_history.size(), 2);

    // Call trimHistory directly since historyDays is already 7
    monitor.trimHistory();

    QCOMPARE(monitor.m_history.size(), 1);
    QCOMPARE(monitor.m_history.first().level, 80);

    monitor.setHistoryDays(0);
    QCOMPARE(monitor.historyDays(), 7);

    monitor.setHistoryDays(-5);
    QCOMPARE(monitor.historyDays(), 7);
}

void TestBatteryMonitor::testAdaptivePollInterval()
{
    BatteryMonitor monitor(m_configDir);
    
    // Default: not in workout mode, idle poll interval
    monitor.start();
    QCOMPARE(monitor.m_pollTimer->interval(), BATTERY_POLL_IDLE_MS);
    monitor.stop();
    
    // During workout: faster poll interval
    monitor.setWorkoutActive(true);
    monitor.start();
    QCOMPARE(monitor.m_pollTimer->interval(), BATTERY_POLL_ACTIVE_MS);
    monitor.stop();
}

void TestBatteryMonitor::testWorkoutPollSwitch()
{
    BatteryMonitor monitor(m_configDir);
    monitor.start();
    
    // Initially idle
    QCOMPARE(monitor.m_pollTimer->interval(), BATTERY_POLL_IDLE_MS);
    
    // Switch to workout mode - interval should change dynamically
    monitor.setWorkoutActive(true);
    QCOMPARE(monitor.m_pollTimer->interval(), BATTERY_POLL_ACTIVE_MS);
    
    // Switch back to idle
    monitor.setWorkoutActive(false);
    QCOMPARE(monitor.m_pollTimer->interval(), BATTERY_POLL_IDLE_MS);
    
    // Redundant set should not crash
    monitor.setWorkoutActive(false);
    QCOMPARE(monitor.m_pollTimer->interval(), BATTERY_POLL_IDLE_MS);
    
    monitor.stop();
}

void TestBatteryMonitor::testDetachedScreenOffStopsBatteryPolling()
{
    const QString batteryPath =
        m_mockSysfsDir + QStringLiteral("/battery");
    const QString chargerPath =
        m_mockSysfsDir + QStringLiteral("/usb");
    createMockSysfs(batteryPath, 100, QStringLiteral("Charging"));
    QDir().mkpath(chargerPath);
    QFile type(chargerPath + QStringLiteral("/type"));
    QVERIFY(type.open(QIODevice::WriteOnly | QIODevice::Text));
    QVERIFY(type.write("USB\n") == 4);
    type.close();
    QFile online(chargerPath + QStringLiteral("/online"));
    QVERIFY(online.open(QIODevice::WriteOnly | QIODevice::Text));
    QVERIFY(online.write("1\n") == 2);
    online.close();

    BatteryMonitor monitor(m_configDir, m_mockSysfsDir);
    monitor.start();
    monitor.onDisplayStateChanged(QStringLiteral("off"));
    QVERIFY(monitor.m_pollTimer->isActive());

    QVERIFY(online.open(
        QIODevice::WriteOnly | QIODevice::Text | QIODevice::Truncate));
    QVERIFY(online.write("0\n") == 2);
    online.close();
    createMockSysfs(
        batteryPath, 99, QStringLiteral("Discharging"));
    monitor.pollBattery();
    QVERIFY(!monitor.chargerConnected());
    QVERIFY(!monitor.m_pollTimer->isActive());

    QVERIFY(online.open(
        QIODevice::WriteOnly | QIODevice::Text | QIODevice::Truncate));
    QVERIFY(online.write("1\n") == 2);
    online.close();
    createMockSysfs(
        batteryPath, 99, QStringLiteral("Charging"));
    monitor.pollBattery();
    QVERIFY(monitor.chargerConnected());
    QVERIFY(monitor.m_pollTimer->isActive());
    QCOMPARE(monitor.m_pollTimer->interval(), BATTERY_POLL_IDLE_MS);
    monitor.stop();
}

void TestBatteryMonitor::testPredictionNoVectorCopy()
{
    // Verify prediction() works correctly with the optimized direct iteration
    BatteryMonitor monitor(m_configDir);
    monitor.m_level = 50;
    monitor.m_charging = false;
    
    qint64 now = QDateTime::currentSecsSinceEpoch();
    
    // Add some old entries that should be outside the 2-hour window
    BatteryMonitor::BatteryEntry oldEntry(now - 10800, 90, false, "p", false, false);
    monitor.m_history.append(oldEntry);
    
    // Add recent entries within the 2-hour window
    BatteryMonitor::BatteryEntry e1(now - 7200, 70, false, "p", false, false);
    BatteryMonitor::BatteryEntry e2(now - 3600, 60, false, "p", false, false);
    BatteryMonitor::BatteryEntry e3(now, 50, false, "p", false, false);
    monitor.m_history.append(e1);
    monitor.m_history.append(e2);
    monitor.m_history.append(e3);
    
    QJsonObject prediction = monitor.prediction();
    
    // Should produce a valid prediction based on the 2-hour window data
    QVERIFY(prediction.contains("hours_remaining"));
    QVERIFY(prediction.contains("drain_rate_per_hour"));
    
    double drainRate = prediction["drain_rate_per_hour"].toDouble();
    QVERIFY(drainRate > 9.0 && drainRate < 11.0); // ~10%/hr
    
    double hoursRemaining = prediction["hours_remaining"].toDouble();
    QVERIFY(hoursRemaining > 4.0 && hoursRemaining < 6.0); // ~5 hours
}

void TestBatteryMonitor::testHealthReadFromSysfs()
{
    // Create mock sysfs with health data (415 mAh design, 361 mAh learned)
    QString mockBatteryPath = m_mockSysfsDir + "/battery";
    createMockHealthSysfs(mockBatteryPath, 73, "Discharging",
                          361000, 415000,   // charge_full, charge_full_design (µAh)
                          3850000, -120000, // voltage_now (µV), current_now (µA)
                          285, 142);         // temp (0.1°C = 28.5°C), cycle_count

    BatteryMonitor monitor(m_configDir);
    monitor.m_powerSupplyPath = mockBatteryPath;

    monitor.readBatteryLevel();
    monitor.readBatteryHealth();

    QCOMPARE(monitor.level(), 73);
    QCOMPARE(monitor.designCapacityMah(), 415);
    QCOMPARE(monitor.learnedCapacityMah(), 361);
    QCOMPARE(monitor.cycleCount(), 142);
    QCOMPARE(monitor.voltageNowMv(), 3850);
    QCOMPARE(monitor.currentNowMa(), -120);
    QCOMPARE(monitor.temperatureDeci(), 285);

    // Health percent should be ~87%
    int health = monitor.healthPercent();
    QVERIFY(health >= 86 && health <= 88);
}

void TestBatteryMonitor::testHealthUnavailableWithoutSysfs()
{
    BatteryMonitor monitor(m_configDir);
    // No sysfs path set

    QCOMPARE(monitor.healthPercent(), -1);
    QCOMPARE(monitor.learnedCapacityMah(), -1);
    QCOMPARE(monitor.designCapacityMah(), -1);
    QCOMPARE(monitor.cycleCount(), 0);
    QCOMPARE(monitor.healthConfidence(), QString("unavailable"));
}

void TestBatteryMonitor::testHealthEmaSmoothing()
{
    BatteryMonitor monitor(m_configDir);

    // Simulate 10 charge_full readings with some noise
    int baseCapacity = 360000; // 360 mAh in µAh
    for (int i = 0; i < 10; ++i) {
        int noise = (i % 2 == 0) ? 2000 : -2000; // ±2 mAh noise
        monitor.m_designCapacityUah = 415000;
        monitor.updateLearnedCapacity(baseCapacity + noise);
    }

    // EMA should have converged close to baseCapacity
    int learned = monitor.learnedCapacityMah();
    QVERIFY(learned >= 358 && learned <= 362);
    QCOMPARE(monitor.m_emaSampleCount, 10);

    // Confidence should be "medium" (5-19 samples)
    QCOMPARE(monitor.healthConfidence(), QString("medium"));
}

void TestBatteryMonitor::testHealthPersistence()
{
    // Write health data
    {
        BatteryMonitor monitor(m_configDir);
        monitor.m_designCapacityUah = 415000;
        monitor.updateLearnedCapacity(361000);
        monitor.updateLearnedCapacity(359000);
        monitor.updateLearnedCapacity(362000);
        monitor.saveHealthData();
    }

    // Read it back
    {
        BatteryMonitor monitor(m_configDir);
        // loadHealthData is called in constructor

        QCOMPARE(monitor.m_designCapacityUah, 415000);
        QCOMPARE(monitor.m_emaSampleCount, 3);
        QVERIFY(monitor.m_emaCapacityUah > 350000 && monitor.m_emaCapacityUah < 370000);
        QCOMPARE(monitor.m_healthTimestamps.size(), 3);
        QCOMPARE(monitor.m_healthSamples.size(), 3);

        // Verify the persisted EMA produces valid health
        int health = monitor.healthPercent();
        QVERIFY(health >= 85 && health <= 89);
    }
}

void TestBatteryMonitor::testHealthConfidenceLevels()
{
    BatteryMonitor monitor(m_configDir);
    monitor.m_designCapacityUah = 415000;

    QCOMPARE(monitor.healthConfidence(), QString("unavailable"));

    // 1 sample -> low
    monitor.updateLearnedCapacity(360000);
    QCOMPARE(monitor.healthConfidence(), QString("low"));

    // 5 samples -> medium
    for (int i = 0; i < 4; ++i)
        monitor.updateLearnedCapacity(360000);
    QCOMPARE(monitor.healthConfidence(), QString("medium"));

    // 20 samples -> high
    for (int i = 0; i < 15; ++i)
        monitor.updateLearnedCapacity(360000);
    QCOMPARE(monitor.healthConfidence(), QString("high"));
}

void TestBatteryMonitor::testHealthInfoJson()
{
    QString mockBatteryPath = m_mockSysfsDir + "/battery";
    createMockHealthSysfs(mockBatteryPath, 50, "Discharging",
                          350000, 400000, 3700000, -100000, 250, 100);

    BatteryMonitor monitor(m_configDir);
    monitor.m_powerSupplyPath = mockBatteryPath;
    monitor.readBatteryLevel();
    monitor.readBatteryHealth();

    QJsonObject info = monitor.healthInfo();
    QVERIFY(info.contains("health_percent"));
    QVERIFY(info.contains("learned_capacity_mah"));
    QVERIFY(info.contains("design_capacity_mah"));
    QVERIFY(info.contains("cycle_count"));
    QVERIFY(info.contains("voltage_mv"));
    QVERIFY(info.contains("current_ma"));
    QVERIFY(info.contains("temperature_deci"));
    QVERIFY(info.contains("confidence"));
    QVERIFY(info.contains("sample_count"));
    QVERIFY(info.contains("history"));

    QCOMPARE(info["design_capacity_mah"].toInt(), 400);
    QCOMPARE(info["learned_capacity_mah"].toInt(), 350);
    QCOMPARE(info["cycle_count"].toInt(), 100);
    QCOMPARE(info["voltage_mv"].toInt(), 3700);
    QCOMPARE(info["current_ma"].toInt(), -100);

    // Health ~87.5%
    int health = info["health_percent"].toInt();
    QVERIFY(health >= 87 && health <= 88);

    // History array should have 1 sample
    QJsonArray hist = info["history"].toArray();
    QCOMPARE(hist.size(), 1);
    QCOMPARE(hist[0].toObject()["mah"].toInt(), 350);
}

void TestBatteryMonitor::testCoulombFallbackActivatesWhenChargeFullMissing()
{
    // Create sysfs with charge_full = 0 (unavailable) but charge_full_design present
    QString mockBatteryPath = m_mockSysfsDir + "/battery";
    createMockHealthSysfs(mockBatteryPath, 80, "Discharging",
                          0, 430000,       // charge_full=0 (unavailable), design=430mAh
                          3800000, -80000,  // voltage, current
                          270, 0);          // temp, cycles

    BatteryMonitor monitor(m_configDir);
    monitor.m_powerSupplyPath = mockBatteryPath;

    monitor.readBatteryLevel();
    monitor.readBatteryHealth();

    // charge_full was 0, so m_chargeFullAvailable should be false
    QCOMPARE(monitor.m_chargeFullAvailable, false);
    QCOMPARE(monitor.m_designCapacityUah, 430000);

    // No learned capacity from hardware
    QCOMPARE(monitor.m_learnedCapacityUah, 0);
}

void TestBatteryMonitor::testCoulombAccumulationDuringDischarge()
{
    QString mockBatteryPath = m_mockSysfsDir + "/battery";
    createMockHealthSysfs(mockBatteryPath, 80, "Discharging",
                          0, 430000,
                          3800000, -80000,  // -80mA discharge
                          270, 0);

    BatteryMonitor monitor(m_configDir);
    monitor.m_powerSupplyPath = mockBatteryPath;
    monitor.m_chargeFullAvailable = false;
    monitor.m_designCapacityUah = 430000;
    monitor.m_level = 80;
    monitor.m_charging = false;

    // Simulate first accumulation call (initializes start state)
    monitor.coulombAccumulate();
    QCOMPARE(monitor.m_coulombStartSoc, 80);
    QVERIFY(monitor.m_coulombLastMs > 0);
    QCOMPARE(monitor.m_coulombAccUah, 0.0);

    // Simulate a second call 2 minutes later
    // Manually set the last timestamp back by 120 seconds
    monitor.m_coulombLastMs = QDateTime::currentMSecsSinceEpoch() - 120000;
    monitor.coulombAccumulate();

    // 80mA * (120s / 3600s) = 2.667 mAh = ~2667 µAh
    QVERIFY(monitor.m_coulombAccUah > 2000);
    QVERIFY(monitor.m_coulombAccUah < 3500);
}

void TestBatteryMonitor::testCoulombEstimateProduced()
{
    BatteryMonitor monitor(m_configDir);
    monitor.m_designCapacityUah = 430000;
    monitor.m_chargeFullAvailable = false;

    // Simulate a discharge from 90% to 50% (40% span, above 30% threshold)
    // with accumulated discharge of 172 mAh (= 172000 µAh)
    // Expected capacity: 172000 * 100 / 40 = 430000 µAh = 430 mAh
    monitor.m_coulombStartSoc = 90;
    monitor.m_coulombAccUah = 172000.0; // 172 mAh
    monitor.m_level = 50;

    monitor.coulombTryEstimate();

    // Should have produced an estimate and fed it into EMA
    QCOMPARE(monitor.m_emaSampleCount, 1);
    QCOMPARE(monitor.m_coulombEstimateCount, 1);

    // The estimate should be ~430 mAh
    int learnedMah = monitor.learnedCapacityMah();
    QVERIFY(learnedMah >= 425 && learnedMah <= 435);

    // Health should be ~100%
    int health = monitor.healthPercent();
    QVERIFY(health >= 98 && health <= 102);

    // Accumulator should have been reset for next window
    QCOMPARE(monitor.m_coulombStartSoc, 50);
    QCOMPARE(monitor.m_coulombAccUah, 0.0);
}

void TestBatteryMonitor::testCoulombResetOnCharging()
{
    BatteryMonitor monitor(m_configDir);
    monitor.m_chargeFullAvailable = false;
    monitor.m_coulombStartSoc = 70;
    monitor.m_coulombAccUah = 50000.0;
    monitor.m_coulombLastMs = QDateTime::currentMSecsSinceEpoch();

    // Simulate transition from discharging to charging
    monitor.m_charging = false;
    bool prevCharging = monitor.m_charging;

    // Now charging starts
    monitor.m_charging = true;
    if (monitor.m_charging && !prevCharging) {
        monitor.coulombReset();
    }

    QCOMPARE(monitor.m_coulombStartSoc, -1);
    QCOMPARE(monitor.m_coulombAccUah, 0.0);
    QCOMPARE(monitor.m_coulombLastMs, static_cast<qint64>(0));
}

void TestBatteryMonitor::testCoulombIgnoredWhenChargeFullAvailable()
{
    QString mockBatteryPath = m_mockSysfsDir + "/battery";
    // charge_full IS available (360000 µAh)
    createMockHealthSysfs(mockBatteryPath, 70, "Discharging",
                          360000, 430000,
                          3700000, -90000,
                          270, 50);

    BatteryMonitor monitor(m_configDir);
    monitor.m_powerSupplyPath = mockBatteryPath;

    monitor.readBatteryLevel();
    monitor.readBatteryHealth();

    // charge_full was available, so hardware path should be used
    QCOMPARE(monitor.m_chargeFullAvailable, true);
    QCOMPARE(monitor.m_learnedCapacityUah, 360000);
    QCOMPARE(monitor.m_emaSampleCount, 1);

    // Coulomb estimator should not have been triggered
    QCOMPARE(monitor.m_coulombEstimateCount, 0);
}

void TestBatteryMonitor::testCoulombSanityCheckRejectsOutliers()
{
    BatteryMonitor monitor(m_configDir);
    monitor.m_designCapacityUah = 430000;
    monitor.m_chargeFullAvailable = false;

    // Simulate a wildly wrong accumulation: 500 mAh discharged in 40% SoC drop
    // would give 1250 mAh capacity — way over 2x design (860 mAh), should reject
    monitor.m_coulombStartSoc = 90;
    monitor.m_coulombAccUah = 500000.0;
    monitor.m_level = 50;

    monitor.coulombTryEstimate();

    // Should NOT have produced an estimate
    QCOMPARE(monitor.m_emaSampleCount, 0);
    QCOMPARE(monitor.m_coulombEstimateCount, 0);

    // Accumulator should have been reset
    QCOMPARE(monitor.m_coulombStartSoc, -1);
    QCOMPARE(monitor.m_coulombAccUah, 0.0);
}

void TestBatteryMonitor::testCoulombPersistence()
{
    // Save coulomb state
    {
        BatteryMonitor monitor(m_configDir);
        monitor.m_designCapacityUah = 430000;
        monitor.m_chargeFullAvailable = false;
        monitor.m_coulombAccUah = 85000.0;
        monitor.m_coulombStartSoc = 75;
        monitor.m_coulombEstimateCount = 3;

        // Need at least one EMA sample or design capacity so save triggers
        monitor.updateLearnedCapacity(400000);
        monitor.saveHealthData();
    }

    // Load it back
    {
        BatteryMonitor monitor(m_configDir);
        // loadHealthData is called in constructor

        QCOMPARE(monitor.m_coulombStartSoc, 75);
        QVERIFY(qAbs(monitor.m_coulombAccUah - 85000.0) < 1.0);
        QCOMPARE(monitor.m_coulombEstimateCount, 3);
        QCOMPARE(monitor.m_chargeFullAvailable, false);
    }
}

void TestBatteryMonitor::testCoulombSkipsLargeGaps()
{
    QString mockBatteryPath = m_mockSysfsDir + "/battery";
    createMockHealthSysfs(mockBatteryPath, 70, "Discharging",
                          0, 430000,
                          3700000, -80000,
                          270, 0);

    BatteryMonitor monitor(m_configDir);
    monitor.m_powerSupplyPath = mockBatteryPath;
    monitor.m_chargeFullAvailable = false;
    monitor.m_level = 70;
    monitor.m_charging = false;

    // First call sets start point
    monitor.coulombAccumulate();
    QCOMPARE(monitor.m_coulombStartSoc, 70);
    double accBefore = monitor.m_coulombAccUah;

    // Simulate a 15-minute gap (>COULOMB_MAX_GAP_MS=10min)
    // This models CPU suspend — we should skip this interval, not accumulate
    monitor.m_coulombLastMs = QDateTime::currentMSecsSinceEpoch() - 900000; // 15 min ago
    monitor.coulombAccumulate();

    // Accumulator should NOT have increased — the gap was skipped
    QCOMPARE(monitor.m_coulombAccUah, accBefore);
    // But timestamp should have been updated
    QVERIFY(monitor.m_coulombLastMs > QDateTime::currentMSecsSinceEpoch() - 1000);
}

QTEST_MAIN(TestBatteryMonitor)
#include "tst_batterymonitor.moc"
