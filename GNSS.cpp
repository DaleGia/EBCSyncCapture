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
    constexpr std::int64_t stale_ns = 3 * ebc::timing::kNsPerSecond;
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

        auto last_fix_receipt = state.receiptMonotonicNanoseconds;
        while (!stopRequested_.load()) {
            const bool available = gps_waiting(&gpsData, 250'000);
            if (available) {
                gpsData.set = 0;
                if (gps_read(&gpsData, nullptr, 0) <= 0) break;
            }
            const auto receipt = monotonic_now_ns();
            // SKY, device reports and timeouts do not refresh a fix. Publish
            // a loss transition once when the last usable TPV becomes stale.
            if (!available || (gpsData.set & (MODE_SET | TIME_SET)) == 0) {
                if (receipt - last_fix_receipt >= stale_ns &&
                    (state.timeValid || state.positionValid || state.altitudeValid)) {
                    state = {};
                    state.connected = true;
                    state.receiptMonotonicNanoseconds = receipt;
                    publish(state);
                }
                continue;
            }
            last_fix_receipt = receipt;
            GNSSSnapshot next;
            next.connected = true;
            next.receiptMonotonicNanoseconds = receipt;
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
            state = next;
            publish(state);
        }

        gps_stream(&gpsData, WATCH_DISABLE, nullptr);
        gps_close(&gpsData);
        publish(GNSSSnapshot{});
    }
}
