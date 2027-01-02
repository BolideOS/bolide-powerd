#ifndef BUTTONACTIONS_H
#define BUTTONACTIONS_H

#include <QList>
#include <QMap>
#include <QObject>
#include <QString>

// What the wearer chose for the buttons beside the power key. The actions are
// the shell's to name and to carry out, except these two.
class ButtonActions : public QObject
{
    Q_OBJECT

public:
    // The button turns the screen on and off, like the power key.
    static const QString Screen;
    // The button does nothing, not even wake the screen.
    static const QString None;

    explicit ButtonActions(const QString &path, QObject *parent = nullptr);

    // The power key always works the screen and is not one of these.
    static bool assignable(int code);
    void setAvailable(QList<int> codes);

    // Empty until the wearer chose one.
    QString action(int code) const { return m_actions.value(code); }
    bool setAction(int code, const QString &action);
    void press(int code, bool woke) { emit pressed(code, action(code), woke); }

    // [{"code": 750, "action": "today"}, ...], the buttons this watch has.
    QString toJson() const;

signals:
    void changed();
    // `woke`: the press lit the screen.
    void pressed(int code, const QString &action, bool woke);

private:
    bool save(const QMap<int, QString> &actions) const;

    QString m_path;
    QList<int> m_available;
    QMap<int, QString> m_actions;
};

#endif
