#include "detection/spatiotemporal.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <vector>

namespace {

std::uint64_t next_random(std::uint64_t &state) {
    state ^= state >> 12;
    state ^= state << 25;
    state ^= state >> 27;
    return state * 0x2545f4914f6cdd1dULL;
}

struct Result {
    double throughput_mev_s{0.0};
    double maximum_consume_ms{0.0};
    std::uint64_t supported{0};
    std::uint64_t candidates{0};
};

Result run(std::uint64_t event_count, std::uint64_t input_rate) {
    ebc::detection::Profile profile;
    profile.id = "benchmark-night";
    profile.maximum_supported_events_per_bin = event_count;
    std::uint64_t candidate_count = 0;
    ebc::detection::SpatiotemporalDetector detector(
        profile, [&](const auto &) { ++candidate_count; });
    constexpr std::size_t block_events = 8192;
    std::uint64_t random_state = 0x45424353594e43ULL;
    std::uint64_t first_index = 0;
    std::uint64_t sequence = 0;
    double maximum_consume_ms = 0.0;
    const auto started = std::chrono::steady_clock::now();
    while (first_index < event_count) {
        const auto count = static_cast<std::size_t>(
            std::min<std::uint64_t>(block_events, event_count - first_index));
        std::vector<ebc::acquisition::Event> events;
        events.reserve(count);
        for (std::size_t index = 0; index < count; ++index) {
            const auto source = first_index + index;
            const auto random = next_random(random_state);
            events.push_back({static_cast<std::int64_t>(source * 1'000'000 / input_rate),
                              static_cast<std::uint16_t>(random % 1280),
                              static_cast<std::uint16_t>((random >> 16) % 720),
                              static_cast<std::uint8_t>((random >> 32) & 1)});
        }
        const auto first_time = events.front().camera_us;
        const auto last_time = events.back().camera_us;
        auto block = std::make_shared<const ebc::acquisition::EventBlock>(
            ebc::acquisition::BlockMetadata{0, sequence++, first_index, first_time,
                                            last_time, 1'000'000'000 + first_time * 1000,
                                            1280, 720},
            std::move(events));
        const auto consume_started = std::chrono::steady_clock::now();
        detector.consume(block);
        maximum_consume_ms = std::max(
            maximum_consume_ms,
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - consume_started).count());
        first_index += count;
    }
    const auto flush_started = std::chrono::steady_clock::now();
    detector.flush();
    maximum_consume_ms = std::max(maximum_consume_ms,
        std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - flush_started).count());
    const auto elapsed = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - started).count();
    return {static_cast<double>(event_count) / elapsed / 1e6,
            maximum_consume_ms, detector.metrics().supported_events,
            candidate_count};
}

} // namespace

int main(int argc, char **argv) {
    try {
        std::uint64_t events = 2'000'000;
        if (argc >= 2) {
            events = std::stoull(argv[1]);
        }
        if (argc > 3) throw std::invalid_argument("usage: ebc_detection_bench [events-per-rate [rate-mev-s]]");
        const std::optional<std::uint64_t> selected_rate = argc == 3
            ? std::optional<std::uint64_t>(std::stoull(argv[2])) : std::nullopt;
        if (selected_rate && *selected_rate != 1 && *selected_rate != 5 &&
            *selected_rate != 10 && *selected_rate != 20)
            throw std::invalid_argument("rate-mev-s must be 1, 5, 10 or 20");
        if (events < 1 || events > 100'000'000) {
            throw std::invalid_argument("events-per-rate outside safe benchmark bounds");
        }
        std::cout << "synthetic_input_mev_s\tevents\tprocessing_mev_s"
                     "\tmax_consume_ms\tsupported\tcandidates\n";
        for (const std::uint64_t input_rate : {1'000'000ULL, 5'000'000ULL,
                                               10'000'000ULL, 20'000'000ULL}) {
            if (selected_rate && input_rate != *selected_rate * 1'000'000) continue;
            const auto result = run(events, input_rate);
            std::cout << input_rate / 1e6 << '\t' << events << '\t'
                      << std::fixed << std::setprecision(3)
                      << result.throughput_mev_s << '\t'
                      << result.maximum_consume_ms << '\t' << result.supported
                      << '\t' << result.candidates << '\n';
        }
        return EXIT_SUCCESS;
    } catch (const std::exception &error) {
        std::cerr << "ebc_detection_bench: " << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
