#pragma once

#include "acquisition/bounded_queue.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ebc::acquisition {

struct RingGap {
    std::uint64_t segment{0};
    std::uint64_t first_event_index{0};
    std::uint64_t event_count{0};
    std::int64_t first_camera_us{0};
    std::int64_t last_camera_us{0};
};

struct RingMetrics {
    std::size_t blocks{0};
    std::size_t retained_bytes{0};
    std::size_t pinned_bytes{0};
    std::size_t off_ring_pinned_bytes{0};
    std::size_t total_unique_bytes{0};
    std::size_t high_water_bytes{0};
    std::int64_t retained_history_us{0};
    std::uint64_t evicted_blocks{0};
    std::uint64_t evicted_events{0};
    std::uint64_t rejected_blocks{0};
    std::uint64_t rejected_events{0};
};

namespace detail {

struct PinState {
    struct Entry {
        std::size_t bytes{0};
        std::size_t pins{0};
        bool in_ring{true};
    };

    mutable std::mutex mutex;
    std::unordered_map<const EventBlock *, Entry> entries;
    std::size_t pinned_bytes{0};
    std::size_t off_ring_bytes{0};
};

struct PinLease {
    std::shared_ptr<PinState> state;
    std::vector<const EventBlock *> blocks;

    PinLease(std::shared_ptr<PinState> state_value,
             std::vector<const EventBlock *> block_values)
        : state(std::move(state_value)), blocks(std::move(block_values)) {}
    PinLease(const PinLease &) = delete;
    PinLease &operator=(const PinLease &) = delete;

    ~PinLease() {
        if (state) {
            std::lock_guard<std::mutex> guard(state->mutex);
            for (const auto *block : blocks) {
                const auto iterator = state->entries.find(block);
                if (iterator == state->entries.end() || iterator->second.pins == 0) {
                    std::terminate();
                }
                --iterator->second.pins;
                if (iterator->second.pins == 0) {
                    state->pinned_bytes -= iterator->second.bytes;
                    if (!iterator->second.in_ring) {
                        state->off_ring_bytes -= iterator->second.bytes;
                    }
                    state->entries.erase(iterator);
                }
            }
        }
    }
};

} // namespace detail

struct PinnedWindow {
    std::vector<EventBlockRef> blocks;
    std::vector<RingGap> gaps;
    bool software_coverage_complete{false};
    bool known_gap{false};
    bool pin_limit_exceeded{false};
    std::size_t pinned_bytes{0};

private:
    friend class UnfilteredRingBuffer;
    std::shared_ptr<detail::PinLease> lease;
};

class UnfilteredRingBuffer final {
public:
    UnfilteredRingBuffer(std::int64_t target_history_us, std::size_t maximum_total_bytes)
        : target_history_us_(target_history_us), maximum_total_bytes_(maximum_total_bytes),
          pin_state_(std::make_shared<detail::PinState>()) {
        if (target_history_us_ <= 0 || maximum_total_bytes_ == 0) {
            throw std::invalid_argument("invalid ring buffer limits");
        }
    }

    bool append(const EventBlockRef &block) {
        if (!block) {
            return false;
        }
        std::lock_guard<std::mutex> guard(mutex_);
        validate_order_locked(block);
        const auto bytes = block->storage_bytes();
        auto off_ring_pinned = off_ring_pinned_bytes();
        while (!blocks_.empty() &&
               (expired_locked(block->metadata().software_coverage_end_us) ||
                bytes > available_bytes(off_ring_pinned, retained_bytes_))) {
            if (!expired_locked(block->metadata().software_coverage_end_us))
                log_history_loss(blocks_.front(), RejectionReason::HistoryCapacity);
            evict_front_locked();
            off_ring_pinned = off_ring_pinned_bytes();
        }
        if (bytes > available_bytes(off_ring_pinned, retained_bytes_)) {
            ++rejected_blocks_;
            rejected_events_ += block->events().size();
            log_history_loss(block, RejectionReason::HistoryRejected);
            remember_gap({block->metadata().segment,
                             block->metadata().first_event_index,
                             static_cast<std::uint64_t>(block->events().size()),
                             block->first_camera_us(),
                             block->last_camera_us()});
            remember_order_locked(block);
            return false;
        }
        blocks_.push_back(block);
        retained_bytes_ += bytes;
        high_water_bytes_ =
            std::max(high_water_bytes_, retained_bytes_ + off_ring_pinned);
        prune_gaps_locked();
        remember_order_locked(block);
        return true;
    }

    void clear_history() {
        std::lock_guard<std::mutex> guard(mutex_);
        while (!blocks_.empty()) evict_front_locked();
        gaps_.clear();
        have_previous_ = false;
    }

