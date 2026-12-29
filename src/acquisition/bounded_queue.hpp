#pragma once

#include "acquisition/event_block.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <array>
#include <mutex>
#include <limits>
#include <optional>
#include <stdexcept>
#include <vector>

namespace ebc::acquisition {

enum class RejectionReason { QueueFull, BlockExceedsCapacity, QueueClosed, PoolExhausted, HistoryCapacity, HistoryRejected };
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

// Retain exact contiguous intervals up to a fixed diagnostic budget. The
// overflow counter explicitly marks when the interval ledger is incomplete.
class LossLedger final {
public:
    void record(const BlockMetadata &m, std::uint64_t count,
                std::int64_t first, std::int64_t last, RejectionReason reason) {
        std::lock_guard<std::mutex> guard(mutex_);
        if (size_) {
            auto &tail = entries_[size_ - 1];
            if (tail.reason == reason && tail.segment == m.segment &&
                tail.last_sequence + 1 == m.sequence &&
                tail.first_event_index + tail.event_count == m.first_event_index) {
                tail.last_sequence = m.sequence;
                tail.event_count += count;
                tail.last_camera_us = last;
                return;
            }
        }
        if (size_ == entries_.size()) {
            ++unlogged_intervals_;
            return;
        }
        entries_[size_++] = {reason, m.segment, m.sequence, m.sequence,
                            m.first_event_index, count, first, last};
    }

    std::vector<LossInterval> take() {
        std::lock_guard<std::mutex> guard(mutex_);
        std::vector<LossInterval> result(entries_.begin(), entries_.begin() + size_);
        size_ = 0;
        return result;
    }

    std::uint64_t unlogged_intervals() const {
        std::lock_guard<std::mutex> guard(mutex_);
        return unlogged_intervals_;
    }

private:
    mutable std::mutex mutex_;
    std::array<LossInterval, 1024> entries_{};
    std::size_t size_{0};
    std::uint64_t unlogged_intervals_{0};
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
        : maximum_blocks_(maximum_blocks), maximum_bytes_(maximum_bytes), queue_(maximum_blocks) {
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
        if (size_ == maximum_blocks_ || bytes > maximum_bytes_ - bytes_) {
            reject_locked(block, RejectionReason::QueueFull);
            return PushResult::QueueFull;
        }
        queue_[(head_ + size_) % maximum_blocks_] = block;
        ++size_;
        bytes_ += bytes;
        ++accepted_blocks_;
        accepted_events_ += block->events().size();
        high_water_blocks_ = std::max(high_water_blocks_, size_);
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
        condition_.wait(guard, [this] { return closed_ || size_ != 0; });
        return pop_locked();
    }

    template <typename Rep, typename Period>
    EventBlockRef wait_pop_for(std::chrono::duration<Rep, Period> timeout) {
        std::unique_lock<std::mutex> guard(mutex_);
        condition_.wait_for(guard, timeout, [this] { return closed_ || size_ != 0; });
        return pop_locked();
    }

    void close() {
        std::lock_guard<std::mutex> guard(mutex_);
        closed_ = true;
        condition_.notify_all();
    }

    QueueMetrics metrics() const {
        std::lock_guard<std::mutex> guard(mutex_);
        return {size_,       bytes_,          high_water_blocks_,
                high_water_bytes_,  accepted_blocks_, accepted_events_,
                popped_blocks_,     popped_events_,  rejected_blocks_,
                rejected_events_,   closed_};
    }

    std::optional<std::int64_t> oldest_receipt_monotonic_ns() const {
        std::lock_guard<std::mutex> guard(mutex_);
        if (size_ == 0) {
            return std::nullopt;
        }
        return queue_[head_]->metadata().receipt_monotonic_ns;
    }

    std::vector<LossInterval> take_loss_intervals() {
        return losses_.take();
    }

    std::uint64_t unlogged_loss_intervals() const {
        return losses_.unlogged_intervals();
    }

private:
    EventBlockRef pop_locked() {
        if (size_ == 0) {
            return {};
        }
        auto block = std::move(queue_[head_]);
        head_ = (head_ + 1) % maximum_blocks_;
        --size_;
        bytes_ -= block->storage_bytes();
        ++popped_blocks_;
        popped_events_ += block->events().size();
        return block;
    }

    void reject_locked(const EventBlockRef &block, RejectionReason reason) {
        ++rejected_blocks_;
        rejected_events_ += block->events().size();
        losses_.record(block->metadata(), block->events().size(),
                       block->first_camera_us(), block->last_camera_us(), reason);
    }

    const std::size_t maximum_blocks_;
    const std::size_t maximum_bytes_;
    mutable std::mutex mutex_;
    std::condition_variable condition_;
    std::vector<EventBlockRef> queue_;
    std::size_t head_{0};
    std::size_t size_{0};
    LossLedger losses_;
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
