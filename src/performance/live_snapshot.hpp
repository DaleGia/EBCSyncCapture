#pragma once

#include "acquisition/bounded_queue.hpp"
#include "acquisition/event_block_pool.hpp"
#include "acquisition/ring_buffer.hpp"
#include "performance/overload.hpp"

#include <chrono>

namespace ebc::performance {

struct LiveConfig {
    Config monitor;
    OverloadPolicy policy{OverloadPolicy::Preserve};
    std::chrono::milliseconds report_interval{0};
};

struct ValidationStalls {
    std::chrono::milliseconds science{0};
    std::chrono::milliseconds writer{0};
    // Optional smaller queue for bounded overload fixtures.
    std::size_t writer_command_limit{0};
    // Larger confirmation history is used only by the offline reference replay.
    std::size_t lunar_history_event_limit{0};
};

struct LiveSnapshot {
    Snapshot metrics;
    acquisition::PoolMetrics pool;
    acquisition::RingMetrics history;
    acquisition::QueueMetrics preview;
    acquisition::QueueMetrics science;
    QueueSample hdf5;
    QueueSample raw;
    double process_cpu_percent{0};
    std::uint64_t rss_bytes{0};
    double disk_bytes_per_second{0};
    std::uintmax_t output_bytes{0};
    double recorded_seconds{0};
    std::uint64_t candidates{0};
    std::optional<std::uintmax_t> disk_available;
    std::optional<double> seconds_remaining;
    bool preview_shed{false};
    bool realtime_skip{false};
    bool continuous_fallback{false};
};

} // namespace ebc::performance
