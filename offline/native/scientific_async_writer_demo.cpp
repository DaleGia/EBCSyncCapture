#include "recording/scientific_async_writer.hpp"

#include <cstdlib>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

using ebc::acquisition::BlockMetadata;
using ebc::acquisition::Event;
using ebc::acquisition::EventBlock;
using ebc::recording::EventSlice;
using ebc::recording::MaterializedTriggerWindow;
using ebc::recording::ScientificAsyncWriter;

namespace {

std::shared_ptr<const EventBlock> block() {
    return std::make_shared<const EventBlock>(
        BlockMetadata{0, 0, 0, 0, 30'000, 1'000'000, 1280, 720,
                      1'800'000'000'030'000'000LL},
        std::vector<Event>{{0, 1, 2, 0},
                           {10'000, 914, 605, 1},
                           {15'000, 914, 605, 0},
                           {30'000, 3, 4, 1}});
}

MaterializedTriggerWindow event_window(
    const std::shared_ptr<const EventBlock> &events) {
    MaterializedTriggerWindow window;
    window.segment = 0;
    window.begin_camera_us = 10'000;
    window.end_camera_us_exclusive = 20'000;
    window.available_end_camera_us_exclusive = 20'000;
    window.first_source_index = 1;
    window.last_source_index_exclusive = 3;
    window.source_range_known = true;
    window.candidate_ids = {1};
    window.slices = {EventSlice{events, 1, 3}};
    window.software_coverage_complete = true;
    return window;
}

MaterializedTriggerWindow empty_window() {
    MaterializedTriggerWindow window;
    window.segment = 0;
    window.begin_camera_us = 20'000;
    window.end_camera_us_exclusive = 30'000;
    window.available_end_camera_us_exclusive = 30'000;
    window.first_source_index = 3;
    window.last_source_index_exclusive = 3;
    window.source_range_known = true;
    window.candidate_ids = {2};
    window.software_coverage_complete = true;
    return window;
}

// Commands come from the independent reference generator. No expected event
// list or time selection is provided to the writer.
void replay_windows(const char *output) {
    std::int64_t history, pre, post;
    if (!(std::cin >> history >> pre >> post)) throw std::runtime_error("missing replay configuration");
    ebc::acquisition::UnfilteredRingBuffer ring(history, 16 << 20);
    ebc::recording::TriggeredWindowRecorder recorder(ring, {10'000, 0, pre, post});
    ScientificAsyncWriter writer(output, 1280, 720, 1024, 64 << 20, 1);
    const auto require_write = [&](bool queued) {
        if (!queued) throw std::runtime_error("replay writer failed: " + writer.error());
    };
    const auto write_windows = [&](auto windows) {
        for (auto &window : windows) require_write(writer.try_window(std::move(window)));
    };
    char command;
    std::uint64_t segment = 0;
    while (std::cin >> command) {
        if (command == 'S') {
            std::uint64_t source;
            std::cin >> segment >> source;
            require_write(writer.try_begin_segment(segment, 0, segment * 2'000'000, source));
        } else if (command == 'B') {
            BlockMetadata meta;
            std::size_t count;
            std::cin >> meta.sequence >> meta.first_event_index >> meta.software_coverage_begin_us
                     >> meta.software_coverage_end_us >> count;
            meta.segment = segment;
            meta.sensor_width = 1280;
            meta.sensor_height = 720;
            std::vector<Event> events(count);
            for (auto &event : events) {
                unsigned polarity;
                std::cin >> event.camera_us >> event.x >> event.y >> polarity;
                event.polarity = static_cast<std::uint8_t>(polarity);
            }
            if (!std::cin) throw std::runtime_error("invalid replay block");
            if (!ring.append(std::make_shared<const EventBlock>(meta, std::move(events))))
                throw std::runtime_error("replay ring rejected a block");
        } else if (command == 'T') {
            std::uint64_t id;
            std::int64_t time;
            std::cin >> id >> time;
            recorder.trigger(id, segment, time);
        } else if (command == 'W') {
            std::int64_t end;
            std::cin >> end;
            write_windows(recorder.complete_through(segment, end));
        } else if (command == 'E') {
            std::int64_t end;
            std::uint64_t source;
            unsigned reason;
            std::cin >> end >> source >> reason;
            write_windows(recorder.terminate_segment(segment, end,
                static_cast<ebc::recording::WindowTermination>(reason)));
            require_write(writer.try_end_segment(segment, source));
        } else throw std::runtime_error("invalid replay command");
        if (!std::cin) throw std::runtime_error("truncated replay command");
    }
    require_write(writer.close());
}

} // namespace

int main(int argc, char **argv) {
    try {
        if (argc < 2 || argc > 3) {
            throw std::runtime_error(
                "usage: scientific_async_writer_demo OUTPUT "
                "[--overload|--abort|--continuous|--replay-windows]");
        }
        const std::string mode = argc == 3 ? argv[2] : "";
        if (mode == "--replay-windows") {
            replay_windows(argv[1]);
            return EXIT_SUCCESS;
        }
        if (!mode.empty() && mode != "--overload" && mode != "--abort" &&
            mode != "--continuous") {
            throw std::runtime_error("unknown asynchronous writer demo mode");
        }
        if (mode == "--overload") {
            ScientificAsyncWriter writer(argv[1], 1280, 720, 1, 1, -1);
            if (writer.try_begin_segment(0, 0, 0, 0) || writer.close()) {
                throw std::runtime_error("overloaded writer published output");
            }
            return EXIT_SUCCESS;
        }
        if (mode == "--abort") {
            ScientificAsyncWriter writer(argv[1], 1280, 720, 4, 1 << 20, -1);
            if (!writer.try_begin_segment(0, 0, 0, 0)) {
                throw std::runtime_error("could not queue abort test segment");
            }
            writer.abort("simulated upstream loss");
            if (writer.close() || writer.error() != "simulated upstream loss") {
                throw std::runtime_error("aborted writer published output");
            }
            return EXIT_SUCCESS;
        }
        if (mode == "--continuous") {
            ScientificAsyncWriter writer(argv[1], 1280, 720, 16, 1 << 20, -1);
            const auto events = block();
            if (!writer.try_begin_segment(0, 0, 0, 0) ||
                !writer.try_block(events) ||
                !writer.try_window_metadata(event_window(events)) ||
                !writer.try_end_segment(0, 4) ||
                !writer.close()) {
                throw std::runtime_error("continuous writer failed: " +
                                         writer.error());
            }
            const auto metrics = writer.metrics();
            if (metrics.written_events != 4 || metrics.accepted_events != 4 ||
                metrics.rejected_events != 0 || !metrics.finalized) {
                throw std::runtime_error("invalid continuous writer metrics");
            }
            return EXIT_SUCCESS;
        }

        ebc::recording::ScientificWriterInitialMetadata metadata;
        metadata.camera_configuration_json = R"({"serial":"async-test"})";
        metadata.filter_configuration_json = R"({"profile":"async-test"})";
        metadata.observation_json = R"({"timing":"synthetic"})";
        ScientificAsyncWriter writer(argv[1], 1280, 720, 16, 1 << 20, -1,
                                     metadata);
        ebc::detection::Candidate candidate;
        candidate.segment = 0;
        candidate.bin_begin_us = 10'000;
        candidate.bin_end_us = 20'000;
        candidate.last_us = 15'000;
        candidate.centroid_x = 914.0;
        candidate.centroid_y = 605.0;
        candidate.supported_events = 2;
        candidate.unique_pixels = 1;
        candidate.profile_revision = 7;

        const auto events = block();
        if (!writer.try_begin_segment(0, 0, 0, 0) ||
            !writer.try_system_receipt(events) ||
            !writer.try_gnss({900'000, 1'800'000'000'000'000'000LL, -1, 1}) ||
            !writer.try_pps({0, 10'000, 1'800'000'000'010'000'000LL,
                             5'000, 999'998, -2, 2}) ||
            !writer.try_candidate(candidate) ||
            !writer.try_window(event_window(events)) ||
            !writer.try_window(empty_window()) ||
            !writer.try_end_segment(0, 4) || !writer.close()) {
            throw std::runtime_error("asynchronous writer failed: " + writer.error());
        }
        const auto metrics = writer.metrics();
        if (metrics.accepted_commands != 8 || metrics.written_events != 2 ||
            metrics.rejected_commands != 0 || !metrics.finalized || metrics.failed) {
            throw std::runtime_error("invalid asynchronous writer metrics");
        }
        return EXIT_SUCCESS;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
