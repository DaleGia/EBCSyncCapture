#include <metavision/hal/device/device.h>
#include <metavision/hal/device/device_discovery.h>
#include <metavision/hal/facilities/i_event_decoder.h>
#include <metavision/hal/facilities/i_events_stream.h>
#include <metavision/hal/facilities/i_events_stream_decoder.h>
#include <metavision/hal/utils/raw_file_config.h>
#include <metavision/hal/utils/raw_file_header.h>
#include <metavision/sdk/base/events/event_cd.h>

#include "recording/event_digest.hpp"
#include "recording/raw_epoch.hpp"
#include <fstream>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

struct Options {
    std::filesystem::path output_directory;
    int cycles{5};
    int record_ms{250};
    int gap_ms{50};
};

int positive_integer(const std::string &value, const char *name) {
    std::size_t consumed = 0;
    const long parsed = std::stol(value, &consumed);
    if (consumed != value.size() || parsed <= 0 ||
        parsed > std::numeric_limits<int>::max()) {
        throw std::invalid_argument(std::string(name) + " must be a positive integer");
    }
    return static_cast<int>(parsed);
}

Options parse_options(int argc, char **argv) {
    if (argc < 2) {
        throw std::invalid_argument(
            "usage: ebc_camera_recording_test OUTPUT_DIRECTORY "
            "[--cycles N] [--record-ms N] [--gap-ms N]");
    }
    Options options;
    options.output_directory = argv[1];
    for (int index = 2; index < argc; ++index) {
        const std::string argument = argv[index];
        if (index + 1 >= argc) {
            throw std::invalid_argument("missing value for " + argument);
        }
        const std::string value = argv[++index];
        if (argument == "--cycles") {
            options.cycles = positive_integer(value, "cycles");
        } else if (argument == "--record-ms") {
            options.record_ms = positive_integer(value, "record-ms");
        } else if (argument == "--gap-ms") {
            options.gap_ms = positive_integer(value, "gap-ms");
        } else {
            throw std::invalid_argument("unknown argument: " + argument);
        }
    }
    if (!std::filesystem::is_directory(options.output_directory)) {
        throw std::invalid_argument("output directory does not exist");
    }
    return options;
}

struct EventStats {
    ebc::recording::EventDigest relative;
    std::int64_t first{-1};
    std::int64_t last{-1};

    void observe(const Metavision::EventCD *begin, const Metavision::EventCD *end) {
        for (auto event = begin; event != end; ++event) {
            if (first < 0) first = event->t;
            last = event->t;
            relative.add(event->t - first, event->x, event->y, event->p);
        }
    }
};

void pump_for(Metavision::I_EventsStream &stream,
              Metavision::I_EventsStreamDecoder &decoder,
              std::chrono::milliseconds duration) {
    const auto deadline = std::chrono::steady_clock::now() + duration;
    while (std::chrono::steady_clock::now() < deadline) {
        const short available = stream.poll_buffer();
        if (available < 0) {
            throw std::runtime_error("event stream ended unexpectedly");
        }
        if (available == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        const auto buffer = stream.get_latest_raw_data();
        decoder.decode(buffer->data(), buffer->data() + buffer->size());
    }
}

std::filesystem::path cycle_path(const Options &options, int cycle) {
    std::ostringstream name;
    name << "recording-cycle-" << std::setfill('0') << std::setw(3) << cycle
         << ".raw";
    return options.output_directory / name.str();
}

void verify_recording(const std::filesystem::path &path, int cycle,
                      const EventStats &expected, bool shift) {
    Metavision::RawFileConfig config;
    // Scientific replay must explicitly preserve the encoded camera epoch.
    // The HAL default shifts each RAW file to its first EVT timer-high value.
    config.do_time_shifting_ = shift;
    config.build_index_ = false;
    auto device = Metavision::DeviceDiscovery::open_raw_file(path.string(), config);
    if (!device) {
        throw std::runtime_error("could not reopen RAW file: " + path.string());
    }
    auto *events = device->get_facility<Metavision::I_EventsStream>();
    auto *decoder = device->get_facility<Metavision::I_EventsStreamDecoder>();
    auto *cd = device->get_facility<Metavision::I_EventDecoder<Metavision::EventCD>>();
    if (!events || !decoder || !cd) {
        throw std::runtime_error("RAW file lacks decoding facilities: " + path.string());
    }

    EventStats stats;
    cd->add_event_buffer_callback(
        [&](const Metavision::EventCD *begin, const Metavision::EventCD *end) {
            stats.observe(begin, end);
        });
    events->start();
    while (true) {
        const short available = events->wait_next_buffer();
        if (available < 0) {
            break;
        }
        if (available == 0) {
            continue;
        }
        const auto buffer = events->get_latest_raw_data();
        decoder->decode(buffer->data(), buffer->data() + buffer->size());
    }
    events->stop();

    const auto offset = expected.first - stats.first;
    if (!shift) {
        std::ifstream input(path, std::ios::binary);
        if (!input) throw std::runtime_error("cannot read RAW encoding");
        const Metavision::RawFileHeader header(input);
        (void)ebc::recording::raw_epoch_offset(header.get_field("format"), expected.first, stats.first);
    }
    std::cout << "verify." << cycle << ".time_shift=" << (shift ? "zero" : "preserve") << '\n'
              << "verify." << cycle << ".file_offset_us=" << offset << '\n'
              << "verify." << cycle << ".events=" << stats.relative.count << '\n'
              << "verify." << cycle << ".first_camera_us=" << stats.first << '\n'
              << "verify." << cycle << ".last_camera_us=" << stats.last << '\n';
    if (stats.relative.count != expected.relative.count ||
        stats.relative.hash != expected.relative.hash ||
        expected.last - stats.last != offset) {
        throw std::runtime_error("RAW replay does not match the live CD sequence: " + path.string());
    }
}

} // namespace

