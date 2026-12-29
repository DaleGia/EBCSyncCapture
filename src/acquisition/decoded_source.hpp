#pragma once

#include "acquisition/event_block_pool.hpp"

#include <cstdint>
#include <functional>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <vector>

namespace ebc::acquisition {

struct SourceSegment {
    std::uint64_t id{0};
    std::int64_t camera_origin_us{0};
    std::uint64_t first_event_index{0};
    std::uint64_t last_event_index_exclusive{0};
};

struct PoolLoss {
    BlockMetadata metadata;
    std::uint64_t event_count;
    std::int64_t first_camera_us;
    std::int64_t last_camera_us;
};

struct SourceSnapshot {
    std::uint64_t events{0};
    std::uint64_t blocks{0};
    std::uint64_t segments{0};
    std::uint64_t pool_rejected_events{0};
};

// Converts a sequential decoder callback into immutable, observation-indexed
// blocks. The sink should only perform bounded non-blocking handoff; rendering,
// detection and disk I/O belong on consumer threads.
class DecodedEventSource final {
public:
    using Sink = std::function<void(const EventBlockRef &)>;

    using LossSink = std::function<void(const PoolLoss &)>;

    DecodedEventSource(std::uint16_t sensor_width, std::uint16_t sensor_height,
                       Sink sink, EventBlockPool *pool = nullptr, LossSink loss = {})
        : sensor_width_(sensor_width), sensor_height_(sensor_height),
          sink_(std::move(sink)), pool_(pool), loss_(std::move(loss)) {
        if (sensor_width_ == 0 || sensor_height_ == 0 || !sink_ || (pool_ && !loss_)) {
            throw std::invalid_argument("invalid decoded event source configuration");
        }
    }

    template <typename Iterator, typename Converter>
    void submit(Iterator begin, Iterator end, std::int64_t receipt_monotonic_ns,
                Converter converter) {
        submit(begin, end, receipt_monotonic_ns, -1, std::move(converter));
    }

    template <typename Iterator, typename Converter>
    void submit(Iterator begin, Iterator end, std::int64_t receipt_monotonic_ns,
                std::int64_t receipt_system_utc_ns, Converter converter) {
        if (receipt_monotonic_ns < 0 || receipt_system_utc_ns < -1) {
            throw std::invalid_argument("invalid decoded callback receipt time");
        }
        std::lock_guard<std::mutex> guard(mutex_);
        std::vector<Event> batch;
        EventBlockPool::Lease lease;
        std::uint64_t first_index = next_event_index_;
        std::size_t count = 0;
        std::int64_t first = 0;
        const auto flush = [&] {
            if (!count) return;
            const auto coverage_begin = current_sequence_ == 0 ? first : previous_coverage_end_us_;
            if (current_sequence_ == std::numeric_limits<std::uint64_t>::max() ||
                emitted_blocks_ == std::numeric_limits<std::uint64_t>::max()) {
                throw std::overflow_error("decoded block sequence overflow");
            }
            const BlockMetadata metadata{current_segment_, current_sequence_++, first_index,
                coverage_begin, previous_camera_us_, receipt_monotonic_ns,
                sensor_width_, sensor_height_, receipt_system_utc_ns};
            previous_coverage_end_us_ = previous_camera_us_;
            if (pool_ && !lease) {
                pool_rejected_events_ += count;
                loss_({metadata, count, first, previous_camera_us_});
            } else {
                auto block = pool_ ? lease.publish(metadata) :
                    std::make_shared<const EventBlock>(metadata, std::move(batch));
                ++emitted_blocks_;
                sink_(block);
                batch.clear();
            }
            count = 0;
        };
        for (auto iterator = begin; iterator != end; ++iterator) {
            const Event event = converter(*iterator);
            validate(event);
            if (next_event_index_ == std::numeric_limits<std::uint64_t>::max()) {
                throw std::overflow_error("decoded event index overflow");
            }
            if (!have_segment_ || segment_requested_ || event.camera_us < previous_camera_us_) {
                flush();
                start_segment(event.camera_us);
                segment_requested_ = false;
            }
            if (pool_ && count == pool_->events_per_slot()) flush();
            if (!count) {
                first_index = next_event_index_;
                first = event.camera_us;
                if (pool_) lease = pool_->try_acquire();
            }
            if (!pool_) batch.push_back(event);
            else if (lease) lease.push(event);
            ++count;
            previous_camera_us_ = event.camera_us;
            ++next_event_index_;
            segments_.back().last_event_index_exclusive = next_event_index_;
        }
        flush();
    }

    SourceSnapshot snapshot() const {
        std::lock_guard<std::mutex> guard(mutex_);
        return {next_event_index_, emitted_blocks_, segments_.size(), pool_rejected_events_};
    }

    void begin_new_stream() {
        std::lock_guard<std::mutex> guard(mutex_);
        segment_requested_ = true;
    }

    std::vector<SourceSegment> segments() const {
        std::lock_guard<std::mutex> guard(mutex_);
        return segments_;
    }

private:
    void validate(const Event &event) const {
        if (event.camera_us < 0 || event.x >= sensor_width_ ||
            event.y >= sensor_height_ || event.polarity > 1) {
            throw std::invalid_argument("invalid decoded camera event");
        }
    }

    void start_segment(std::int64_t camera_origin_us) {
        if (have_segment_ && current_segment_ ==
                                 std::numeric_limits<std::uint64_t>::max()) {
            throw std::overflow_error("decoded timing segment overflow");
        }
        current_segment_ = have_segment_ ? current_segment_ + 1 : 0;
        current_sequence_ = 0;
        segments_.push_back({current_segment_, camera_origin_us,
                             next_event_index_, next_event_index_});
        have_segment_ = true;
    }

    const std::uint16_t sensor_width_;
    const std::uint16_t sensor_height_;
    Sink sink_;
    EventBlockPool *pool_;
    LossSink loss_;
    mutable std::mutex mutex_;
    std::vector<SourceSegment> segments_;
    std::uint64_t next_event_index_{0};
    std::uint64_t emitted_blocks_{0};
    std::uint64_t current_segment_{0};
    std::uint64_t current_sequence_{0};
    std::int64_t previous_camera_us_{0};
    std::int64_t previous_coverage_end_us_{0};
    bool have_segment_{false};
    bool segment_requested_{false};
    std::uint64_t pool_rejected_events_{0};
};

} // namespace ebc::acquisition
