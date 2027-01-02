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
    require(windows.empty(), "a callback ending at the final timestamp leaves the bin open");
    const Event boundary_duplicate{299, 5, 1, 0};
    pipeline.consume(block(0, 1, original.size(), 299, 300,
                           {boundary_duplicate, {300, 7, 7, 0}}));
    require(windows.size() == 1 && windows[0].software_coverage_complete &&
                windows[0].begin_camera_us == 0 &&
                windows[0].end_camera_us_exclusive == 300,
            "candidate completes an exact three-bin recording window");
    const auto recovered = flatten(windows[0]);
    require(recovered.size() == original.size() + 1,
            "triggered output contains every original full-sensor event");
    for (std::size_t index = 0; index < original.size(); ++index) {
        const auto &[source, event] = recovered[index];
        require(source == index && event.camera_us == original[index].camera_us &&
                    event.x == original[index].x && event.y == original[index].y &&
                    event.polarity == original[index].polarity,
                "triggered output preserves order, indices, timestamps and multiplicity");
    }
    const auto &[boundary_source, boundary_event] = recovered.back();
    require(boundary_source == original.size() && boundary_event.camera_us == 299 &&
                boundary_event.x == boundary_duplicate.x,
            "the final bin retains an equal-timestamp event delivered by a later callback");
    require(pipeline.completed_event_count() == original.size() + 1 &&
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

    {
        std::vector<ebc::performance::DetectionGap> gaps;
        std::vector<MaterializedTriggerWindow> selected;
        LiveSciencePipeline skip(
            2'000, 1 << 20, profile(), 0, 200, {},
            [&](auto &&window) { selected.push_back(std::move(window)); },
            {}, {}, {}, false, {}, [&](const auto &gap) { gaps.push_back(gap); });
        skip.consume(block(0, 0, 0, 0, 50,
            {{10, 0, 0, 1}, {11, 1, 0, 1}, {12, 0, 1, 1}, {13, 1, 1, 1}}));
        skip.consume(block(0, 1, 4, 50, 210, {{100, 7, 7, 0}, {205, 6, 6, 0}}), true);
        skip.consume(block(0, 2, 6, 210, 280, {{220, 6, 7, 0}}), true);
        skip.consume(block(0, 3, 7, 280, 310, {{280, 7, 5, 0}, {310, 7, 7, 0}}));
        require(gaps.size() == 1 && gaps[0].begin_us == 100 && gaps[0].end_us == 300 &&
                    gaps[0].first_source == 4 && gaps[0].end_source == 7 &&
                    gaps[0].bins == 2 && skip.skipped_detection_bins() == 2,
                "skipped bin ranges merge across callbacks without counting a bin twice");
        require(selected.size() == 1 && selected[0].software_coverage_complete &&
                    selected[0].event_count() == 8,
                "active trigger recovers original events inside detection coverage gaps");
        skip.consume(block(1, 0, 9, 0, 99, {{1, 0, 0, 0}}), true);
        skip.finish();
        require(gaps.size() == 2 && gaps[1].segment == 1 && gaps[1].begin_us == 0 &&
                    gaps[1].end_us == 100 && gaps[1].first_source == 9,
                "detector shedding resets the bin range across timestamp segments");
    }

    {
        std::vector<MaterializedTriggerWindow> selected;
        std::vector<std::uint64_t> ended;
        LiveSciencePipeline fallback(
            2'000, 1 << 20, profile(), 0, 200, {},
            [&](auto &&window) { selected.push_back(std::move(window)); }, {},
            [&](auto, auto last) { ended.push_back(last); });
        fallback.consume(block(0, 0, 0, 100, 199,
            {{100, 0, 0, 1}, {101, 1, 0, 1}, {102, 0, 1, 1}, {103, 1, 1, 1}}));
        fallback.enable_continuous_fallback();
        require(selected.size() == 1 && selected[0].last_source_index_exclusive == 4 &&
                    selected[0].termination == WindowTermination::OverloadFallback && ended.empty(),
                "fallback flushes existing windows without reopening or ending the timing segment");
        fallback.consume(block(0, 1, 4, 199, 210, {{200, 0, 0, 1}}));
        fallback.finish();
        require(selected.size() == 1 && ended == std::vector<std::uint64_t>{5} &&
                    fallback.skipped_detection_bins() == 1,
                "fallback advances the source range with no new triggered windows");
    }

    {
        ebc::detection::LunarConfirmationConfig lunar;
        lunar.integration_windows_us = {50, 200};
        lunar.minimum_on_events = 4;
        lunar.off_support_us = 150;
        lunar.minimum_off_events = 2;
        lunar.seed_delay_us = 100;
        lunar.duplicate_time_us = 50;
        std::vector<ebc::detection::LunarFlash> flashes;
        std::vector<MaterializedTriggerWindow> selected;
        LiveSciencePipeline pipeline(2'000, 1 << 20, profile(), 100, 200, {},
            [&](auto &&window) { selected.push_back(std::move(window)); },
            {}, {}, {}, false, {}, {}, lunar,
            [&](const auto &flash) { flashes.push_back(flash); });
        pipeline.consume(block(0, 0, 0, 0, 200, {
            {20, 7, 7, 0}, {100, 0, 0, 1}, {101, 1, 0, 1},
            {102, 0, 1, 1}, {103, 1, 1, 1}, {200, 6, 7, 0}}));
        require(pipeline.take_transient_inhibition() && pipeline.take_transient_inhibition() && flashes.empty(),
                "the lunar seed inhibits bias repeatedly until OFF evidence is available");
        pipeline.consume(block(0, 1, 6, 200, 400,
            {{249, 0, 0, 0}, {253, 1, 1, 0}, {400, 7, 7, 0}}));
        require(flashes.size() == 1 && flashes[0].confirmed && flashes[0].first_source_index == 1 &&
                    flashes[0].confirmation_available_us == 400 &&
                    pipeline.take_transient_inhibition() && !pipeline.take_transient_inhibition(),
                "confirmation releases inhibition after the worker has observed the pending result");
        require(selected.size() == 1 && selected[0].begin_camera_us == 0 &&
                    selected[0].event_count() == 8,
                "lunar recording retained the early background and inclusive late OFF evidence");
    }

    return EXIT_SUCCESS;
}
