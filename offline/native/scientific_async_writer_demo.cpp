#include "recording/scientific_async_writer.hpp"
#include "profiles/live_profiles.hpp"

#include <chrono>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>
#include <linux/magic.h>
#include <sys/vfs.h>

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

void replay_detection(const char *output, std::size_t profile_index) {
    std::int64_t pre, post;
    if (!(std::cin >> pre >> post)) throw std::runtime_error("missing detection fixture configuration");
    const std::size_t maximum_ring_bytes = profile_index == 2 ? 512 * 1024 : 64 << 20;
    const std::int64_t history_us = profile_index == 2 ? 180'000 : 2'000'000;
    auto profile = ebc::profiles::defaults().at(profile_index);
    profile.pre_trigger_us = pre;
    profile.post_trigger_us = post;
    ebc::profiles::LiveProfiles profiles(profile, 1280, 720, history_us);
    ScientificAsyncWriter writer(output, 1280, 720, 4096, 8 << 20, 1);
    const auto check = [&](bool accepted) {
        if (!accepted) throw std::runtime_error("detection replay writer: " + writer.error());
    };
    std::int64_t newest_camera_us = 0, max_decision_lag_us = 0, max_callback_ns = 0;
    std::int64_t max_confirmation_lag_us = 0;
    std::set<std::uint64_t> confirmed;
    ebc::processing::LiveSciencePipeline pipeline(history_us, maximum_ring_bytes,
        profile.detector, pre, post,
        [&](auto, const auto &candidate) { check(writer.try_candidate(candidate)); },
        [&](auto &&window) { check(writer.try_window(std::move(window))); },
        [&](const auto &first) { check(writer.try_begin_segment(first->metadata().segment,
            first->first_camera_us(), first->metadata().segment * 100'000'000,
            first->metadata().first_event_index)); },
        [&](auto segment, auto end) { check(writer.try_end_segment(segment, end)); },
        [&](auto segment, auto boundary, auto source, auto time, auto serialized_end) {
            return profiles.apply_at(segment, boundary, source, time, serialized_end,
                [&](auto revision) { check(writer.try_profile_revision(std::move(revision))); });
        }, profile_index == 2, [&](const auto &track) {
            if (track.termination == ebc::detection::TrackTermination::Active) {
                max_decision_lag_us = std::max(max_decision_lag_us, newest_camera_us - track.last_camera_us);
                if (confirmed.insert(track.id).second)
                    max_confirmation_lag_us = std::max(max_confirmation_lag_us, newest_camera_us - track.first_camera_us);
            }
            check(writer.try_meteor_track(track));
        }, {}, ebc::profiles::lunar_confirmation(profile),
        [&](const auto &flash) {
            if (flash.confirmed) {
                max_decision_lag_us = std::max(max_decision_lag_us, flash.trigger_available_us - flash.onset_us);
                max_confirmation_lag_us = std::max(max_confirmation_lag_us,
                                                   flash.confirmation_available_us - flash.onset_us);
            }
            check(writer.try_lunar_flash(flash));
        });

    std::uint64_t source_count = 0;
    BlockMetadata meta;
    while (std::cin >> meta.segment >> meta.sequence >> meta.software_coverage_begin_us >>
           meta.software_coverage_end_us) {
        std::size_t count;
        if (!(std::cin >> count) || count == 0 || count > 8192)
            throw std::runtime_error("invalid detection fixture block size");
        meta.first_event_index = source_count;
        meta.sensor_width = 1280;
        meta.sensor_height = 720;
        std::vector<Event> events(count);
        for (auto &event : events) {
            unsigned polarity;
            if (!(std::cin >> event.camera_us >> event.x >> event.y >> polarity) || polarity > 1)
                throw std::runtime_error("invalid detection fixture event");
            event.polarity = static_cast<std::uint8_t>(polarity);
        }
        source_count += count;
        newest_camera_us = events.back().camera_us;
        const auto start = std::chrono::steady_clock::now();
        pipeline.consume(std::make_shared<const EventBlock>(meta, std::move(events)));
        max_callback_ns = std::max(max_callback_ns, static_cast<std::int64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()));
    }
    pipeline.finish();
    check(writer.close());
    const auto ring = pipeline.ring_metrics();
    if (ring.rejected_events) throw std::runtime_error("detection replay rejected original events");
    std::cout << "{\"input_events\":" << source_count << ",\"peak_ring_bytes\":" << ring.high_water_bytes
              << ",\"peak_writer_queue_bytes\":" << writer.metrics().high_water_bytes
              << ",\"max_callback_ns\":" << max_callback_ns << ",\"max_decision_lag_us\":"
              << max_decision_lag_us << ",\"max_confirmation_lag_us\":" << max_confirmation_lag_us << "}\n";
}

