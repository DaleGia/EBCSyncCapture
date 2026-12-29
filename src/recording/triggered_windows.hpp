#pragma once

#include "acquisition/ring_buffer.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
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
    OverloadFallback,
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
    struct MissingCoverage {
        std::int64_t begin_us;
        std::int64_t end_us;
        std::optional<std::uint64_t> first_source;
        std::optional<std::uint64_t> end_source;
    };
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
    std::vector<MissingCoverage> missing_coverage;
    std::vector<PinnedWindow> pins;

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
        : ring_(ring) { configure_future_triggers(configuration); }

    void configure_future_triggers(TriggerWindowConfiguration configuration) {
        if (configuration.bin_us <= 0 || configuration.segment_origin_us < 0 ||
            configuration.pre_trigger_us < 0 || configuration.post_trigger_us < 0) {
            throw std::invalid_argument("invalid triggered recording configuration");
        }
        configuration_ = configuration;
    }

    void trigger(std::uint64_t candidate_id, std::uint64_t segment,
                 std::int64_t camera_us, std::int64_t sealed_until = 0) {
        if (!candidate_ids_.insert(candidate_id).second) {
            throw std::invalid_argument("duplicate detection candidate id");
        }
        trigger_range(candidate_id, segment, camera_us, camera_us, false, sealed_until);
    }

    // A track uses one stable contributor ID. The sealed prefix is already
    // on disk; an extension can only add coverage to its right.
    void extend_track(std::uint64_t id, std::uint64_t segment, std::int64_t first_us,
                      std::int64_t last_us, std::int64_t sealed_until) {
        trigger_range(id, segment, first_us, last_us, true, sealed_until);
    }

private:
    void trigger_range(std::uint64_t candidate_id, std::uint64_t segment,
                       std::int64_t first_us, std::int64_t last_us,
                       bool track, std::int64_t sealed_until) {
        if (first_us < configuration_.segment_origin_us || last_us < first_us) {
            throw std::invalid_argument("candidate precedes timing-segment origin");
        }

        const auto bin = (first_us - configuration_.segment_origin_us) /
                         configuration_.bin_us;
        const auto end_bin = (last_us - configuration_.segment_origin_us) / configuration_.bin_us;
        const auto pre_bins = rounded_up_bins(configuration_.pre_trigger_us);
        const auto post_bins = rounded_up_bins(configuration_.post_trigger_us);
        const auto trigger_begin = checked_add(
            configuration_.segment_origin_us, checked_multiply(bin, configuration_.bin_us));

        PendingWindow pending;
        pending.segment = segment;
        pending.end_us = checked_add(
            checked_add(configuration_.segment_origin_us, checked_multiply(end_bin, configuration_.bin_us)),
            checked_multiply(checked_add(post_bins, 1), configuration_.bin_us));
        const auto available_pre = checked_multiply(pre_bins, configuration_.bin_us);
        if (available_pre > trigger_begin - configuration_.segment_origin_us) {
            pending.begin_us = configuration_.segment_origin_us;
            pending.prehistory_truncated = true;
        } else {
            pending.begin_us = trigger_begin - available_pre;
        }
        // Sequential seeds with one active bin specification have ordered
        // starts. A later seed can still overlap the last completed window
        // through pre-trigger history. Preserve the union without rewriting
        // source indices already emitted by the coordinator.
        if (sealed_until > pending.begin_us) {
            pending.begin_us = sealed_until;
            pending.prehistory_truncated = false;
        }
        if (pending.begin_us >= pending.end_us) return;
        pending.candidate_ids.push_back(candidate_id);
        if (track) pending.track_ranges.emplace(candidate_id, std::make_pair(pending.begin_us, pending.end_us));
        merge_pending(std::move(pending));
        // The detector can report after the triggering bin. Pin all currently
        // available history, then extend the pin at each acquisition watermark.
        for (auto &window : pending_) {
            if (window.segment != segment ||
                std::find(window.candidate_ids.begin(), window.candidate_ids.end(), candidate_id) == window.candidate_ids.end()) continue;
            const auto from = std::max(window.begin_us, window.pinned_through > 0 ? window.pinned_through - 1 : 0);
            if (from >= window.end_us) break;
            auto history = ring_.select_half_open(segment, from, window.end_us);
            if (!history.blocks.empty()) {
                const auto last = history.blocks.back()->metadata().software_coverage_end_us;
                window.pinned_through = std::max(window.pinned_through, std::min(window.end_us, checked_add(last, 1)));
                if (!window.last_pinned_source || history.blocks.back()->end_event_index() > *window.last_pinned_source) {
                    window.last_pinned_source = history.blocks.back()->end_event_index();
                    window.pins.push_back(std::move(history));
                } else if (!history.gaps.empty()) {
                    history.blocks.clear();
                    window.pins.push_back(std::move(history));
                }
            } else if (!history.gaps.empty()) window.pins.push_back(std::move(history));
            break;
        }
    }

