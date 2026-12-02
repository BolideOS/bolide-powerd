#ifndef UNIXSIGNALNOTIFIER_H
#define UNIXSIGNALNOTIFIER_H

#include <QObject>
#include <QString>
#include <csignal>

class QSocketNotifier;

class UnixSignalNotifier : public QObject
{
    Q_OBJECT

public:
    explicit UnixSignalNotifier(QObject *parent = nullptr);
    ~UnixSignalNotifier() override;

    bool valid() const;
    QString error() const;
    void close();

signals:
    void shutdownRequested();

private slots:
    void drain();

private:
    bool installHandlers();

    int m_readFd;
    int m_writeFd;
    bool m_installed;
    QString m_error;
    QSocketNotifier *m_notifier;
    struct sigaction m_previousTerm;
    struct sigaction m_previousInt;
};

#endif // UNIXSIGNALNOTIFIER_H
