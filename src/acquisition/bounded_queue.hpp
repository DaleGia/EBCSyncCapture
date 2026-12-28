#pragma once

#include "acquisition/event_block.hpp"

#include <algorithm>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <limits>
#include <optional>
#include <stdexcept>
#include <vector>

namespace ebc::acquisition {

enum class RejectionReason { QueueFull, BlockExceedsCapacity, QueueClosed };
enum class PushResult { Accepted, QueueFull, BlockExceedsCapacity, QueueClosed, InvalidBlock };

struct LossInterval {
    RejectionReason reason{RejectionReason::QueueFull};
    std::uint64_t segment{0};
    std::uint64_t first_sequence{0};
    std::uint64_t last_sequence{0};
    std::uint64_t first_event_index{0};
    std::uint64_t event_count{0};
    std::int64_t first_camera_us{0};
    std::int64_t last_camera_us{0};
};

struct QueueMetrics {
    std::size_t blocks{0};
    std::size_t bytes{0};
    std::size_t high_water_blocks{0};
    std::size_t high_water_bytes{0};
    std::uint64_t accepted_blocks{0};
    std::uint64_t accepted_events{0};
    std::uint64_t popped_blocks{0};
    std::uint64_t popped_events{0};
    std::uint64_t rejected_blocks{0};
    std::uint64_t rejected_events{0};
    bool closed{false};
};

class BoundedEventQueue final {
public:
    BoundedEventQueue(std::size_t maximum_blocks, std::size_t maximum_bytes)
        : maximum_blocks_(maximum_blocks), maximum_bytes_(maximum_bytes) {
        if (maximum_blocks_ == 0 || maximum_bytes_ == 0) {
            throw std::invalid_argument("queue limits must be non-zero");
        }
    }

    PushResult try_push(const EventBlockRef &block) {
        if (!block) {
            return PushResult::InvalidBlock;
        }
        std::lock_guard<std::mutex> guard(mutex_);
        if (closed_) {
            reject_locked(block, RejectionReason::QueueClosed);
            return PushResult::QueueClosed;
        }
        const auto bytes = block->storage_bytes();
        if (bytes > maximum_bytes_) {
            reject_locked(block, RejectionReason::BlockExceedsCapacity);
            return PushResult::BlockExceedsCapacity;
        }
        if (queue_.size() >= maximum_blocks_ || bytes > maximum_bytes_ - bytes_) {
            reject_locked(block, RejectionReason::QueueFull);
            return PushResult::QueueFull;
        }
        queue_.push_back(block);
        bytes_ += bytes;
        ++accepted_blocks_;
        accepted_events_ += block->events().size();
        high_water_blocks_ = std::max(high_water_blocks_, queue_.size());
        high_water_bytes_ = std::max(high_water_bytes_, bytes_);
        condition_.notify_one();
        return PushResult::Accepted;
    }

    EventBlockRef try_pop() {
        std::lock_guard<std::mutex> guard(mutex_);
        return pop_locked();
    }

    EventBlockRef wait_pop() {
        std::unique_lock<std::mutex> guard(mutex_);
        condition_.wait(guard, [this] { return closed_ || !queue_.empty(); });
        return pop_locked();
    }

    void close() {
        std::lock_guard<std::mutex> guard(mutex_);
        closed_ = true;
        condition_.notify_all();
    }

    QueueMetrics metrics() const {
        std::lock_guard<std::mutex> guard(mutex_);
        return {queue_.size(),       bytes_,          high_water_blocks_,
                high_water_bytes_,  accepted_blocks_, accepted_events_,
                popped_blocks_,     popped_events_,  rejected_blocks_,
                rejected_events_,   closed_};
    }

    std::optional<std::int64_t> oldest_receipt_monotonic_ns() const {
        std::lock_guard<std::mutex> guard(mutex_);
        if (queue_.empty()) {
            return std::nullopt;
        }
        return queue_.front()->metadata().receipt_monotonic_ns;
    }

    std::vector<LossInterval> take_loss_intervals() {
        std::lock_guard<std::mutex> guard(mutex_);
        auto result = std::move(losses_);
        losses_.clear();
        return result;
    }

private:
    EventBlockRef pop_locked() {
        if (queue_.empty()) {
            return {};
        }
        auto block = queue_.front();
        queue_.pop_front();
        bytes_ -= block->storage_bytes();
        ++popped_blocks_;
        popped_events_ += block->events().size();
        return block;
    }

    void reject_locked(const EventBlockRef &block, RejectionReason reason) {
        ++rejected_blocks_;
        rejected_events_ += block->events().size();
        const auto &metadata = block->metadata();
        const bool merge = !losses_.empty() && losses_.back().reason == reason &&
                           losses_.back().segment == metadata.segment &&
                           losses_.back().last_sequence != std::numeric_limits<std::uint64_t>::max() &&
                           losses_.back().last_sequence + 1 == metadata.sequence &&
                           losses_.back().first_event_index + losses_.back().event_count ==
                               metadata.first_event_index;
        if (merge) {
            auto &loss = losses_.back();
            loss.last_sequence = metadata.sequence;
            loss.event_count += block->events().size();
            loss.last_camera_us = block->last_camera_us();
        } else {
            losses_.push_back({reason,
                               metadata.segment,
                               metadata.sequence,
                               metadata.sequence,
                               metadata.first_event_index,
                               static_cast<std::uint64_t>(block->events().size()),
                               block->first_camera_us(),
                               block->last_camera_us()});
        }
    }

    const std::size_t maximum_blocks_;
    const std::size_t maximum_bytes_;
    mutable std::mutex mutex_;
    std::condition_variable condition_;
    std::deque<EventBlockRef> queue_;
    std::vector<LossInterval> losses_;
    std::size_t bytes_{0};
    std::size_t high_water_blocks_{0};
    std::size_t high_water_bytes_{0};
    std::uint64_t accepted_blocks_{0};
    std::uint64_t accepted_events_{0};
    std::uint64_t popped_blocks_{0};
    std::uint64_t popped_events_{0};
    std::uint64_t rejected_blocks_{0};
    std::uint64_t rejected_events_{0};
    bool closed_{false};
};

} // namespace ebc::acquisition
