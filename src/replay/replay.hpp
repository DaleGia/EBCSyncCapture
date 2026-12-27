#pragma once

#include "acquisition/event_block.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace ebc::replay {

using acquisition::BlockMetadata;
using acquisition::Event;
using acquisition::EventBlock;
using acquisition::EventBlockRef;

enum class TimestampShiftPolicy {
    PreserveDecoded,
    ShiftEachSegmentToZero,
};

enum class PaceMode {
    Unpaced,
    ScaledRealtime,
    Stepped,
};

struct ReplayOptions {
    std::uint16_t sensor_width{0};
    std::uint16_t sensor_height{0};
    TimestampShiftPolicy timestamp_policy{TimestampShiftPolicy::PreserveDecoded};
    bool backward_timestamp_starts_segment{true};
};

struct Segment {
    std::uint64_t id{0};
    std::int64_t decoded_origin_us{0};
    std::int64_t output_origin_us{0};
    std::uint64_t first_source_index{0};
    std::uint64_t last_source_index_exclusive{0};
};

struct ExternalTrigger {
    std::uint64_t segment{0};
    std::int64_t camera_us{0};
    std::int16_t polarity{0};
    std::int16_t channel{0};
};

class Source final {
public:
    using Sink = std::function<void(const EventBlockRef &)>;

    Source(ReplayOptions options, Sink sink)
        : options_(options), sink_(std::move(sink)) {
        if (options_.sensor_width == 0 || options_.sensor_height == 0 || !sink_) {
            throw std::invalid_argument("invalid replay source options");
        }
    }

    // Replay is intentionally incapable of issuing sensor bias writes.
    static constexpr bool hardware_control_allowed() noexcept { return false; }

    void submit(const Event *begin, const Event *end,
                std::int64_t receipt_monotonic_ns) {
        if (!begin || !end || end < begin || receipt_monotonic_ns < 0) {
            throw std::invalid_argument("invalid replay callback");
        }
        std::vector<Event> batch;
        batch.reserve(static_cast<std::size_t>(end - begin));
        std::uint64_t batch_source = next_source_index_;
        for (auto event = begin; event != end; ++event) {
            validate_decoded(*event);
            const bool backwards = have_previous_ && event->camera_us < previous_decoded_us_;
            if (backwards && !options_.backward_timestamp_starts_segment) {
                throw std::invalid_argument("backward replay timestamp");
            }
            if (!have_segment_ || backwards) {
                emit(batch, batch_source, receipt_monotonic_ns);
                batch.clear();
                start_segment(event->camera_us);
                batch_source = next_source_index_;
            }
            Event output = *event;
            if (options_.timestamp_policy == TimestampShiftPolicy::ShiftEachSegmentToZero) {
                output.camera_us -= current_decoded_origin_us_;
            }
            batch.push_back(output);
            previous_decoded_us_ = event->camera_us;
            have_previous_ = true;
            ++next_source_index_;
            segments_.back().last_source_index_exclusive = next_source_index_;
        }
        emit(batch, batch_source, receipt_monotonic_ns);
    }

    void submit(const std::vector<Event> &events,
                std::int64_t receipt_monotonic_ns) {
        if (events.empty()) {
            return;
        }
        submit(events.data(), events.data() + events.size(), receipt_monotonic_ns);
    }

    void submit_trigger(std::int64_t decoded_camera_us, std::int16_t polarity,
                        std::int16_t channel) {
        if (!have_segment_ || decoded_camera_us < current_decoded_origin_us_ ||
            (polarity != 0 && polarity != 1) || channel < 0) {
            throw std::invalid_argument("invalid replay external trigger");
        }
        auto output_camera_us = decoded_camera_us;
        if (options_.timestamp_policy == TimestampShiftPolicy::ShiftEachSegmentToZero) {
            output_camera_us -= current_decoded_origin_us_;
        }
        triggers_.push_back({current_segment_, output_camera_us, polarity, channel});
    }

    const std::vector<Segment> &segments() const noexcept { return segments_; }
    const std::vector<ExternalTrigger> &triggers() const noexcept { return triggers_; }
    std::uint64_t event_count() const noexcept { return next_source_index_; }

private:
    void validate_decoded(const Event &event) const {
        if (event.camera_us < 0 || event.x >= options_.sensor_width ||
            event.y >= options_.sensor_height || event.polarity > 1) {
            throw std::invalid_argument("invalid decoded replay event");
        }
    }

    void start_segment(std::int64_t decoded_origin_us) {
        if (have_segment_ && current_segment_ ==
                                 std::numeric_limits<std::uint64_t>::max()) {
            throw std::overflow_error("replay segment overflow");
        }
        current_segment_ = have_segment_ ? current_segment_ + 1 : 0;
        current_sequence_ = 0;
        current_decoded_origin_us_ = decoded_origin_us;
        const auto output_origin =
            options_.timestamp_policy == TimestampShiftPolicy::PreserveDecoded
                ? decoded_origin_us
                : 0;
        segments_.push_back({current_segment_, decoded_origin_us, output_origin,
                             next_source_index_, next_source_index_});
        have_segment_ = true;
    }

    void emit(const std::vector<Event> &events, std::uint64_t first_source,
              std::int64_t receipt_monotonic_ns) {
        if (events.empty()) {
            return;
        }
        const auto first = events.front().camera_us;
        const auto last = events.back().camera_us;
        // A callback boundary is not a coverage gap. With sequential decoder
        // input, the absence of events between the previous callback's last
        // event and this callback's first event is itself known information.
        // Start a new coverage interval only when a new timing segment starts.
        const auto coverage_begin =
            current_sequence_ == 0 ? first : previous_output_coverage_end_us_;
        sink_(std::make_shared<const EventBlock>(
            BlockMetadata{current_segment_, current_sequence_++, first_source,
                          coverage_begin, last, receipt_monotonic_ns,
                          options_.sensor_width, options_.sensor_height},
            events));
        previous_output_coverage_end_us_ = last;
    }

