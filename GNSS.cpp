#include "GNSS.hpp"
#include "timing/clock_model.hpp"

#include <gps.h>

#include <chrono>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace {

std::int64_t monotonic_now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

} // namespace

GNSS::~GNSS() {
    stop();
}

void GNSS::start(Callback callback) {
    std::lock_guard<std::mutex> guard(mutex_);
    if (thread_.joinable()) {
        throw std::logic_error("GNSS reader already started");
    }
    callback_ = std::move(callback);
    stopRequested_.store(false);
    thread_ = std::thread(&GNSS::loop, this);
}

void GNSS::stop() {
    stopRequested_.store(true);
    if (thread_.joinable()) {
        thread_.join();
    }
}

GNSSSnapshot GNSS::snapshot() const {
    std::lock_guard<std::mutex> guard(mutex_);
    return snapshot_;
}

void GNSS::publish(GNSSSnapshot snapshot) {
    // Disconnection/open-failure reports have no receiver time, but still
    // need a host receipt timestamp for offline dropout reconstruction.
    if (snapshot.receiptMonotonicNanoseconds == 0) {
        snapshot.receiptMonotonicNanoseconds = monotonic_now_ns();
    }
    Callback callback;
    {
        std::lock_guard<std::mutex> guard(mutex_);
        snapshot_ = snapshot;
        callback = callback_;
    }
    if (callback) {
        callback(snapshot);
    }
}

void GNSS::loop() {
    while (!stopRequested_.load()) {
        gps_data_t gpsData{};
        if (gps_open("localhost", DEFAULT_GPSD_PORT, &gpsData) != 0) {
            publish(GNSSSnapshot{});
            for (int attempt = 0; attempt < 10 && !stopRequested_.load(); ++attempt) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            continue;
        }

        GNSSSnapshot state;
        state.connected = true;
        state.receiptMonotonicNanoseconds = monotonic_now_ns();
        publish(state);
        if (gps_stream(&gpsData, WATCH_ENABLE | WATCH_JSON, nullptr) != 0) {
            gps_close(&gpsData);
            publish(GNSSSnapshot{});
            continue;
        }

        while (!stopRequested_.load()) {
            if (!gps_waiting(&gpsData, 1'000'000)) {
                continue;
            }
            if (gps_read(&gpsData, nullptr, 0) < 0) {
                break;
            }

            GNSSSnapshot next;
            next.connected = true;
            next.receiptMonotonicNanoseconds = monotonic_now_ns();
            if ((gpsData.set & MODE_SET) != 0) {
                next.mode = gpsData.fix.mode;
            }
            if ((gpsData.set & TIME_SET) != 0) {
                try {
                    next.utcNanoseconds = ebc::timing::utc_ns(
                        gpsData.fix.time.tv_sec, gpsData.fix.time.tv_nsec);
                    next.timeValid = true;
                } catch (const std::invalid_argument &) {
                    // A malformed or unrepresentable receiver epoch is an
                    // invalid sample, never signed-integer overflow.
                }
            }
            if (next.timeValid) {
                if ((gpsData.set & TIMERR_SET) != 0 && std::isfinite(gpsData.fix.ept) &&
                    gpsData.fix.ept >= 0.0 && gpsData.fix.ept <= 1'000'000.0) {
                    next.timeUncertaintyNanoseconds =
                        static_cast<std::int64_t>(std::ceil(gpsData.fix.ept * 1'000'000'000.0));
                }
            }
            if (next.mode >= MODE_2D && std::isfinite(gpsData.fix.latitude) &&
                std::isfinite(gpsData.fix.longitude)) {
                next.positionValid = true;
                next.latitude = gpsData.fix.latitude;
                next.longitude = gpsData.fix.longitude;
            }
            if (next.mode >= MODE_3D && std::isfinite(gpsData.fix.altMSL)) {
                next.altitudeValid = true;
                next.altitudeMSL = gpsData.fix.altMSL;
            }
            publish(next);
        }

        gps_stream(&gpsData, WATCH_DISABLE, nullptr);
        gps_close(&gpsData);
        publish(GNSSSnapshot{});
    }
}
