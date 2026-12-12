#ifndef MONOTONIC_H
#define MONOTONIC_H

#include <QtGlobal>
#include <time.h>

inline qint64 monotonicNanoseconds()
{
    timespec now{};
    if (::clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        return 0;
    return static_cast<qint64>(now.tv_sec) * 1000000000LL +
        static_cast<qint64>(now.tv_nsec);
}

#endif // MONOTONIC_H
