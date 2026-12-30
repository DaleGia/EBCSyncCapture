#include "recording/scientific_async_writer.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using ebc::acquisition::BlockMetadata;
using ebc::acquisition::Event;
using ebc::acquisition::EventBlock;

namespace {

std::uint64_t number(const char *text) {
    std::size_t consumed = 0;
    const auto parsed = std::stoull(text, &consumed);
    if (text[consumed] != '\0' || parsed == 0 ||
        parsed > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        throw std::invalid_argument("invalid event count");
    }
    return parsed;
}

int compression(const char *text) {
    std::size_t consumed = 0;
    const auto parsed = std::stoi(text, &consumed);
    if (text[consumed] != '\0' || parsed < -1 || parsed > 9) {
        throw std::invalid_argument("invalid compression level");
    }
    return parsed;
}

} // namespace

int main(int argc, char **argv) {
    try {
        const bool asynchronous = argc == 5 && std::string(argv[4]) == "--async";
        if (argc != 4 && !asynchronous) {
            throw std::runtime_error(
                "usage: scientific_writer_bench OUTPUT EVENT_COUNT COMPRESSION [--async]");
        }
        const auto event_count = number(argv[2]);
        const auto compression_level = compression(argv[3]);
        constexpr std::uint16_t width = 1280;
        constexpr std::uint16_t height = 720;
        const std::uint64_t events_per_callback = asynchronous ? 512 : 65'536;
        constexpr auto benchmark_metadata = R"({"purpose":"synthetic-throughput"})";

        const auto start = std::chrono::steady_clock::now();
        std::unique_ptr<ebc::recording::ScientificAsyncWriter> async;
        std::unique_ptr<ebc::recording::scientific::Writer> sync;
        const auto require_queued = [&](bool submitted) {
            if (!submitted) throw std::runtime_error("benchmark writer: " + async->error());
        };
        if (asynchronous) {
            // Offline producer throttling leaves space for the next complete
            // block and segment markers. Acquisition never uses this wait.
            ebc::recording::ScientificWriterInitialMetadata metadata;
            metadata.observation_json = benchmark_metadata;
            async = std::make_unique<ebc::recording::ScientificAsyncWriter>(
                argv[1], width, height, 4096, 64ULL << 20, compression_level, std::move(metadata));
            require_queued(async->try_begin_segment(0, 0, 0, 0));
        } else {
            sync = std::make_unique<ebc::recording::scientific::Writer>(argv[1], width, height, compression_level);
            sync->set_observation_metadata(benchmark_metadata);
            sync->add_segment(0, 0, 0, 0, event_count);
        }
        std::uint64_t sequence = 0;
        for (std::uint64_t first = 0; first < event_count;
             first += events_per_callback, ++sequence) {
            const auto count = std::min(events_per_callback, event_count - first);
            std::vector<Event> events;
            events.reserve(static_cast<std::size_t>(count));
            for (std::uint64_t offset = 0; offset < count; ++offset) {
                const auto index = first + offset;
                events.push_back(
                    {static_cast<std::int64_t>(index / 10),
                     static_cast<std::uint16_t>((index * 73) % width),
                     static_cast<std::uint16_t>((index * 151) % height),
                     static_cast<std::uint8_t>(index & 1)});
            }
            const auto first_camera_us = events.front().camera_us;
            const auto last_camera_us = events.back().camera_us;
            auto block = std::make_shared<const EventBlock>(
                BlockMetadata{0, sequence, first, first_camera_us, last_camera_us,
                              1'000'000'000 + static_cast<std::int64_t>(sequence),
                              width, height},
                std::move(events));
            if (asynchronous) {
                while (async->metrics().queued_commands >= 2048 && !async->failed())
                    std::this_thread::sleep_for(std::chrono::microseconds(200));
                require_queued(async->try_block(std::move(block)));
            } else {
                sync->append(block);
            }
        }
        if (asynchronous) {
            require_queued(async->try_end_segment(0, event_count));
            require_queued(async->close());
            if (async->metrics().written_events != event_count)
                throw std::runtime_error("benchmark writer finalized with an incorrect event count");
        } else {
            sync->finalize();
        }
        const auto elapsed = std::chrono::duration<double>(
                                 std::chrono::steady_clock::now() - start)
                                 .count();
        const auto bytes = std::filesystem::file_size(argv[1]);
        std::cout << "events=" << event_count << " seconds=" << elapsed
                  << " events_per_second=" << static_cast<double>(event_count) / elapsed
                  << " bytes=" << bytes
                  << " bytes_per_event=" << static_cast<double>(bytes) / event_count
                  << " compression=" << compression_level << '\n';
        return EXIT_SUCCESS;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