    PinnedWindow select(std::uint64_t segment, std::int64_t begin_us,
                        std::int64_t end_us) {
        if (begin_us < 0 || end_us < begin_us ||
            end_us == std::numeric_limits<std::int64_t>::max()) {
            throw std::invalid_argument("invalid ring selection interval");
        }
        return select_half_open(segment, begin_us, end_us + 1);
    }

    // Scientific recording uses half-open intervals throughout. This avoids
    // double-writing events exactly on adjacent bin boundaries.
    PinnedWindow select_half_open(std::uint64_t segment, std::int64_t begin_us,
                                  std::int64_t end_exclusive_us) {
        if (begin_us < 0 || end_exclusive_us <= begin_us) {
            throw std::invalid_argument("invalid half-open ring selection interval");
        }
        std::lock_guard<std::mutex> guard(mutex_);
        PinnedWindow result;
        const auto first = std::lower_bound(blocks_.begin(), blocks_.end(), begin_us,
            [](const auto &block, auto time) {
                return block->metadata().software_coverage_end_us < time;
            });
        for (auto iterator = first; iterator != blocks_.end(); ++iterator) {
            const auto &block = *iterator;
            const auto &metadata = block->metadata();
            if (metadata.software_coverage_begin_us >= end_exclusive_us) break;
            if (metadata.segment == segment &&
                metadata.software_coverage_end_us >= begin_us &&
                metadata.software_coverage_begin_us < end_exclusive_us) {
                result.pinned_bytes += block->storage_bytes();
                result.blocks.push_back(block);
            }
        }
        for (const auto &gap : gaps_) {
            if (gap.segment == segment && gap.last_camera_us >= begin_us &&
                gap.first_camera_us < end_exclusive_us) {
                result.known_gap = true;
                result.gaps.push_back(gap);
            }
        }
        if (!result.blocks.empty()) {
            auto covered_through = begin_us;
            for (const auto &block : result.blocks) {
                const auto &metadata = block->metadata();
                if (metadata.software_coverage_begin_us > covered_through) {
                    result.known_gap = true;
                    break;
                }
                if (metadata.software_coverage_end_us ==
                    std::numeric_limits<std::int64_t>::max()) {
                    covered_through = metadata.software_coverage_end_us;
                } else {
                    covered_through = std::max(
                        covered_through, metadata.software_coverage_end_us + 1);
                }
                if (covered_through >= end_exclusive_us) {
                    break;
                }
            }
            result.software_coverage_complete =
                !result.known_gap &&
                result.blocks.front()->metadata().software_coverage_begin_us <= begin_us &&
                covered_through >= end_exclusive_us;
        }

        std::vector<const EventBlock *> leased_blocks;
        leased_blocks.reserve(result.blocks.size());
        {
            std::lock_guard<std::mutex> pin_guard(pin_state_->mutex);
            for (const auto &block : result.blocks) {
                auto [iterator, inserted] = pin_state_->entries.emplace(
                    block.get(), detail::PinState::Entry{block->storage_bytes(), 0, true});
                if (inserted) {
                    pin_state_->pinned_bytes += block->storage_bytes();
                }
                ++iterator->second.pins;
                leased_blocks.push_back(block.get());
            }
            high_water_bytes_ = std::max(
                high_water_bytes_, retained_bytes_ + pin_state_->off_ring_bytes);
        }
        result.lease = std::make_shared<detail::PinLease>(pin_state_,
                                                         std::move(leased_blocks));
        return result;
    }

    RingMetrics metrics() const {
        std::lock_guard<std::mutex> guard(mutex_);
        const auto pin_usage = pinned_usage();
        std::int64_t history = 0;
        if (!blocks_.empty() && blocks_.front()->metadata().segment ==
                                    blocks_.back()->metadata().segment) {
            const auto &first = blocks_.front()->metadata();
            const auto last = blocks_.back()->metadata().software_coverage_end_us;
            auto contiguous_begin = first.software_coverage_begin_us;
            if (!gaps_.empty() && gaps_.back().segment == first.segment)
                contiguous_begin = std::max(contiguous_begin, gaps_.back().last_camera_us);
            history = std::max<std::int64_t>(0, last - contiguous_begin);
        }
        return {blocks_.size(), retained_bytes_, pin_usage.first, pin_usage.second,
                retained_bytes_ + pin_usage.second, high_water_bytes_, history,
                evicted_blocks_, evicted_events_, rejected_blocks_, rejected_events_};
    }

    std::vector<LossInterval> take_loss_intervals() { return losses_.take(); }
    std::uint64_t unlogged_loss_intervals() const { return losses_.unlogged_intervals(); }

    std::vector<RingGap> gaps() const {
        std::lock_guard<std::mutex> guard(mutex_);
        return {gaps_.begin(), gaps_.end()};
    }

private:
    void log_history_loss(const EventBlockRef &block, RejectionReason reason) {
        losses_.record(block->metadata(), block->events().size(), block->first_camera_us(),
                       block->last_camera_us(), reason);
    }

