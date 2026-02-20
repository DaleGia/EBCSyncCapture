#ifndef PPSSYNC_H_
#define PPSSYNC_H_

#include "GNSS.hpp"
#include <mutex>
#include <functional>

class PPSSync
{
public:
    PPSSync();

    ~PPSSync();

    void get(
        int64_t &GNSSTimestampAtLastPPS,
        int64_t &PPSTimestampAtLastPPS,
        int64_t &PPSJitterAtLastPPS);

    void set(int64_t ppsTimestamp);

private:
    GNSS gnss;
    /* Some variables used to GNSS synchonisation */
    int64_t GNSSTimestampAtLastPPS = 0;
    int64_t PPSTimestampAtLastPPS = 0;
    int64_t previousSystemTimestamp = 0;
    int64_t previousPPSTimestamp = 0;

    int64_t PPSJitterAtLastPPSInMicroseconds = 0;

    std::mutex mutex;

    std::function<void(int64_t gnssTimestamp, int64_t ppsTimestamp, int64_t ppsJitter)> callback;
};

#endif // PPSSYNC_H_
