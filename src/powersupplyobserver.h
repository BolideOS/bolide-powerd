#ifndef POWERSUPPLYOBSERVER_H
#define POWERSUPPLYOBSERVER_H

#include <QHash>
#include <QJsonObject>
#include <QObject>
#include <QStringList>

class QSocketNotifier;

class PowerSupplyObserver final : public QObject
{
public:
    explicit PowerSupplyObserver(QObject *parent = nullptr);
    ~PowerSupplyObserver() override;

    void start(const QStringList &chargerPaths);
    QJsonObject diagnostics() const;

private:
    struct Supply {
        QString name;
        bool hasOnline = false;
        bool hasPresent = false;
        int connected = -1;
        quint64 events = 0;
        qint64 observedBoottimeMs = -1;
    };

    // Takes ownership of testSocket when using a local datagram fixture.
    void start(const QStringList &chargerPaths, const QString &sysfsRoot,
               int testSocket);
    bool attachFilter() const;
    void drain();
    void observe(const QByteArray &message);
    void fail(const QString &state, const QString &reason);
    void closeListener();

    QHash<QByteArray, Supply> m_supplies;
    QStringList m_unobservableSupplies;
    QSocketNotifier *m_notifier = nullptr;
    int m_fd = -1;
    bool m_kernelSenderRequired = true;
    QString m_state = QStringLiteral("not_started");
    QString m_reason;

    friend class TestDBusInterface;
};

#endif // POWERSUPPLYOBSERVER_H
