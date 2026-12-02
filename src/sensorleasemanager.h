#ifndef SENSORLEASEMANAGER_H
#define SENSORLEASEMANAGER_H

#include <QObject>
#include <QMap>
#include <QSet>
#include <QVector>
#include <QString>
#include <QTimer>
#include <QJsonObject>
#include "sensorcontroller.h"

class SubsystemController;

class SensorLeaseManager : public QObject
{
    Q_OBJECT

public:
    struct Lease {
        QString id;
        QString caller;
        QString purpose;
        QString sensorName;
        int intervalMs = 0;
        int ttlMs = 0;
        qint64 acquiredAtMs = 0;
        qint64 expiresAtMs = 0;
    };

    explicit SensorLeaseManager(SensorController *controller, QObject *parent = nullptr);
    void setSubsystemController(SubsystemController *subsystems);

    QString acquireLease(const QString &caller,
                         const QString &purpose,
                         const QString &sensorName,
                         int minIntervalMs,
                         int ttlMs);
    bool releaseLease(const QString &leaseId,
                      const QString &caller = QString());
    bool renewLease(const QString &leaseId, int ttlMs,
                    const QString &caller = QString());
    bool updateLeaseInterval(const QString &leaseId, int minIntervalMs,
                             const QString &caller = QString());

    bool applyProfileConfig(const SensorConfig &config);
    int effectiveInterval(const QString &sensorName) const;
    int leaseCount(const QString &sensorName = QString()) const;
    bool hasLease(const QString &leaseId) const;
    bool leaseVerified(const QString &leaseId) const;
    bool leaseStateVerified(const QString &leaseId) const;
    QJsonObject diagnostics() const;

    void recordAudit(const QString &event,
                     const QString &sensorName = QString(),
                     const QJsonObject &details = QJsonObject());

signals:
    void leasesChanged();
    void leaseExpired(const QString &leaseId, const QString &sensorName);

private slots:
    void expireLeases();
    void retryPendingSensorStates();

private:
    static QString canonicalSensorName(const QString &sensorName);
    static QSet<QString> requiredSubsystems(const QString &sensorName);
    bool applyEffectiveState(const QString &sensorName);
    void scheduleExpiry();
    QJsonObject leaseToJson(const Lease &lease) const;

    SensorController *m_controller;
    SubsystemController *m_subsystems;
    QMap<QString, Lease> m_leases;
    QMap<QString, QString> m_leaseSubsystemOwners;
    QMap<QString, QSet<QString>> m_pendingSubsystemReleases;
    SensorConfig m_profileConfig;
    QTimer m_expiryTimer;
    QTimer m_retryTimer;
    QSet<QString> m_pendingSensorStates;
    QVector<QJsonObject> m_auditEvents;

    static constexpr int MAX_AUDIT_EVENTS = 128;
    static constexpr int MAX_LEASE_TTL_MS = 24 * 60 * 60 * 1000;
    friend class TestSensorLeases;
};

#endif // SENSORLEASEMANAGER_H
