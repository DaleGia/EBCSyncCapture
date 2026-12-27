#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <thread>

struct GNSSSnapshot {
    bool connected{false};
    bool timeValid{false};
    bool positionValid{false};
    bool altitudeValid{false};
    int mode{0};
    double latitude{0.0};
    double longitude{0.0};
    double altitudeMSL{0.0};
    std::int64_t utcNanoseconds{0};
    std::optional<std::int64_t> timeUncertaintyNanoseconds;
    std::int64_t receiptMonotonicNanoseconds{0};
};

class GNSS {
public:
    using Callback = std::function<void(const GNSSSnapshot &)>;

    GNSS() = default;
    ~GNSS();
    GNSS(const GNSS &) = delete;
    GNSS &operator=(const GNSS &) = delete;

    void start(Callback callback = {});
    void stop();
    GNSSSnapshot snapshot() const;

private:
    void loop();
    void publish(const GNSSSnapshot &snapshot);

    std::atomic<bool> stopRequested_{false};
    mutable std::mutex mutex_;
    std::thread thread_;
    GNSSSnapshot snapshot_;
    Callback callback_;
};
