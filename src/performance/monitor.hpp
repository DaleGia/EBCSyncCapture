#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

#include <limits>
#include <mutex>
#include <optional>
#include <stdexcept>

namespace ebc::performance {

enum class Stage { Received, Processed, Written };
enum class WarningLevel { Normal = 0, Advisory = 1, Warning = 2, Critical = 3 };
enum class TransportLossStatus { Unknown, NoneReported, LossReported };
enum class RecordingIntegrity {
    NotRecording,
    HealthySoftwarePathTransportUnknown,
    Healthy,
    AtRisk,
    Failed
};

struct Config {
    std::array<std::int64_t, 3> lag_threshold_us{50'000, 250'000, 1'000'000};
    std::array<double, 3> queue_threshold{0.50, 0.75, 0.90};
    std::int64_t rate_window_ns{1'000'000'000};
    std::int64_t stream_stall_ns{1'000'000'000};
    std::size_t recovery_samples{3};
};

struct StageSample {
    std::uint64_t segment{0};
    std::int64_t camera_us{0};
    std::int64_t monotonic_ns{0};
    std::uint64_t total_events{0};
};

struct QueueSample {
    std::size_t used_bytes{0};
    std::size_t capacity_bytes{0};
    std::size_t high_water_bytes{0};
    std::optional<std::int64_t> oldest_receipt_monotonic_ns;
    std::size_t commands{0};
    std::size_t command_capacity{0};
    std::size_t high_water_commands{0};
};

struct Snapshot {
    double incoming_events_per_second{0.0};
    double processed_events_per_second{0.0};
    double written_events_per_second{0.0};
    std::optional<StageSample> latest_received;
    std::optional<std::int64_t> processing_lag_us;
    std::optional<std::int64_t> recording_lag_us;
    std::optional<std::int64_t> oldest_queue_age_ns;
    double maximum_queue_fill{0.0};
    WarningLevel warning{WarningLevel::Normal};
    bool stream_stalled{false};
    bool detector_idle{true};
    std::int64_t retained_history_us{0};
    std::int64_t required_history_us{0};
    bool history_threatened{false};
    std::uint64_t software_dropped_events{0};
    std::uint64_t skipped_detection_bins{0};
    std::uint64_t missed_pps_pulses{0};
    TransportLossStatus transport_loss{TransportLossStatus::Unknown};
    std::optional<std::uint64_t> transport_dropped_events;
    RecordingIntegrity recording_integrity{RecordingIntegrity::NotRecording};
};

class Monitor final {
public:
    explicit Monitor(Config config = {}) : config_(config) {
        if (config_.lag_threshold_us[0] <= 0 ||
            config_.lag_threshold_us[0] >= config_.lag_threshold_us[1] ||
            config_.lag_threshold_us[1] >= config_.lag_threshold_us[2] ||
            config_.lag_threshold_us[2] > std::numeric_limits<std::int64_t>::max() / 1000 ||
            config_.queue_threshold[0] <= 0.0 ||
            config_.queue_threshold[0] >= config_.queue_threshold[1] ||
            config_.queue_threshold[1] >= config_.queue_threshold[2] ||
            config_.queue_threshold[2] > 1.0 || config_.rate_window_ns <= 0 ||
            config_.stream_stall_ns <= 0 || config_.recovery_samples == 0) {
            throw std::invalid_argument("invalid performance monitor configuration");
        }
    }

    void observe(Stage stage, StageSample sample) {
        if (sample.camera_us < 0 || sample.monotonic_ns < 0) {
            throw std::invalid_argument("invalid stage sample");
        }
        std::lock_guard<std::mutex> guard(mutex_);
        auto &state = stages_[index(stage)];
        if (state.latest) {
            if (sample.monotonic_ns < state.latest->monotonic_ns ||
                sample.total_events < state.latest->total_events ||
                sample.segment < state.latest->segment ||
                (sample.segment == state.latest->segment &&
                 sample.camera_us < state.latest->camera_us)) {
                throw std::invalid_argument("regressing performance sample");
            }
        }
        state.latest = sample;
        const auto period = std::max<std::int64_t>(1, config_.rate_window_ns / 100);
        if (!state.size || sample.monotonic_ns - state.window[state.head].monotonic_ns >= period) {
            state.head = (state.head + 1) % state.window.size();
            state.window[state.head] = {sample.monotonic_ns, sample.total_events};
            state.size = std::min(state.size + 1, state.window.size());
        }
    }

    void set_queue(std::size_t queue_index, QueueSample sample) {
        if (queue_index >= queues_.size() || sample.capacity_bytes == 0 ||
            sample.used_bytes > sample.capacity_bytes ||
            sample.commands > sample.high_water_commands ||
            sample.high_water_commands > sample.command_capacity ||
            sample.high_water_bytes < sample.used_bytes ||
            sample.high_water_bytes > sample.capacity_bytes ||
            (sample.oldest_receipt_monotonic_ns &&
             *sample.oldest_receipt_monotonic_ns < 0)) {
            throw std::invalid_argument("invalid queue sample");
        }
        std::lock_guard<std::mutex> guard(mutex_);
        queues_[queue_index] = sample;
    }

    void set_history(std::int64_t retained_us, std::int64_t required_us) {
        if (retained_us < 0 || required_us < 0) {
            throw std::invalid_argument("invalid history sample");
        }
        std::lock_guard<std::mutex> guard(mutex_);
        retained_history_us_ = retained_us;
        required_history_us_ = required_us;
    }

    void set_integrity_counters(std::uint64_t software_dropped_events,
                                std::uint64_t skipped_detection_bins,
                                std::uint64_t missed_pps_pulses) {
        std::lock_guard<std::mutex> guard(mutex_);
        software_dropped_events_ = software_dropped_events;
        skipped_detection_bins_ = skipped_detection_bins;
        missed_pps_pulses_ = missed_pps_pulses;
    }

    void set_transport_loss(std::optional<std::uint64_t> dropped_events) {
        std::lock_guard<std::mutex> guard(mutex_);
        transport_dropped_events_ = dropped_events;
    }

    void set_stream_heartbeat(std::int64_t monotonic_ns) {
        std::lock_guard<std::mutex> guard(mutex_);
        stream_heartbeat_ = monotonic_ns;
    }

    void set_stream_expected(bool expected) {
        std::lock_guard<std::mutex> guard(mutex_);
        stream_expected_ = expected;
    }

    void reset_written() {
        std::lock_guard<std::mutex> guard(mutex_);
        stages_[index(Stage::Written)] = {};
    }

    void set_low_storage(bool low) {
        std::lock_guard<std::mutex> guard(mutex_);
        low_storage_ = low;
    }

    void set_recording_state(bool active, bool writer_failed) {
        std::lock_guard<std::mutex> guard(mutex_);
        recording_active_ = active;
        writer_failed_ = writer_failed;
    }

    Snapshot sample(std::int64_t now_monotonic_ns) {
        if (now_monotonic_ns < 0) {
            throw std::invalid_argument("invalid sample time");
        }
        std::lock_guard<std::mutex> guard(mutex_);
        Snapshot result;
        result.incoming_events_per_second = rate_locked(stages_[index(Stage::Received)], now_monotonic_ns);
        result.processed_events_per_second = rate_locked(stages_[index(Stage::Processed)], now_monotonic_ns);
        result.written_events_per_second = rate_locked(stages_[index(Stage::Written)], now_monotonic_ns);
        result.processing_lag_us = lag_locked(Stage::Received, Stage::Processed);
        result.recording_lag_us = lag_locked(Stage::Received, Stage::Written);
        for (const auto &queue : queues_) {
            if (!queue) {
                continue;
            }
            result.maximum_queue_fill =
                std::max(result.maximum_queue_fill,
                         static_cast<double>(queue->used_bytes) / queue->capacity_bytes);
            if (queue->command_capacity)
                result.maximum_queue_fill = std::max(result.maximum_queue_fill,
                    static_cast<double>(queue->commands) / queue->command_capacity);
            if (queue->oldest_receipt_monotonic_ns) {
                const auto age = std::max<std::int64_t>(
                    0, now_monotonic_ns - *queue->oldest_receipt_monotonic_ns);
                result.oldest_queue_age_ns =
                    std::max(result.oldest_queue_age_ns.value_or(0), age);
            }
        }
        result.retained_history_us = retained_history_us_;
        result.required_history_us = required_history_us_;
        result.history_threatened = required_history_us_ > 0 &&
                                    retained_history_us_ < required_history_us_;
        result.software_dropped_events = software_dropped_events_;
        result.skipped_detection_bins = skipped_detection_bins_;
        result.missed_pps_pulses = missed_pps_pulses_;
        result.transport_dropped_events = transport_dropped_events_;
        result.transport_loss = !transport_dropped_events_
                                    ? TransportLossStatus::Unknown
                                    : (*transport_dropped_events_ == 0
                                           ? TransportLossStatus::NoneReported
                                           : TransportLossStatus::LossReported);

        const auto &received = stages_[index(Stage::Received)].latest;
        const auto heartbeat = std::max(stream_heartbeat_,
            received ? received->monotonic_ns : std::int64_t{-1});
        result.stream_stalled = stream_expected_ &&
            (heartbeat < 0 || now_monotonic_ns - heartbeat > config_.stream_stall_ns);
        result.latest_received = received;
        const auto &processed = stages_[index(Stage::Processed)].latest;
        result.detector_idle = !result.stream_stalled && received && processed &&
                               received->segment == processed->segment &&
                               received->camera_us == processed->camera_us &&
                               (!queues_[1] || queues_[1]->used_bytes == 0);

        const auto requested_warning = requested_warning_locked(result);
        result.warning = update_warning_locked(requested_warning);
        result.recording_integrity = recording_integrity_locked(result);
        return result;
    }

private:
    struct RatePoint {
        std::int64_t monotonic_ns{0};
        std::uint64_t total_events{0};
    };
    struct StageState {
        std::optional<StageSample> latest;
        std::array<RatePoint, 102> window{};
        std::size_t head{0};
        std::size_t size{0};
    };

    static constexpr std::size_t index(Stage stage) {
        return static_cast<std::size_t>(stage);
    }

    double rate_locked(const StageState &state, std::int64_t now) const {
        if (!state.size || !state.latest || now - state.latest->monotonic_ns >= config_.rate_window_ns)
            return 0.0;
        const auto cutoff = now - config_.rate_window_ns;
        auto position = state.head;
        for (std::size_t seen = 1; seen < state.size &&
             state.window[position].monotonic_ns > cutoff; ++seen) {
            position = (position + state.window.size() - 1) % state.window.size();
        }
        const auto &first = state.window[position];
        const auto elapsed = std::max(state.latest->monotonic_ns, now) - first.monotonic_ns;
        if (elapsed <= 0) return 0.0;
        return static_cast<double>(state.latest->total_events - first.total_events) *
               1'000'000'000.0 / static_cast<double>(elapsed);
    }

    std::optional<std::int64_t> lag_locked(Stage newer, Stage older) const {
        const auto &a = stages_[index(newer)].latest;
        const auto &b = stages_[index(older)].latest;
        if (!a || !b || a->segment != b->segment) {
            return std::nullopt;
        }
        return std::max<std::int64_t>(0, a->camera_us - b->camera_us);
    }

    WarningLevel requested_warning_locked(const Snapshot &snapshot) const {
        int level = 0;
        const auto consider_lag = [&](const std::optional<std::int64_t> &lag) {
            if (!lag) {
                return;
            }
            for (std::size_t threshold = 0; threshold < 3; ++threshold) {
                if (*lag >= config_.lag_threshold_us[threshold]) {
                    level = std::max(level, static_cast<int>(threshold + 1));
                }
            }
        };
        consider_lag(snapshot.processing_lag_us);
        // Triggered recordings intentionally have unwritten time intervals.
        // The age of commands in the writer queue measures disk pressure.
        if (snapshot.oldest_queue_age_ns) {
            for (std::size_t threshold = 0; threshold < 3; ++threshold) {
                if (*snapshot.oldest_queue_age_ns >=
                    config_.lag_threshold_us[threshold] * 1'000) {
                    level = std::max(level, static_cast<int>(threshold + 1));
                }
            }
        }
        for (std::size_t threshold = 0; threshold < 3; ++threshold) {
            if (snapshot.maximum_queue_fill >= config_.queue_threshold[threshold]) {
                level = std::max(level, static_cast<int>(threshold + 1));
            }
        }
        if (snapshot.history_threatened || snapshot.stream_stalled || writer_failed_ || low_storage_ ||
            software_dropped_events_ > 0 ||
            snapshot.transport_loss == TransportLossStatus::LossReported) {
            level = static_cast<int>(WarningLevel::Critical);
        }
        return static_cast<WarningLevel>(level);
    }

    WarningLevel update_warning_locked(WarningLevel requested) {
        if (requested >= warning_) {
            warning_ = requested;
            recovery_count_ = 0;
        } else if (++recovery_count_ >= config_.recovery_samples) {
            warning_ = requested;
            recovery_count_ = 0;
        }
        return warning_;
    }

    RecordingIntegrity recording_integrity_locked(const Snapshot &snapshot) const {
        if (!recording_active_) {
            return RecordingIntegrity::NotRecording;
        }
        if (writer_failed_ || software_dropped_events_ > 0 ||
            snapshot.transport_loss == TransportLossStatus::LossReported) {
            return RecordingIntegrity::Failed;
        }
        if (snapshot.warning >= WarningLevel::Warning || snapshot.history_threatened) {
            return RecordingIntegrity::AtRisk;
        }
        return snapshot.transport_loss == TransportLossStatus::Unknown
                   ? RecordingIntegrity::HealthySoftwarePathTransportUnknown
                   : RecordingIntegrity::Healthy;
    }

    Config config_;
    mutable std::mutex mutex_;
    std::array<StageState, 3> stages_;
    std::array<std::optional<QueueSample>, 5> queues_;
    std::int64_t retained_history_us_{0};
    std::int64_t required_history_us_{0};
    std::uint64_t software_dropped_events_{0};
    std::uint64_t skipped_detection_bins_{0};
    std::uint64_t missed_pps_pulses_{0};
    std::optional<std::uint64_t> transport_dropped_events_;
    bool stream_expected_{false};
    std::int64_t stream_heartbeat_{-1};
    bool recording_active_{false};
    bool writer_failed_{false};
    bool low_storage_{false};
    WarningLevel warning_{WarningLevel::Normal};
    std::size_t recovery_count_{0};
};

} // namespace ebc::performance