public:
    // Emit a prefix only when a future confirmed track cannot add earlier
    // source indices. Move a complete portion to the async writer while
    // retaining lease ownership for the still-open tail.
    std::vector<MaterializedTriggerWindow> stream_through(
        std::uint64_t segment, std::int64_t observed_end, std::int64_t safe_end) {
        std::vector<MaterializedTriggerWindow> completed;
        for (auto iterator = pending_.begin(); iterator != pending_.end();) {
            auto &window = *iterator;
            if (window.segment != segment) { ++iterator; continue; }
            pin_through(window, observed_end);
            const auto end = std::min({window.end_us, observed_end, safe_end});
            if (end == window.end_us) {
                completed.push_back(materialize(window, end, WindowTermination::Complete));
                iterator = pending_.erase(iterator);
                continue;
            }
            if (!window.track_ranges.empty() && end - window.begin_us >= 200'000) {
                auto prefix = window;
                prefix.end_us = end;
                prefix.candidate_ids.erase(std::remove_if(prefix.candidate_ids.begin(), prefix.candidate_ids.end(),
                    [&](auto id) {
                        const auto range = window.track_ranges.find(id);
                        return range != window.track_ranges.end() && range->second.first >= end;
                    }), prefix.candidate_ids.end());
                if (prefix.candidate_ids.empty()) { ++iterator; continue; }
                completed.push_back(materialize(prefix, end, WindowTermination::Complete));
                window.begin_us = end;
                window.prehistory_truncated = false;
                window.pins.erase(std::remove_if(window.pins.begin(), window.pins.end(),
                    [end](const auto &pin) {
                        return (pin.blocks.empty() || pin.blocks.back()->metadata().software_coverage_end_us < end) &&
                            std::none_of(pin.gaps.begin(), pin.gaps.end(),
                                         [end](const auto &gap) { return gap.last_camera_us >= end; });
                    }), window.pins.end());
                for (auto track = window.track_ranges.begin(); track != window.track_ranges.end();) {
                    if (track->second.second <= end) {
                        window.candidate_ids.erase(std::remove(window.candidate_ids.begin(),
                            window.candidate_ids.end(), track->first), window.candidate_ids.end());
                        track = window.track_ranges.erase(track);
                    } else ++track;
                }
            }
            ++iterator;
        }
        return completed;
    }

    std::vector<MaterializedTriggerWindow>
    complete_through(std::uint64_t segment, std::int64_t observed_end_exclusive_us) {
        if (observed_end_exclusive_us < 0) {
            throw std::invalid_argument("invalid observed coverage endpoint");
        }
        std::vector<MaterializedTriggerWindow> completed;
        for (auto iterator = pending_.begin(); iterator != pending_.end();) {
            if (iterator->segment == segment) pin_through(*iterator, observed_end_exclusive_us);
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
                pin_through(*iterator, available_end);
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
        std::map<std::uint64_t, std::pair<std::int64_t, std::int64_t>> track_ranges;
        std::vector<PinnedWindow> pins;
        std::int64_t pinned_through{0};
        std::optional<std::uint64_t> last_pinned_source;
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
                if (pending.begin_us < iterator->begin_us) {
                    auto prefix = ring_.select_half_open(pending.segment, pending.begin_us, iterator->begin_us);
                    if (!prefix.blocks.empty()) pending.pins.push_back(std::move(prefix));
                }
                pending.end_us = std::max(pending.end_us, iterator->end_us);
                pending.pinned_through = std::max(pending.pinned_through, iterator->pinned_through);
                pending.last_pinned_source = std::max(pending.last_pinned_source, iterator->last_pinned_source);
                pending.prehistory_truncated =
                    pending.prehistory_truncated || iterator->prehistory_truncated;
                pending.candidate_ids.insert(pending.candidate_ids.end(),
                                             iterator->candidate_ids.begin(),
                                             iterator->candidate_ids.end());
                for (const auto &[id, range] : iterator->track_ranges) {
                    auto [found, inserted] = pending.track_ranges.emplace(id, range);
                    if (!inserted) {
                        found->second.first = std::min(found->second.first, range.first);
                        found->second.second = std::max(found->second.second, range.second);
                    }
                }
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

    void pin_through(PendingWindow &pending, std::int64_t observed_end) {
        const auto begin = std::max(pending.begin_us, pending.pinned_through);
        const auto end = std::min(observed_end, pending.end_us);
        if (end < begin || end <= pending.begin_us) return;
        // Adjacent decoder blocks can share a timestamp. Revisit the prior
        // boundary to retain later source indices at that same timestamp.
        auto pin = ring_.select_half_open(pending.segment,
            begin > pending.begin_us ? begin - 1 : begin, end);
        if (!pin.blocks.empty() && (!pending.last_pinned_source ||
            pin.blocks.back()->end_event_index() > *pending.last_pinned_source)) {
            pending.last_pinned_source = pin.blocks.back()->end_event_index();
            pending.pins.push_back(std::move(pin));
        } else if (!pin.gaps.empty()) {
            pin.blocks.clear();
            pending.pins.push_back(std::move(pin));
        }
        pending.pinned_through = end;
    }

    MaterializedTriggerWindow materialize(PendingWindow &pending,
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
            result.missing_coverage.push_back({pending.begin_us, pending.end_us, {}, {}});
            return result;
        }
        std::vector<EventBlockRef> blocks;
        for (const auto &pin : pending.pins) {
            for (const auto &block : pin.blocks) {
                const auto &meta = block->metadata();
                if (meta.software_coverage_end_us >= pending.begin_us &&
                    meta.software_coverage_begin_us < available_end_us) blocks.push_back(block);
            }
        }
        std::sort(blocks.begin(), blocks.end(), [](const auto &a, const auto &b) {
            return a->metadata().first_event_index < b->metadata().first_event_index;
        });
        blocks.erase(std::unique(blocks.begin(), blocks.end()), blocks.end());
        auto covered = pending.begin_us;
        EventBlockRef previous;
        for (const auto &block : blocks) {
            const auto &meta = block->metadata();
            if (meta.software_coverage_begin_us > covered)
                result.missing_coverage.push_back({covered, meta.software_coverage_begin_us, {}, {}});
            if (previous && previous->end_event_index() < meta.first_event_index) {
                result.missing_coverage.push_back({
                    std::max(pending.begin_us, previous->metadata().software_coverage_end_us),
                    std::min(available_end_us, checked_add(meta.software_coverage_begin_us, 1)),
                    previous->end_event_index(), meta.first_event_index});
            }
            covered = std::max(covered, std::min(available_end_us,
                checked_add(meta.software_coverage_end_us, 1)));
            previous = block;
        }
        result.known_gap = !result.missing_coverage.empty() || covered < available_end_us;
        if (covered < pending.end_us)
            result.missing_coverage.push_back({covered, pending.end_us, {}, {}});
        for (const auto &pin : pending.pins) {
            for (const auto &gap : pin.gaps) {
                const auto begin = std::max(pending.begin_us, gap.first_camera_us);
                const auto end = std::min(available_end_us, checked_add(gap.last_camera_us, 1));
                if (begin >= end) continue;
                const auto source_end = gap.first_event_index + gap.event_count;
                const auto recorded = std::find_if(result.missing_coverage.begin(), result.missing_coverage.end(),
                    [&](const auto &row) {
                        return row.first_source && *row.first_source <= gap.first_event_index &&
                               *row.end_source >= source_end;
                    });
                if (recorded == result.missing_coverage.end())
                    result.missing_coverage.push_back({begin, end, gap.first_event_index, source_end});
                result.known_gap = true;
            }
        }
        result.prehistory_truncated |= blocks.empty() ||
            blocks.front()->metadata().software_coverage_begin_us > pending.begin_us;
        result.software_coverage_complete = !result.known_gap && !result.prehistory_truncated && !result.end_truncated;
        result.pins = std::move(pending.pins);

        // Preserve insertion-point source indices even when this covered time
        // interval contains no events. This lets the scientific writer record
        // an auditable zero-count window without inventing events.
        if (!blocks.empty()) {
            const auto &first_block = blocks.front();
            const auto first = std::lower_bound(
                first_block->events().begin(), first_block->events().end(),
                pending.begin_us, [](const auto &event, std::int64_t timestamp) {
                    return event.camera_us < timestamp;
                });
            const auto &last_block = blocks.back();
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

        for (const auto &block : blocks) {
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