void disk_full(const std::filesystem::path &root) {
    struct statfs fs{};
    if (::statfs(root.c_str(), &fs) != 0 || fs.f_type != TMPFS_MAGIC ||
        static_cast<std::uint64_t>(fs.f_blocks) * fs.f_bsize > 8 * 1024 * 1024 ||
        !std::filesystem::is_empty(root))
        throw std::invalid_argument("disk-full test requires an empty private tmpfs of at most 8 MiB");
    const auto output = root / "enospc.h5";
    ScientificAsyncWriter writer(output, 1280, 720, 4096, 96 << 20, -1);
    if (!writer.try_begin_segment(0, 0, 0, 0)) throw std::runtime_error(writer.error());
    // Model a concurrent process filling the recording filesystem. The normal
    // writer's free-space check must fail closed before sending more data to
    // HDF5, whose chunk cache cannot reliably recover from an ENOSPC write.
    const auto filler = root / "filler";
    const int fd = ::open(filler.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) throw std::runtime_error("cannot open bounded disk filler");
    const std::array<char, 4096> zeros{};
    int failure = 0;
    for (std::size_t bytes = 0; bytes < 8 * 1024 * 1024; bytes += zeros.size()) {
        if (::write(fd, zeros.data(), zeros.size()) < 0) { failure = errno; break; }
    }
    ::close(fd);
    if (failure != ENOSPC || ::statfs(root.c_str(), &fs) != 0 || fs.f_bavail * fs.f_bsize > 256 * 1024)
        throw std::runtime_error("disk filler did not exhaust the private filesystem");
    std::uint64_t source = 0;
    constexpr std::uint64_t block_count = 400;
    constexpr std::uint64_t block_size = 4096;
    for (std::uint64_t sequence = 0; sequence < block_count; ++sequence) {
        const auto begin = static_cast<std::int64_t>(source);
        const auto end = begin + block_size - 1;
        std::vector<Event> events;
        events.reserve(block_size);
        for (std::uint64_t i = 0; i < block_size; ++i)
            events.push_back({begin + static_cast<std::int64_t>(i), static_cast<std::uint16_t>(i % 1280),
                              static_cast<std::uint16_t>(i % 720), static_cast<std::uint8_t>(i % 2)});
        if (!writer.try_block(std::make_shared<const EventBlock>(BlockMetadata{0, sequence, source,
            begin, static_cast<std::int64_t>(end), 0, 1280, 720}, std::move(events)))) break;
        source += block_size;
    }
    if (source == block_count * block_size) writer.try_end_segment(0, source);
    const auto closed = writer.close();
    // The cleanup reserve is released to persist the failure audit, so
    // measure exhaustion before the recording fails rather than after close.
    if (closed || writer.error().find("insufficient free space") == std::string::npos ||
        std::filesystem::exists(output) || !std::filesystem::exists(output.string() + ".partial"))
        throw std::runtime_error("expected real HDF5 ENOSPC and an unpublished partial file: " + writer.error());
}

} // namespace

int main(int argc, char **argv) {
    try {
        if (argc < 2 || argc > 3) {
            throw std::runtime_error(
                "usage: scientific_async_writer_demo OUTPUT "
                "[--overload|--abort|--continuous|--replay-windows|--replay-meteors]");
        }
        const std::string mode = argc == 3 ? argv[2] : "";
        if (mode == "--receipt-batches") {
            ScientificAsyncWriter writer(argv[1], 1280, 720, 12, 1 << 20, -1, {},
                                         std::chrono::milliseconds(150));
            const auto first = block();
            if (!writer.try_begin_segment(0, 0, 0, 0) ||
                !writer.try_system_receipt(first) ||
                !writer.try_window(event_window(first))) {
                throw std::runtime_error("could not queue the first receipt and window");
            }
            for (std::uint64_t i = 0; i < 129; ++i) {
                const auto camera_us = 31'000 + static_cast<std::int64_t>(i);
                const auto monotonic_ns = 1'001'000 + static_cast<std::int64_t>(i) * 1000;
                const auto utc_ns = 1'800'000'000'030'001'000LL +
                    static_cast<std::int64_t>(i) * 1000 + (i >= 64 ? 500'000'000 : 0);
                const auto events = std::make_shared<const EventBlock>(
                    BlockMetadata{0, i + 1, i + 4, camera_us, camera_us, monotonic_ns, 1280, 720, utc_ns},
                    std::vector<Event>{{camera_us, 1, 2, 0}});
                if (!writer.try_system_receipt(events))
                    throw std::runtime_error("could not queue a burst of timing receipts: " + writer.error());
                if (i == 31 && !writer.try_external_trigger(0, camera_us, 0, 1, monotonic_ns))
                    throw std::runtime_error("could not interleave a trigger with timing receipts");
            }
            if (!writer.try_end_segment(0, 133) || !writer.close())
                throw std::runtime_error("could not finalize the receipt test: " + writer.error());
            const auto metrics = writer.metrics();
            if (metrics.accepted_commands != 134 || metrics.rejected_commands || metrics.written_events != 2)
                throw std::runtime_error("incorrect receipt test command accounting");
            return EXIT_SUCCESS;
        }
        if (mode == "--disk-full") {
            disk_full(argv[1]);
            return EXIT_SUCCESS;
        }
        if (mode == "--replay-windows") {
            replay_windows(argv[1]);
            return EXIT_SUCCESS;
        }
        if (mode == "--replay-meteors" || mode == "--replay-lunar-night" || mode == "--replay-lunar-day") {
            replay_detection(argv[1], mode == "--replay-meteors" ? 2 :
                                       (mode == "--replay-lunar-day" ? 1 : 0));
            return EXIT_SUCCESS;
        }
        if (!mode.empty() && mode != "--overload" && mode != "--abort" &&
            mode != "--continuous") {
            throw std::runtime_error("unknown asynchronous writer demo mode");
        }
        if (mode == "--overload") {
            ScientificAsyncWriter writer(argv[1], 1280, 720, 1, 1, -1);
            if (writer.try_block(block(), true) || writer.close()) {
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
                !writer.try_block(events, true) ||
                !writer.try_window_metadata(event_window(events)) ||
                !writer.try_end_segment(0, 4) ||
                !writer.close()) {
                throw std::runtime_error("continuous writer failed: " +
                                         writer.error());
            }
            const auto metrics = writer.metrics();
            if (metrics.written_events != 4 || metrics.accepted_events != 4 ||
                metrics.accepted_commands != 4 ||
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
