#include "helperprobe.h"

#include <QObject>
#include <QProcess>
#include <QTimer>

#include <memory>

void HelperProbe::run(QObject *parent, const QString &program,
                      std::function<void(Activity)> report,
                      const QStringList &arguments)
{
    auto *process = new QProcess(parent);
    const auto reported = std::make_shared<bool>(false);
    const auto finish = [process, report, reported](Activity activity) {
        if (*reported)
            return;
        *reported = true;
        process->disconnect();
        if (process->state() != QProcess::NotRunning)
            process->kill();
        process->deleteLater();
        report(activity);
    };
    QObject::connect(
        process,
        QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
        process, [finish](int code, QProcess::ExitStatus status) {
        if (status != QProcess::NormalExit)
            finish(Activity::Unknown);
        else if (code == 0)
            finish(Activity::Active);
        else if (code == 1)
            finish(Activity::Idle);
        else
            finish(Activity::Unknown);
    });
    QObject::connect(process, &QProcess::errorOccurred, process,
                     [finish](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart)
            finish(Activity::Unknown);
    });
    QTimer::singleShot(kTimeoutMs, process,
                       [finish] { finish(Activity::Unknown); });
    process->start(program, arguments);
}
