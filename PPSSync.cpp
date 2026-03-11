
#include "PPSSync.hpp"
#include <iostream>
PPSSync::PPSSync()
{
    this->gnss.start(
        [this]
        (
            double latitude, 
            double longitude, 
            double altitude, 
            time_t timeSeconds, 
            time_t timeNanoseconds, 
            void *arg) 
        {

            
            double totalTime = timeSeconds + timeNanoseconds;
            this->mutex.lock();
            this->GNSSTimestamp = totalTime;
            this->ppsTimestampLatchedToGNSS = ppsTimestampInWaiting;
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
    GNSSTimestampAtLastPPS = this->GNSSTimestamp;
    PPSTimestampAtLastPPS = this->ppsTimestampLatchedToGNSS;
    PPSJitterAtLastPPS = this->PPSJitterAtLastPPSInMicroseconds;
    this->mutex.unlock();
}


void PPSSync::set(int64_t ppsTimestamp)
{
    this->mutex.lock();
    /* Store the old PPS timestamps for jitter calculation*/
    this->previousPPSTimestamp = this->ppsTimestampLatchedToGNSS;

    /* Now update to the new PPS timestamp values*/
    this->ppsTimestampInWaiting = ppsTimestamp;

    /* Now calculate the latest jitter */
    this->PPSJitterAtLastPPSInMicroseconds =
        (ppsTimestampInWaiting - this->previousPPSTimestamp - 1000000);
    this->mutex.unlock();
}
