#include "recording/scientific_writer.hpp"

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

} // namespace

int main(int argc, char **argv) {
    try {
        if (argc < 2 || argc > 3) {
            throw std::runtime_error(
                "usage: scientific_writer_demo OUTPUT "
                "[--leave-partial|--leave-open-segment]");
        }
        const std::string mode = argc == 3 ? argv[2] : "";
        if (!mode.empty() && mode != "--leave-partial" &&
            mode != "--leave-open-segment") {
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
        writer.append_slice(sliced, 0, 2, 0, 65'536);
        writer.append_slice(sliced, 2, 4, 0, 65'536);
        writer.append(block(0, 1, 10, 70'000, 70'000,
                            {{70'000, 914, 605, 1}, {70'000, 914, 605, 0}}));
        writer.append_empty_coverage(0, 12, 80'000, 90'000);
        writer.begin_segment(1, 5, 100'000, 12);
        writer.append(block(1, 0, 12, 5, 10,
                            {{5, 1, 2, 0}, {10, 3, 4, 1}}));
        if (mode != "--leave-open-segment") {
            writer.end_segment(1, 14);
        }
        if (mode == "--leave-partial") {
            return EXIT_SUCCESS;
        }
        writer.finalize();
        return EXIT_SUCCESS;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