int main(int argc, char **argv) {
    try {
        const auto options = parse_options(argc, argv);
        std::vector<std::filesystem::path> paths;
        std::vector<EventStats> live_snapshots;
        paths.reserve(static_cast<std::size_t>(options.cycles));
        live_snapshots.reserve(static_cast<std::size_t>(options.cycles));
        for (int cycle = 0; cycle < options.cycles; ++cycle) {
            const auto path = cycle_path(options, cycle);
            if (std::filesystem::exists(path)) {
                throw std::runtime_error("refusing to overwrite existing file: " +
                                         path.string());
            }
            paths.push_back(path);
        }

        {
            auto device = Metavision::DeviceDiscovery::open("");
            if (!device) {
                throw std::runtime_error("no camera could be opened");
            }
            auto *events = device->get_facility<Metavision::I_EventsStream>();
            auto *decoder = device->get_facility<Metavision::I_EventsStreamDecoder>();
            auto *cd = device->get_facility<Metavision::I_EventDecoder<Metavision::EventCD>>();
            if (!events || !decoder || !cd) {
                throw std::runtime_error("camera lacks decoding or stream facilities");
            }

            EventStats stats;
            cd->add_event_buffer_callback(
                [&](const Metavision::EventCD *begin, const Metavision::EventCD *end) {
                    stats.observe(begin, end);
                });

            events->start();
            pump_for(*events, *decoder, std::chrono::milliseconds(options.gap_ms));
            std::int64_t previous_last = -1;
            for (int cycle = 0; cycle < options.cycles; ++cycle) {
                stats = {};
                if (!events->log_raw_data(paths[static_cast<std::size_t>(cycle)].string())) {
                    throw std::runtime_error("could not start RAW log: " +
                                             paths[static_cast<std::size_t>(cycle)].string());
                }
                try {
                    pump_for(*events, *decoder,
                             std::chrono::milliseconds(options.record_ms));
                } catch (...) {
                    events->stop_log_raw_data();
                    throw;
                }
                events->stop_log_raw_data();

                const auto first = stats.first;
                const auto last = stats.last;
                std::cout << "record." << cycle << ".events="
                          << stats.relative.count << '\n'
                          << "record." << cycle << ".first_camera_us=" << first << '\n'
                          << "record." << cycle << ".last_camera_us=" << last << '\n';
                if (previous_last >= 0 && first >= 0) {
                    std::cout << "record." << cycle
                              << ".timestamp_delta_us=" << (first - previous_last) << '\n'
                              << "record." << cycle
                              << ".timestamp_reset=" << (first < previous_last) << '\n';
                }
                if (stats.relative.count == 0) {
                    throw std::runtime_error("live recording cycle contained no CD events");
                }
                if (previous_last >= 0 && first < previous_last)
                    throw std::runtime_error("camera timestamp reset between recording windows");
                live_snapshots.push_back(stats);
                previous_last = last;
                pump_for(*events, *decoder,
                         std::chrono::milliseconds(options.gap_ms));
            }
            events->stop();
        }

        for (int cycle = 0; cycle < options.cycles; ++cycle) {
            const auto index = static_cast<std::size_t>(cycle);
            verify_recording(paths[index], cycle, live_snapshots[index], false);
            verify_recording(paths[index], cycle, live_snapshots[index], true);
        }
        return EXIT_SUCCESS;
    } catch (const std::exception &error) {
        std::cerr << "ebc_camera_recording_test: " << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
