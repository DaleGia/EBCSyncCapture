#include "processing/live_science.hpp"

#include <cstdint>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

using ebc::acquisition::BlockMetadata;
using ebc::acquisition::Event;
using ebc::acquisition::EventBlock;
using ebc::acquisition::EventBlockRef;
using ebc::detection::Candidate;
using ebc::detection::Polarity;
using ebc::detection::Profile;
using ebc::processing::LiveSciencePipeline;
using ebc::recording::MaterializedTriggerWindow;
using ebc::recording::WindowTermination;

namespace {

void require(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

EventBlockRef block(std::uint64_t segment, std::uint64_t sequence,
                    std::uint64_t first_source, std::int64_t begin,
                    std::int64_t end, std::vector<Event> events) {
    return std::make_shared<const EventBlock>(
        BlockMetadata{segment, sequence, first_source, begin, end,
                      1'000'000 + static_cast<std::int64_t>(sequence), 8, 8},
        std::move(events));
}

Profile profile() {
    Profile value;
    value.id = "live-test";
    value.revision = 4;
    value.support_radius_px = 2;
    value.support_lookback_us = 20;
    value.minimum_neighbours = 2;
    value.cluster_radius_px = 2;
    value.minimum_unique_pixels = 2;
    value.minimum_cluster_events = 2;
    value.bin_us = 100;
    value.polarity = Polarity::On;
    value.maximum_supported_events_per_bin = 100;
    return value;
}

std::vector<std::tuple<std::uint64_t, Event>> flatten(
    const MaterializedTriggerWindow &window) {
    std::vector<std::tuple<std::uint64_t, Event>> result;
    for (const auto &slice : window.slices) {
        for (auto offset = slice.begin_offset; offset < slice.end_offset; ++offset) {
            result.emplace_back(slice.block->metadata().first_event_index + offset,
                                slice.block->events()[offset]);
        }
    }
    return result;
}

} // namespace

int main() {
    std::vector<std::pair<std::uint64_t, Candidate>> candidates;
    std::vector<MaterializedTriggerWindow> windows;
    LiveSciencePipeline pipeline(
        2'000, 1 << 20, profile(), 100, 100,
        [&](std::uint64_t id, const Candidate &candidate) {
            candidates.emplace_back(id, candidate);
        },
        [&](MaterializedTriggerWindow &&window) {
            windows.push_back(std::move(window));
        });

    const std::vector<Event> original{
        {10, 7, 7, 0},   // unrelated OFF event in the pre-trigger bin
        {100, 0, 0, 1}, {101, 1, 0, 1}, {102, 0, 1, 1},
        {103, 1, 1, 1}, {104, 7, 7, 0}, // rejected/background events survive
        {200, 6, 6, 0}, {250, 7, 6, 1}, // full post-trigger bin
    };
    pipeline.consume(block(0, 0, 0, 0, 299, original));
    require(candidates.size() == 1 && candidates[0].first == 1 &&
                candidates[0].second.supported_events == 2,
            "live detector emits one auditable candidate");
    require(windows.size() == 1 && windows[0].software_coverage_complete &&
                windows[0].begin_camera_us == 0 &&
                windows[0].end_camera_us_exclusive == 300,
            "candidate completes an exact three-bin recording window");
    const auto recovered = flatten(windows[0]);
    require(recovered.size() == original.size(),
            "triggered output contains every original full-sensor event");
    for (std::size_t index = 0; index < original.size(); ++index) {
        const auto &[source, event] = recovered[index];
        require(source == index && event.camera_us == original[index].camera_us &&
                    event.x == original[index].x && event.y == original[index].y &&
                    event.polarity == original[index].polarity,
                "triggered output preserves order, indices, timestamps and multiplicity");
    }
    require(pipeline.completed_event_count() == original.size() &&
                pipeline.incomplete_window_count() == 0,
            "live pipeline reports complete recovered events");

    // A candidate finalized at a reset must be materialized before appending
    // the new segment evicts the old segment's ring history.
    std::vector<MaterializedTriggerWindow> reset_windows;
    std::vector<std::string> lifecycle;
    LiveSciencePipeline reset(
        2'000, 1 << 20, profile(), 0, 200, {},
        [&](MaterializedTriggerWindow &&window) {
            reset_windows.push_back(std::move(window));
            lifecycle.push_back("window:" +
                                std::to_string(reset_windows.back().segment));
        },
        [&](const EventBlockRef &first) {
            lifecycle.push_back("begin:" +
                                std::to_string(first->metadata().segment));
        },
        [&](std::uint64_t segment, std::uint64_t last_source) {
            lifecycle.push_back("end:" + std::to_string(segment) + ":" +
                                std::to_string(last_source));
        });
    reset.consume(block(0, 0, 0, 100, 199,
                        {{100, 0, 0, 1}, {101, 1, 0, 1},
                         {102, 0, 1, 1}, {103, 1, 1, 1}}));
    reset.consume(block(1, 1, 4, 0, 99, {{0, 7, 7, 0}}));
    require(reset_windows.size() == 1 && reset_windows[0].end_truncated &&
                reset_windows[0].termination == WindowTermination::TimestampReset &&
                reset_windows[0].event_count() == 4,
            "timestamp reset retains old-segment events and marks truncation");
    reset.finish();
    require(reset.completed_window_count() == 1,
            "finish is idempotent when no window remains");
    reset.finish();
    require(lifecycle == std::vector<std::string>({"begin:0", "window:0",
                                                   "end:0:4", "begin:1",
                                                   "end:1:5"}),
            "segment lifecycle brackets reset windows in writer order");

    return EXIT_SUCCESS;
}
