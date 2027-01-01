#ifndef HELPERPROBE_H
#define HELPERPROBE_H

#include <QStringList>

#include <functional>

class QObject;

// Runs an activity helper and reports its exit status once, never twice:
// 0 means something is in use, 1 means nothing is, anything else (a crash, a
// missing program, no answer in time) means it cannot tell.
namespace HelperProbe {

enum class Activity { Active, Idle, Unknown };

constexpr int kTimeoutMs = 5000;

void run(QObject *parent, const QString &program,
         std::function<void(Activity)> report,
         const QStringList &arguments = {});

} // namespace HelperProbe

#endif // HELPERPROBE_H
