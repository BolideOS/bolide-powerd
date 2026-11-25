#ifndef SUBSYSTEMPOLICY_H
#define SUBSYSTEMPOLICY_H

#include <QSet>
#include <QString>

#include "profilemodel.h"
#include "healthmonitor.h"

QSet<QString> profileSubsystemRequirements(const PowerProfile &profile);
QSet<QString> healthSubsystemRequirements(const HealthSettings &settings);

#endif // SUBSYSTEMPOLICY_H
