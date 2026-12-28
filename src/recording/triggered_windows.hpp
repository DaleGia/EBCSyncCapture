#pragma once

#include "acquisition/ring_buffer.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace ebc::recording {

using acquisition::EventBlockRef;
using acquisition::PinnedWindow;
using acquisition::UnfilteredRingBuffer;

struct TriggerWindowConfiguration {
    std::int64_t bin_us{10'000};
    std::int64_t segment_origin_us{0};
    std::int64_t pre_trigger_us{20'000};
    std::int64_t post_trigger_us{30'000};
};

enum class WindowTermination : std::uint8_t {
    Complete,
    ObservationStop,
    TimestampReset,
    AcquisitionFailure,
};

struct EventSlice {
    EventBlockRef block;
    std::size_t begin_offset{0};
    std::size_t end_offset{0};

    std::uint64_t first_source_index() const {
        return block->metadata().first_event_index + begin_offset;
    }
    std::uint64_t last_source_index_exclusive() const {
        return block->metadata().first_event_index + end_offset;
    }
};

struct MaterializedTriggerWindow {
    std::uint64_t segment{0};
    std::int64_t begin_camera_us{0};
    std::int64_t end_camera_us_exclusive{0};
    std::int64_t available_end_camera_us_exclusive{0};
    std::uint64_t first_source_index{0};
    std::uint64_t last_source_index_exclusive{0};
    bool source_range_known{false};
    std::vector<std::uint64_t> candidate_ids;
    std::vector<EventSlice> slices;
    bool software_coverage_complete{false};
    bool known_gap{false};
    bool prehistory_truncated{false};
    bool end_truncated{false};
    WindowTermination termination{WindowTermination::Complete};

    std::uint64_t event_count() const {
        std::uint64_t count = 0;
        for (const auto &slice : slices) {
            count += slice.end_offset - slice.begin_offset;
        }
        return count;
    }
};

// Converts detection candidates into exact full-sensor recording intervals.
// The detection algorithm supplies only a time; no spatial or polarity filter
// is accepted by this interface.
class TriggeredWindowRecorder final {
public:
    TriggeredWindowRecorder(UnfilteredRingBuffer &ring,
                            TriggerWindowConfiguration configuration)
        : ring_(ring), configuration_(configuration) {
        if (configuration_.bin_us <= 0 || configuration_.segment_origin_us < 0 ||
            configuration_.pre_trigger_us < 0 || configuration_.post_trigger_us < 0) {
            throw std::invalid_argument("invalid triggered recording configuration");
        }
    }

    void trigger(std::uint64_t candidate_id, std::uint64_t segment,
                 std::int64_t camera_us) {
        if (!candidate_ids_.insert(candidate_id).second) {
            throw std::invalid_argument("duplicate detection candidate id");
        }
        if (camera_us < configuration_.segment_origin_us) {
            throw std::invalid_argument("candidate precedes timing-segment origin");
        }

        const auto bin = (camera_us - configuration_.segment_origin_us) /
                         configuration_.bin_us;
        const auto pre_bins = rounded_up_bins(configuration_.pre_trigger_us);
        const auto post_bins = rounded_up_bins(configuration_.post_trigger_us);
        const auto trigger_begin = checked_add(
            configuration_.segment_origin_us, checked_multiply(bin, configuration_.bin_us));

        PendingWindow pending;
        pending.segment = segment;
        pending.end_us = checked_add(
            trigger_begin,
            checked_multiply(checked_add(post_bins, 1), configuration_.bin_us));
        const auto available_pre = checked_multiply(pre_bins, configuration_.bin_us);
        if (available_pre > trigger_begin - configuration_.segment_origin_us) {
            pending.begin_us = configuration_.segment_origin_us;
            pending.prehistory_truncated = true;
        } else {
            pending.begin_us = trigger_begin - available_pre;
        }
        pending.candidate_ids.push_back(candidate_id);
        auto initial_pin =
            ring_.select_half_open(segment, pending.begin_us, pending.end_us);
        if (initial_pin.blocks.empty() ||
            initial_pin.blocks.front()->metadata().software_coverage_begin_us >
                pending.begin_us ||
            initial_pin.known_gap) {
            pending.prehistory_truncated = true;
        }
        pending.pins.push_back(std::move(initial_pin));

        merge_pending(std::move(pending));
    }

    std::vector<MaterializedTriggerWindow>
    complete_through(std::uint64_t segment, std::int64_t observed_end_exclusive_us) {
        if (observed_end_exclusive_us < 0) {
            throw std::invalid_argument("invalid observed coverage endpoint");
        }
        std::vector<MaterializedTriggerWindow> completed;
        for (auto iterator = pending_.begin(); iterator != pending_.end();) {
            if (iterator->segment == segment &&
                iterator->end_us <= observed_end_exclusive_us) {
                completed.push_back(materialize(*iterator, iterator->end_us,
                                                WindowTermination::Complete));
                iterator = pending_.erase(iterator);
            } else {
                ++iterator;
            }
        }
        return completed;
    }

    std::vector<MaterializedTriggerWindow>
    terminate_segment(std::uint64_t segment, std::int64_t observed_end_exclusive_us,
                      WindowTermination reason) {
        if (reason == WindowTermination::Complete || observed_end_exclusive_us < 0) {
            throw std::invalid_argument("invalid triggered-window termination");
        }
        std::vector<MaterializedTriggerWindow> completed;
        for (auto iterator = pending_.begin(); iterator != pending_.end();) {
            if (iterator->segment == segment) {
                const auto available_end = std::max(
                    iterator->begin_us,
                    std::min(iterator->end_us, observed_end_exclusive_us));
                completed.push_back(materialize(*iterator, available_end, reason));
                iterator = pending_.erase(iterator);
            } else {
                ++iterator;
            }
        }
        return completed;
    }

    std::size_t pending_window_count() const noexcept { return pending_.size(); }

private:
    struct PendingWindow {
        std::uint64_t segment{0};
        std::int64_t begin_us{0};
        std::int64_t end_us{0};
        std::vector<std::uint64_t> candidate_ids;
        std::vector<PinnedWindow> pins;
        bool prehistory_truncated{false};
    };

    static std::int64_t checked_add(std::int64_t left, std::int64_t right) {
        if (right > std::numeric_limits<std::int64_t>::max() - left) {
            throw std::overflow_error("triggered recording time overflow");
        }
        return left + right;
    }

    static std::int64_t checked_multiply(std::int64_t left, std::int64_t right) {
        if (left != 0 && right > std::numeric_limits<std::int64_t>::max() / left) {
            throw std::overflow_error("triggered recording duration overflow");
        }
        return left * right;
    }

    std::int64_t rounded_up_bins(std::int64_t duration_us) const {
        return duration_us == 0 ? 0 : 1 + (duration_us - 1) / configuration_.bin_us;
    }

    void merge_pending(PendingWindow pending) {
        for (auto iterator = pending_.begin(); iterator != pending_.end();) {
            if (iterator->segment == pending.segment && iterator->begin_us <= pending.end_us &&
                pending.begin_us <= iterator->end_us) {
                pending.begin_us = std::min(pending.begin_us, iterator->begin_us);
                pending.end_us = std::max(pending.end_us, iterator->end_us);
                pending.prehistory_truncated =
                    pending.prehistory_truncated || iterator->prehistory_truncated;
                pending.candidate_ids.insert(pending.candidate_ids.end(),
                                             iterator->candidate_ids.begin(),
                                             iterator->candidate_ids.end());
                for (auto &pin : iterator->pins) {
                    pending.pins.push_back(std::move(pin));
                }
                iterator = pending_.erase(iterator);
            } else {
                ++iterator;
            }
        }
        std::sort(pending.candidate_ids.begin(), pending.candidate_ids.end());
        pending.candidate_ids.erase(
            std::unique(pending.candidate_ids.begin(), pending.candidate_ids.end()),
            pending.candidate_ids.end());
        pending_.push_back(std::move(pending));
        std::sort(pending_.begin(), pending_.end(), [](const auto &left, const auto &right) {
            return std::tie(left.segment, left.begin_us) <
                   std::tie(right.segment, right.begin_us);
        });
    }

    MaterializedTriggerWindow materialize(const PendingWindow &pending,
                                          std::int64_t available_end_us,
                                          WindowTermination termination) {
        MaterializedTriggerWindow result;
        result.segment = pending.segment;
        result.begin_camera_us = pending.begin_us;
        result.end_camera_us_exclusive = pending.end_us;
        result.available_end_camera_us_exclusive = available_end_us;
        result.candidate_ids = pending.candidate_ids;
        result.prehistory_truncated = pending.prehistory_truncated;
        result.end_truncated = available_end_us < pending.end_us;
        result.termination = termination;

        if (available_end_us <= pending.begin_us) {
            result.known_gap = true;
            return result;
        }
        auto selected = ring_.select_half_open(pending.segment, pending.begin_us,
                                               available_end_us);
        result.software_coverage_complete =
            selected.software_coverage_complete && !result.prehistory_truncated &&
            !result.end_truncated;
        result.known_gap = selected.known_gap || !selected.software_coverage_complete;

        // Preserve insertion-point source indices even when this covered time
        // interval contains no events. This lets the scientific writer record
        // an auditable zero-count window without inventing events.
        if (!selected.blocks.empty()) {
            const auto &first_block = selected.blocks.front();
            const auto first = std::lower_bound(
                first_block->events().begin(), first_block->events().end(),
                pending.begin_us, [](const auto &event, std::int64_t timestamp) {
                    return event.camera_us < timestamp;
                });
            const auto &last_block = selected.blocks.back();
            const auto last = std::lower_bound(
                last_block->events().begin(), last_block->events().end(),
                available_end_us, [](const auto &event, std::int64_t timestamp) {
                    return event.camera_us < timestamp;
                });
            result.first_source_index =
                first_block->metadata().first_event_index +
                static_cast<std::uint64_t>(first - first_block->events().begin());
            result.last_source_index_exclusive =
                last_block->metadata().first_event_index +
                static_cast<std::uint64_t>(last - last_block->events().begin());
            result.source_range_known =
                result.last_source_index_exclusive >= result.first_source_index;
        }

        for (const auto &block : selected.blocks) {
            const auto &events = block->events();
            const auto first = std::lower_bound(
                events.begin(), events.end(), pending.begin_us,
                [](const auto &event, std::int64_t timestamp) {
                    return event.camera_us < timestamp;
                });
            const auto last = std::lower_bound(
                first, events.end(), available_end_us,
                [](const auto &event, std::int64_t timestamp) {
                    return event.camera_us < timestamp;
                });
            if (first == last) {
                continue;
            }
            const auto begin_offset = static_cast<std::size_t>(first - events.begin());
            const auto end_offset = static_cast<std::size_t>(last - events.begin());
            append_unrecorded(result.slices,
                              EventSlice{block, begin_offset, end_offset});
        }
        return result;
    }

    void append_unrecorded(std::vector<EventSlice> &output, const EventSlice &slice) {
        auto cursor = slice.first_source_index();
        const auto end = slice.last_source_index_exclusive();
        auto &recorded = recorded_intervals_[slice.block->metadata().segment];
        for (const auto &interval : recorded) {
            if (interval.second <= cursor) {
                continue;
            }
            if (interval.first >= end) {
                break;
            }
            if (interval.first > cursor) {
                output.push_back(offset_slice(slice, cursor,
                                              std::min(end, interval.first)));
            }
            cursor = std::max(cursor, interval.second);
            if (cursor >= end) {
                break;
            }
        }
        if (cursor < end) {
            output.push_back(offset_slice(slice, cursor, end));
        }
        add_recorded_interval(recorded, slice.first_source_index(), end);
    }

    static EventSlice offset_slice(const EventSlice &slice, std::uint64_t begin,
                                   std::uint64_t end) {
        const auto base = slice.block->metadata().first_event_index;
        return {slice.block, static_cast<std::size_t>(begin - base),
                static_cast<std::size_t>(end - base)};
    }

    static void add_recorded_interval(
        std::vector<std::pair<std::uint64_t, std::uint64_t>> &intervals,
        std::uint64_t begin, std::uint64_t end) {
        intervals.emplace_back(begin, end);
        std::sort(intervals.begin(), intervals.end());
        std::vector<std::pair<std::uint64_t, std::uint64_t>> merged;
        for (const auto &interval : intervals) {
            if (merged.empty() || merged.back().second < interval.first) {
                merged.push_back(interval);
            } else {
                merged.back().second = std::max(merged.back().second, interval.second);
            }
        }
        intervals.swap(merged);
    }

    UnfilteredRingBuffer &ring_;
    TriggerWindowConfiguration configuration_;
    std::vector<PendingWindow> pending_;
    std::unordered_set<std::uint64_t> candidate_ids_;
    std::unordered_map<
        std::uint64_t, std::vector<std::pair<std::uint64_t, std::uint64_t>>>
        recorded_intervals_;
};

} // namespace ebc::recording