    void remember_gap(RingGap gap) {
        if (!gaps_.empty() && gaps_.back().segment == gap.segment &&
            gaps_.back().first_event_index + gaps_.back().event_count == gap.first_event_index) {
            gaps_.back().event_count += gap.event_count;
            gaps_.back().last_camera_us = gap.last_camera_us;
        } else {
            gaps_.push_back(gap);
        }
    }

    std::pair<std::size_t, std::size_t> pinned_usage() const {
        std::lock_guard<std::mutex> guard(pin_state_->mutex);
        return {pin_state_->pinned_bytes, pin_state_->off_ring_bytes};
    }

    std::size_t off_ring_pinned_bytes() const {
        std::lock_guard<std::mutex> guard(pin_state_->mutex);
        return pin_state_->off_ring_bytes;
    }

    std::size_t available_bytes(std::size_t pinned, std::size_t retained) const {
        if (pinned >= maximum_total_bytes_ || retained >= maximum_total_bytes_ - pinned) {
            return 0;
        }
        return maximum_total_bytes_ - pinned - retained;
    }

    bool expired_locked(std::int64_t newest_coverage_end) const {
        return !blocks_.empty() &&
               blocks_.front()->metadata().software_coverage_end_us <
                   newest_coverage_end - target_history_us_;
    }

    void evict_front_locked() {
        const auto block = blocks_.front();
        blocks_.pop_front();
        retained_bytes_ -= block->storage_bytes();
        {
            std::lock_guard<std::mutex> pin_guard(pin_state_->mutex);
            const auto iterator = pin_state_->entries.find(block.get());
            if (iterator != pin_state_->entries.end() && iterator->second.in_ring) {
                iterator->second.in_ring = false;
                pin_state_->off_ring_bytes += iterator->second.bytes;
            }
        }
        ++evicted_blocks_;
        evicted_events_ += block->events().size();
        prune_gaps_locked();
    }

    void validate_order_locked(const EventBlockRef &block) {
        if (!have_previous_) {
            return;
        }
        if (block->metadata().segment != previous_segment_) {
            if (block->metadata().segment <= previous_segment_ ||
                block->metadata().first_event_index < previous_end_event_index_) {
                throw std::invalid_argument("out-of-order event block segment");
            }
            while (!blocks_.empty()) {
                evict_front_locked();
            }
            gaps_.clear();
            if (block->metadata().first_event_index > previous_end_event_index_) {
                remember_gap({block->metadata().segment,
                                 previous_end_event_index_,
                                 block->metadata().first_event_index - previous_end_event_index_,
                                 block->first_camera_us(),
                                 block->first_camera_us()});
            }
            return;
        }
        if (block->metadata().sequence <= previous_sequence_ ||
            block->metadata().first_event_index < previous_end_event_index_ ||
            block->metadata().software_coverage_begin_us < previous_coverage_end_us_) {
            throw std::invalid_argument("out-of-order event block");
        }
        if (block->metadata().first_event_index > previous_end_event_index_) {
            remember_gap({block->metadata().segment,
                             previous_end_event_index_,
                             block->metadata().first_event_index - previous_end_event_index_,
                             previous_coverage_end_us_,
                             block->metadata().software_coverage_begin_us});
        }
    }

    void remember_order_locked(const EventBlockRef &block) {
        have_previous_ = true;
        previous_segment_ = block->metadata().segment;
        previous_sequence_ = block->metadata().sequence;
        previous_end_event_index_ = block->end_event_index();
        previous_coverage_end_us_ = block->metadata().software_coverage_end_us;
    }

    void prune_gaps_locked() {
        if (blocks_.empty()) {
            return;
        }
        const auto &oldest = blocks_.front()->metadata();
        while (!gaps_.empty() &&
               (gaps_.front().segment < oldest.segment ||
                (gaps_.front().segment == oldest.segment &&
                 gaps_.front().last_camera_us < oldest.software_coverage_begin_us))) {
            gaps_.pop_front();
        }
    }

    const std::int64_t target_history_us_;
    const std::size_t maximum_total_bytes_;
    std::shared_ptr<detail::PinState> pin_state_;
    mutable std::mutex mutex_;
    std::deque<EventBlockRef> blocks_;
    std::deque<RingGap> gaps_;
    LossLedger losses_;
    std::size_t retained_bytes_{0};
    std::size_t high_water_bytes_{0};
    std::uint64_t evicted_blocks_{0};
    std::uint64_t evicted_events_{0};
    std::uint64_t rejected_blocks_{0};
    std::uint64_t rejected_events_{0};
    bool have_previous_{false};
    std::uint64_t previous_segment_{0};
    std::uint64_t previous_sequence_{0};
    std::uint64_t previous_end_event_index_{0};
    std::int64_t previous_coverage_end_us_{0};
};

} // namespace ebc::acquisition
