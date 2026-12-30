#include "recording/scientific_writer.hpp"
#include "recording/scientific_async_writer.hpp"
#include "timing/clock_model.hpp"

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

using namespace ebc::acquisition;

namespace {

EventBlockRef block(std::uint64_t segment, std::uint64_t sequence,
                    std::uint64_t source, std::int64_t coverage_begin,
                    std::int64_t coverage_end, std::vector<Event> events) {
    return std::make_shared<const EventBlock>(
        BlockMetadata{segment, sequence, source, coverage_begin, coverage_end,
                      1'000'000'000 + static_cast<std::int64_t>(sequence), 1280, 720},
        std::move(events));
}

void simulated_timing(const char *path) {
    using namespace ebc::timing;
    ebc::recording::ScientificAsyncWriter writer(path, 1280, 720, 64, 1 << 20, -1);
    SessionTimeline timeline;
    PpsClockModel clock;
    PpsAssociator associator;
    constexpr std::int64_t epoch = 1'800'000'000'000'000'123LL;
    constexpr std::int64_t tick = 1'000'010;
    const auto check = [&](bool ok) {
        if (!ok) throw std::runtime_error("simulated PPS recording failed: " + writer.error());
    };
    const auto anchor = [&](std::uint64_t segment, std::int64_t camera, std::int64_t index) {
        const auto monotonic = 1'000'000'000LL * (1 + index);
        const auto edge = clock.observe_rising_edge(camera);
        check(edge.accepted && associator.observe_rising_edge(camera, monotonic));
        const auto utc = epoch + index * 1'000'000'000LL;
        const auto associated = associator.associate({utc / kNsPerSecond, utc % kNsPerSecond,
                                                       monotonic + 250'000'000, 5'000, true, monotonic});
        check(associated.anchor.has_value());
        const auto &a = *associated.anchor;
        check(clock.add_anchor(a.camera_us, a.utc_ns, a.uncertainty_ns));
        check(writer.try_external_trigger(static_cast<std::int64_t>(segment), camera, 0, 1, monotonic));
        check(writer.try_pps({segment, a.camera_us, a.utc_ns, a.uncertainty_ns,
                              edge.interval_us.value_or(0), edge.jitter_us.value_or(0), 1}));
        return a.utc_ns;
    };
    const auto sample = [&](std::uint64_t source, std::int64_t time, std::int64_t mono,
                            std::int64_t host, std::int64_t utc) {
        const auto position = timeline.observe_block(source, 1, time, time, mono, host);
        const auto segment = position.segment;
        if (position.new_segment) {
            const auto &s = timeline.segments().back();
            check(writer.try_begin_segment(segment, s.camera_origin_us, s.session_origin_us, source));
        }
        auto event = std::make_shared<const EventBlock>(BlockMetadata{segment, source, source,
            time, time, mono, 1280, 720, host}, std::vector<Event>{{time, 0, 719, 1}});
        check(writer.try_block(event) && writer.try_system_receipt(event));
        const auto receipt = timeline.receipts().back();
        std::cout << segment << ',' << time << ',' << timeline.session_time_us(segment, time)
                  << ',' << *timeline.estimate_host_utc_ns(receipt, time) << ',' << utc << '\n';
    };
    sample(0, 100, 1'000'000'000, epoch, epoch);
    anchor(0, 100, 0);
    anchor(0, 100 + tick, 1);
    anchor(0, 100 + 2 * tick, 2);
    const auto midpoint = 100 + 2 * tick + tick / 2;
    const auto predicted = clock.estimate(midpoint);
    if (!predicted.utc_ns) throw std::runtime_error("PPS model did not lock");
    sample(1, midpoint, 3'500'000'000, epoch + 2'520'000'000, *predicted.utc_ns);
    const auto last_utc = anchor(0, 100 + 3 * tick, 3);
    sample(2, 100 + 3 * tick, 4'000'000'000, epoch + 3'020'000'000, last_utc);
    check(writer.try_end_segment(0, 3));
    clock.start_segment(1);
    associator.start_segment(1);
    check(!clock.estimate(5).utc_ns);
    sample(3, 5, 5'000'000'000, epoch + 4'020'000'000, epoch + 4'000'000'000);
    anchor(1, 5, 4);
    sample(4, 6, 5'000'001'000, epoch + 4'020'001'000, -1);
    check(writer.try_end_segment(1, 5) && writer.close());
}

} // namespace

int main(int argc, char **argv) {
    try {
        if (argc < 2 || argc > 3) {
            throw std::runtime_error(
                "usage: scientific_writer_demo OUTPUT "
                "[--leave-partial|--leave-open-segment]");
        }
        const std::string mode = argc == 3 ? argv[2] : "";
        if (mode == "--timing-model") {
            simulated_timing(argv[1]);
            return EXIT_SUCCESS;
        }
        if (!mode.empty() && mode != "--leave-partial" &&
            mode != "--leave-open-segment" && mode != "--publication-collision") {
            throw std::runtime_error("unknown scientific writer demo mode");
        }
        ebc::recording::scientific::Writer writer(argv[1], 1280, 720, 1, 65'536);
        writer.set_camera_configuration(
            R"({"serial":"synthetic","bias_codes":{"0":"bias_diff_on"}})");
        writer.set_filter_configuration(R"({"profile":"roundtrip"})");
        writer.set_observation_metadata(R"({"observer":"automated-test"})");
        writer.add_camera_configuration(
            0, 0, R"({"serial":"synthetic","bias_diff_on":42})");
        writer.add_filter_configuration(0, 1, R"({"profile":"roundtrip"})");
        writer.add_segment(0, 0, 0, 0, 12);
        constexpr std::int64_t epoch = 1'800'000'000'000'000'000LL;
        writer.add_pps(0, 0, epoch, 5'000, 0, 0, 1);
        writer.add_pps(0, 1'000'000, epoch + 1'000'000'000LL, 5'000,
                       1'000'000, 0, 2);
        writer.add_system_receipt(0, 0, 4, 65'536, 10'000'000'000LL,
                                  epoch + 65'536'000LL);
        writer.add_gnss(9'999'000'000LL, epoch, 25'000'000, 3,
                        -31'950'000'000LL, 115'860'000'000LL, 20'000);
        writer.add_bias(0, 0, 42, 41, 2, 0);
        writer.add_statistics(70'000, 6, 6, 6, 500, 750, 4096, 0);
        writer.add_candidate(0, 70'000, 914, 605, 80, 24, 10'000, 1);
        writer.add_event_range(0, 0, 90'000, 0, 12);
        writer.add_trigger_window(0, 0, 90'000, 90'000, 0, 12,
                                  1 | 16, 0, 1);
        const auto sliced = block(0, 0, 0, 0, 65'536,
                                  {{0, 0, 0, 0},
                                   {0, 1279, 719, 1},
                                   {65'535, 10, 20, 1},
                                   {65'536, 11, 21, 0}});
        writer.append(sliced);
        writer.add_external_trigger(-1, 0, 0, 1, 100);
        writer.add_external_trigger(0, 65'535, 2, 1, 101);
        writer.add_external_trigger(0, 65'536, 2, 0, 102);
        writer.add_external_trigger(0, 65'536, 2, 0, 102);
        writer.append(block(0, 1, 10, 70'000, 70'000,
                            {{70'000, 914, 605, 1}, {70'000, 914, 605, 0}}));
        writer.append_empty_coverage(0, 12, 80'000, 90'000);
        writer.begin_segment(1, 5, 100'000, 12);
        writer.append(block(1, 0, 12, 5, 10,
                            {{5, 1, 2, 0}, {10, 3, 4, 1}}));
        writer.add_external_trigger(1, 5, 1, 1, 103);
        if (mode != "--leave-open-segment") {
            writer.end_segment(1, 14);
        }
        if (mode == "--leave-partial") {
            return EXIT_SUCCESS;
        }
        if (mode == "--publication-collision") std::filesystem::create_directory(argv[1]);
        writer.finalize();
        return EXIT_SUCCESS;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