    ReplayOptions options_;
    Sink sink_;
    std::vector<Segment> segments_;
    std::vector<ExternalTrigger> triggers_;
    std::uint64_t next_source_index_{0};
    std::uint64_t current_segment_{0};
    std::uint64_t current_sequence_{0};
    std::int64_t current_decoded_origin_us_{0};
    std::int64_t previous_decoded_us_{0};
    std::int64_t previous_output_coverage_end_us_{0};
    bool have_segment_{false};
    bool have_previous_{false};
};

struct IndexedEvent {
    std::uint64_t source_index{0};
    Event event;

    bool operator==(const IndexedEvent &other) const noexcept {
        return source_index == other.source_index &&
               event.camera_us == other.event.camera_us && event.x == other.event.x &&
               event.y == other.event.y && event.polarity == other.event.polarity;
    }
};

struct LogicalBin {
    std::uint64_t segment{0};
    std::int64_t begin_us{0};
    std::int64_t end_us{0};
    std::vector<IndexedEvent> events;

    bool operator==(const LogicalBin &other) const noexcept {
        return segment == other.segment && begin_us == other.begin_us &&
               end_us == other.end_us && events == other.events;
    }
};

class LogicalBinner final {
public:
    using Sink = std::function<void(LogicalBin)>;

    LogicalBinner(std::int64_t bin_us, Sink sink)
        : bin_us_(bin_us), sink_(std::move(sink)) {
        if (bin_us_ <= 0 || !sink_) {
            throw std::invalid_argument("invalid replay logical binner");
        }
    }

    void consume(const EventBlockRef &block) {
        if (!block) {
            throw std::invalid_argument("null replay block");
        }
        const auto &metadata = block->metadata();
        if (have_block_ &&
            (metadata.segment < previous_segment_ ||
             metadata.first_event_index < previous_source_end_ ||
             (metadata.segment == previous_segment_ &&
              (metadata.sequence <= previous_sequence_ ||
               metadata.first_event_index < previous_source_end_)))) {
            throw std::invalid_argument("out-of-order replay block");
        }
        if (!have_block_ || metadata.segment != previous_segment_) {
            flush();
            current_segment_ = metadata.segment;
            segment_origin_us_ = block->first_camera_us();
        }
        for (std::size_t offset = 0; offset < block->events().size(); ++offset) {
            const auto &event = block->events()[offset];
            if (event.camera_us < segment_origin_us_) {
                throw std::invalid_argument("event precedes replay segment origin");
            }
            const auto bin_begin = segment_origin_us_ +
                                   ((event.camera_us - segment_origin_us_) / bin_us_) *
                                       bin_us_;
            if (!current_events_.empty() && bin_begin != current_bin_begin_us_) {
                flush();
            }
            if (current_events_.empty()) {
                current_bin_begin_us_ = bin_begin;
            }
            current_events_.push_back(
                {metadata.first_event_index + offset, event});
        }
        previous_segment_ = metadata.segment;
        previous_sequence_ = metadata.sequence;
        previous_source_end_ = block->end_event_index();
        have_block_ = true;
    }

    void flush() {
        if (current_events_.empty()) {
            return;
        }
        sink_({current_segment_, current_bin_begin_us_,
               current_bin_begin_us_ + bin_us_ - 1,
               std::move(current_events_)});
        current_events_.clear();
    }

    ~LogicalBinner() = default;
    LogicalBinner(const LogicalBinner &) = delete;
    LogicalBinner &operator=(const LogicalBinner &) = delete;

private:
    std::int64_t bin_us_{0};
    Sink sink_;
    std::vector<IndexedEvent> current_events_;
    std::uint64_t current_segment_{0};
    std::uint64_t previous_segment_{0};
    std::uint64_t previous_sequence_{0};
    std::uint64_t previous_source_end_{0};
    std::int64_t segment_origin_us_{0};
    std::int64_t current_bin_begin_us_{0};
    bool have_block_{false};
};

class Pacer final {
public:
    using StepWaiter = std::function<void()>;

    Pacer(PaceMode mode, double speed = 1.0, StepWaiter step_waiter = {})
        : mode_(mode), speed_(speed), step_waiter_(std::move(step_waiter)) {
        if (!std::isfinite(speed_) || speed_ <= 0 ||
            (mode_ == PaceMode::Stepped && !step_waiter_)) {
            throw std::invalid_argument("invalid replay pacing");
        }
    }

    void wait(std::int64_t camera_us) {
        if (camera_us < 0) {
            throw std::invalid_argument("invalid replay pacing timestamp");
        }
        if (mode_ == PaceMode::Unpaced) {
            return;
        }
        if (mode_ == PaceMode::Stepped) {
            step_waiter_();
            return;
        }
        if (!started_ || camera_us < previous_camera_us_) {
            first_camera_us_ = camera_us;
            previous_camera_us_ = camera_us;
            start_ = std::chrono::steady_clock::now();
            started_ = true;
            return;
        }
        const auto elapsed_us = static_cast<std::int64_t>(
            static_cast<double>(camera_us - first_camera_us_) / speed_);
        std::this_thread::sleep_until(start_ + std::chrono::microseconds(elapsed_us));
        previous_camera_us_ = camera_us;
    }

private:
    PaceMode mode_;
    double speed_{1.0};
    StepWaiter step_waiter_;
    std::chrono::steady_clock::time_point start_{};
    std::int64_t first_camera_us_{0};
    std::int64_t previous_camera_us_{0};
    bool started_{false};
};

} // namespace ebc::replay
