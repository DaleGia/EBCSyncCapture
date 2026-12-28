#include "recording/scientific_writer.hpp"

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
        if (argc != 4) {
            throw std::runtime_error(
                "usage: scientific_writer_bench OUTPUT EVENT_COUNT COMPRESSION");
        }
        const auto event_count = number(argv[2]);
        const auto compression_level = compression(argv[3]);
        constexpr std::uint16_t width = 1280;
        constexpr std::uint16_t height = 720;
        constexpr std::uint64_t events_per_callback = 65'536;

        const auto start = std::chrono::steady_clock::now();
        ebc::recording::scientific::Writer writer(argv[1], width, height,
                                                   compression_level);
        writer.set_observation_metadata(R"({"purpose":"synthetic-throughput"})");
        writer.add_segment(0, 0, 0, 0, event_count);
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
            writer.append(std::make_shared<const EventBlock>(
                BlockMetadata{0, sequence, first, first_camera_us, last_camera_us,
                              1'000'000'000 + static_cast<std::int64_t>(sequence),
                              width, height},
                std::move(events)));
        }
        writer.finalize();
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
