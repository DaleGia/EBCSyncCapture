#include "recording/triggered_windows.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <stdexcept>
#include <tuple>
#include <vector>

using ebc::acquisition::BlockMetadata;
using ebc::acquisition::Event;
using ebc::acquisition::EventBlock;
using ebc::acquisition::EventBlockRef;
using ebc::acquisition::UnfilteredRingBuffer;
using ebc::recording::MaterializedTriggerWindow;
using ebc::recording::TriggerWindowConfiguration;
using ebc::recording::TriggeredWindowRecorder;
using ebc::recording::WindowTermination;

namespace {

void require(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

EventBlockRef make_block(std::uint64_t sequence, std::uint64_t first_source,
                         std::int64_t coverage_begin, std::int64_t coverage_end,
                         std::size_t event_count, std::int64_t event_begin,
                         std::int64_t event_end) {
    std::vector<Event> events;
    events.reserve(event_count);
    for (std::size_t index = 0; index < event_count; ++index) {
        const auto span = event_end - event_begin;
        const auto timestamp = event_begin + static_cast<std::int64_t>(
            index * static_cast<std::uint64_t>(span) /
            std::max<std::size_t>(1, event_count - 1));
        events.push_back({timestamp, static_cast<std::uint16_t>((index * 17) % 1280),
                          static_cast<std::uint16_t>((index * 29) % 720),
                          static_cast<std::uint8_t>(index & 1)});
    }
    return std::make_shared<const EventBlock>(
        BlockMetadata{0, sequence, first_source, coverage_begin, coverage_end,
                      1'000'000 + static_cast<std::int64_t>(sequence), 1280, 720},
        std::move(events));
}

std::vector<std::tuple<std::uint64_t, std::int64_t, std::uint16_t, std::uint16_t,
                       std::uint8_t>>
flatten(const MaterializedTriggerWindow &window) {
    std::vector<std::tuple<std::uint64_t, std::int64_t, std::uint16_t, std::uint16_t,
                           std::uint8_t>> result;
    for (const auto &slice : window.slices) {
        for (auto offset = slice.begin_offset; offset < slice.end_offset; ++offset) {
            const auto &event = slice.block->events()[offset];
            result.emplace_back(slice.block->metadata().first_event_index + offset,
                                event.camera_us, event.x, event.y, event.polarity);
        }
    }
    return result;
}

} // namespace

int main() {
    // Acceptance case: trigger bin 103 plus two pre-trigger and three
    // post-trigger bins records bins 101..106, inclusive.
    constexpr std::int64_t bin_us = 10'000;
    std::vector<EventBlockRef> blocks;
    std::vector<std::size_t> counts{9'000, 9'500, 10'000, 10'500, 10'250, 11'120,
                                    9'000, 9'000};
    std::uint64_t source_index = 0;
    for (std::size_t offset = 0; offset < counts.size(); ++offset) {
        const auto bin = static_cast<std::int64_t>(100 + offset);
        blocks.push_back(make_block(offset, source_index, bin * bin_us,
                                    (bin + 1) * bin_us - 1, counts[offset],
                                    bin * bin_us, (bin + 1) * bin_us - 1));
        source_index += counts[offset];
    }
    const auto bytes = blocks.front()->storage_bytes();
    UnfilteredRingBuffer ring(2'000'000, bytes * 100);
    for (std::size_t index = 0; index <= 3; ++index) {
        require(ring.append(blocks[index]), "append pre-trigger history");
    }
    TriggeredWindowRecorder recorder(
        ring, TriggerWindowConfiguration{bin_us, 0, 2 * bin_us, 3 * bin_us});
    recorder.trigger(41, 0, 103 * bin_us + 1'234);
    for (std::size_t index = 4; index < blocks.size(); ++index) {
        require(ring.append(blocks[index]), "append post-trigger history");
    }
    auto completed = recorder.complete_through(0, 108 * bin_us);
    require(completed.size() == 1 && completed[0].begin_camera_us == 101 * bin_us &&
                completed[0].end_camera_us_exclusive == 107 * bin_us &&
                completed[0].software_coverage_complete &&
                completed[0].event_count() == 60'370,
            "exact six-bin acceptance count recovered");
    const auto tuples = flatten(completed[0]);
    require(tuples.front() ==
                std::tuple<std::uint64_t, std::int64_t, std::uint16_t,
                           std::uint16_t, std::uint8_t>{
                    static_cast<std::uint64_t>(counts[0]), 101 * bin_us, 0, 0, 0} &&
                std::get<0>(tuples.back()) ==
                    counts[0] + counts[1] + counts[2] + counts[3] + counts[4] +
                        counts[5] + counts[6] - 1,
            "source indices and original event tuples are preserved");

    // Half-open boundary selection excludes the first event of bin 107.
    require(std::none_of(tuples.begin(), tuples.end(), [](const auto &event) {
                return std::get<1>(event) >= 107 * bin_us;
            }),
            "events on the exclusive boundary are not duplicated");

    // Overlapping and directly adjacent requests become one range while every
    // candidate remains auditable.
    UnfilteredRingBuffer merged_ring(2'000'000, bytes * 100);
    for (const auto &block : blocks) {
        require(merged_ring.append(block), "append merge test history");
    }
    TriggeredWindowRecorder merged(
        merged_ring, TriggerWindowConfiguration{bin_us, 0, bin_us, bin_us});
    merged.trigger(3, 0, 102 * bin_us);
    merged.trigger(2, 0, 104 * bin_us); // Adjacent [101,104), [103,106).
    require(merged.pending_window_count() == 1, "adjacent windows merge");
    auto merged_result = merged.complete_through(0, 108 * bin_us);
    require(merged_result.size() == 1 &&
                merged_result[0].candidate_ids == std::vector<std::uint64_t>({2, 3}) &&
                merged_result[0].begin_camera_us == 101 * bin_us &&
                merged_result[0].end_camera_us_exclusive == 106 * bin_us,
            "merged window retains sorted candidate identifiers");

    // A late overlapping trigger must not re-emit an already recorded source
    // event. Genuine identical tuples would still survive because only source
    // indices are deduplicated.
    merged.trigger(4, 0, 105 * bin_us);
    auto late = merged.complete_through(0, 108 * bin_us);
    require(late.size() == 1 && late[0].event_count() == counts[6] &&
                late[0].slices.front().first_source_index() ==
                    counts[0] + counts[1] + counts[2] + counts[3] + counts[4] +
                        counts[5],
            "late overlap emits only previously unrecorded source indices");

    UnfilteredRingBuffer identical_ring(2'000'000, bytes * 10);
    auto identical = std::make_shared<const EventBlock>(
        BlockMetadata{0, 0, 0, 40'000, 49'999, 1'000'000, 1280, 720},
        std::vector<Event>(4, Event{45'000, 1, 2, 1}));
    require(identical_ring.append(identical), "append identical event tuples");
    TriggeredWindowRecorder identical_recorder(
        identical_ring, TriggerWindowConfiguration{bin_us, 0, 0, 0});
    identical_recorder.trigger(9, 0, 45'000);
    auto identical_result = identical_recorder.complete_through(0, 50'000);
    require(identical_result.size() == 1 &&
                identical_result[0].event_count() == 4 &&
                flatten(identical_result[0]).size() == 4,
            "distinct source indices preserve identical event multiplicity");

    // Software coverage can span an event-free bin. The empty interval is
    // represented by coverage metadata rather than invented events.
    UnfilteredRingBuffer empty_ring(2'000'000, bytes * 10);
    auto spanning = make_block(0, 0, 0, 29'999, 2, 0, 29'999);
    require(empty_ring.append(spanning), "append sparse coverage block");
    TriggeredWindowRecorder empty(empty_ring,
                                  TriggerWindowConfiguration{bin_us, 0, 0, 0});
    empty.trigger(10, 0, 15'000);
    auto empty_result = empty.complete_through(0, 30'000);
    require(empty_result.size() == 1 && empty_result[0].software_coverage_complete &&
                empty_result[0].event_count() == 0 &&
                empty_result[0].source_range_known &&
                empty_result[0].first_source_index == 1 &&
                empty_result[0].last_source_index_exclusive == 1,
            "event-free bin retains complete software coverage");

    // A reset before post-history completes produces an explicit, incomplete
    // result rather than silently pretending that the requested window exists.
    UnfilteredRingBuffer reset_ring(2'000'000, bytes * 10);
    require(reset_ring.append(blocks[0]) && reset_ring.append(blocks[1]),
            "append reset test history");
    TriggeredWindowRecorder reset(
        reset_ring, TriggerWindowConfiguration{bin_us, 0, bin_us, 3 * bin_us});
    reset.trigger(20, 0, 101 * bin_us + 1);
    auto reset_result = reset.terminate_segment(0, 102 * bin_us,
                                                WindowTermination::TimestampReset);
    require(reset_result.size() == 1 && reset_result[0].end_truncated &&
                reset_result[0].termination == WindowTermination::TimestampReset &&
                !reset_result[0].software_coverage_complete,
            "timestamp reset explicitly truncates pending post-history");

    // A temporal coverage hole is independently detected even if source
    // indices themselves remain contiguous.
    UnfilteredRingBuffer hole_ring(2'000'000, bytes * 10);
    auto before_hole = make_block(0, 0, 0, 9'999, 4, 0, 9'999);
    auto after_hole = make_block(1, 4, 20'000, 29'999, 4, 20'000, 29'999);
    require(hole_ring.append(before_hole) && hole_ring.append(after_hole),
            "append temporally discontinuous blocks");
    const auto hole = hole_ring.select_half_open(0, 0, 30'000);
    require(hole.known_gap && !hole.software_coverage_complete,
            "temporal coverage hole invalidates completeness");

    return EXIT_SUCCESS;
}
