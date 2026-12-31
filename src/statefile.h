#ifndef STATEFILE_H
#define STATEFILE_H

#include <QFileInfo>
#include <QSaveFile>

// The 4.9 kernel ignores the umask for the unnamed temporary files QSaveFile
// makes, so a new file would be writable by everyone. A file that exists
// already keeps its mode.
inline bool openStateFile(QSaveFile &file)
{
    const bool existed = QFileInfo::exists(file.fileName());
    return file.open(QIODevice::WriteOnly) &&
        (existed || file.setPermissions(
            QFileDevice::ReadOwner | QFileDevice::WriteOwner |
            QFileDevice::ReadGroup | QFileDevice::ReadOther));
}

#endif // STATEFILE_H
