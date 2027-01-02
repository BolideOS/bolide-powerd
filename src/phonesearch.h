/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#ifndef PHONESEARCH_H
#define PHONESEARCH_H

#include <QObject>
#include <QString>

class QSocketNotifier;

// How often the watch advertises itself to phones, and who sets the pace once one
// is connected. The kernel (mgmt 1.14) takes both only through debugfs, which may
// be missing; then it stays at its 1.28 s and 50 to 70 ms. It reads the first each
// time it starts to advertise, and the second as a phone connects.
class PhoneSearch : public QObject
{
    Q_OBJECT
    Q_DISABLE_COPY(PhoneSearch)

public:
    explicit PhoneSearch(const QString &directory, QObject *parent = nullptr);
    ~PhoneSearch() override;

    void setWakeLockDirectory(const QString &directory);
    // Often, until the next call or for this long. Counts while suspended, and
    // wakes the watch once at the end.
    void setFast(int limitMs = 0);
    void setSlow();
    // The kernel asks a phone that is faster than its minimum to slow down.
    void setPhoneMayBeFast(bool may);

signals:
    // The time is over. Advertising has to start again for it to count.
    void slowed();

private:
    bool startTimer(int ms);
    void setInterval(int interval);
    void write(const char *name, int value);

    QString m_directory;
    QString m_wakeLockDirectory;
    int m_timerFd = -1;
    QSocketNotifier *m_notifier = nullptr;
};

#endif // PHONESEARCH_H
