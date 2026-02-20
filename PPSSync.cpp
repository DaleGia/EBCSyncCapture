#include "PPSSync.hpp"
PPSSync::PPSSync()
{
    this->gnss.start(
        [this]
        (
            double latitude, 
            double longitude, 
            double altitude, 
            double timeSeconds, 
            double timeNanoseconds, 
            void *arg) 
        {
            uint64_t totalTime = timeSeconds * timeNanoseconds;
            this->mutex.lock();
            this->GNSSTimestampAtLastPPS = totalTime;
            this->mutex.unlock();
        });
};

PPSSync::~PPSSync() {
};


void PPSSync::get(
    int64_t &GNSSTimestampAtLastPPS,
    int64_t &PPSTimestampAtLastPPS,
    int64_t &PPSJitterAtLastPPS)
{
    this->mutex.lock();
    GNSSTimestampAtLastPPS = this->GNSSTimestampAtLastPPS;
    PPSTimestampAtLastPPS = this->PPSTimestampAtLastPPS;
    PPSJitterAtLastPPS = this->PPSJitterAtLastPPSInMicroseconds;
    this->mutex.unlock();
}


void PPSSync::set(int64_t ppsTimestamp)
{
    this->mutex.lock();
    /* Store the old PPS timestamps for jitter calculation*/
    this->previousPPSTimestamp = this->PPSTimestampAtLastPPS;
    this->previousSystemTimestamp = this->GNSSTimestampAtLastPPS;

    /* Now update to the new PPS timestamp values*/
    this->PPSTimestampAtLastPPS = ppsTimestamp;

    /* Now calculate the latest jitter */
    this->PPSJitterAtLastPPSInMicroseconds =
        (ppsTimestamp - this->previousPPSTimestamp - 1000000000) / 1000;
    this->mutex.unlock();
}
