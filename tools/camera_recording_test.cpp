#include <metavision/hal/device/device.h>
#include <metavision/hal/device/device_discovery.h>
#include <metavision/hal/facilities/i_event_decoder.h>
#include <metavision/hal/facilities/i_events_stream.h>
#include <metavision/hal/facilities/i_events_stream_decoder.h>
#include <metavision/hal/utils/raw_file_config.h>
#include <metavision/sdk/base/events/event_cd.h>

#include <atomic>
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
    std::atomic<std::uint64_t> count{0};
    std::atomic<std::int64_t> first{-1};
    std::atomic<std::int64_t> last{-1};

    void clear() {
        count.store(0, std::memory_order_relaxed);
        first.store(-1, std::memory_order_relaxed);
        last.store(-1, std::memory_order_relaxed);
    }

    void observe(const Metavision::EventCD *begin, const Metavision::EventCD *end) {
        if (begin == end) {
            return;
        }
        std::int64_t unset = -1;
        first.compare_exchange_strong(unset, begin->t, std::memory_order_relaxed);
        last.store((end - 1)->t, std::memory_order_relaxed);
        count.fetch_add(static_cast<std::uint64_t>(end - begin),
                        std::memory_order_relaxed);
    }
};

struct Snapshot {
    std::uint64_t count{0};
    std::int64_t first{-1};
    std::int64_t last{-1};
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
                      const Snapshot &expected) {
    Metavision::RawFileConfig config;
    // Scientific replay must explicitly preserve the encoded camera epoch.
    // The HAL default shifts each RAW file to its first EVT timer-high value.
    config.do_time_shifting_ = false;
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

    const Snapshot decoded{stats.count.load(std::memory_order_relaxed),
                           stats.first.load(std::memory_order_relaxed),
                           stats.last.load(std::memory_order_relaxed)};
    std::cout << "verify." << cycle << ".time_shift=preserve\n"
              << "verify." << cycle << ".bytes=" << std::filesystem::file_size(path)
              << '\n'
              << "verify." << cycle << ".events=" << decoded.count << '\n'
              << "verify." << cycle << ".first_camera_us="
              << decoded.first << '\n'
              << "verify." << cycle << ".last_camera_us="
              << decoded.last << '\n';
    if (decoded.count != expected.count || decoded.first != expected.first ||
        decoded.last != expected.last) {
        throw std::runtime_error("RAW replay does not exactly match live decoded events: " +
                                 path.string());
    }
}

} // namespace

int main(int argc, char **argv) {
    try {
        const auto options = parse_options(argc, argv);
        std::vector<std::filesystem::path> paths;
        std::vector<Snapshot> live_snapshots;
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
                stats.clear();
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

                const auto first = stats.first.load(std::memory_order_relaxed);
                const auto last = stats.last.load(std::memory_order_relaxed);
                std::cout << "record." << cycle << ".events="
                          << stats.count.load(std::memory_order_relaxed) << '\n'
                          << "record." << cycle << ".first_camera_us=" << first << '\n'
                          << "record." << cycle << ".last_camera_us=" << last << '\n';
                if (previous_last >= 0 && first >= 0) {
                    std::cout << "record." << cycle
                              << ".timestamp_delta_us=" << (first - previous_last) << '\n'
                              << "record." << cycle
                              << ".timestamp_reset=" << (first < previous_last) << '\n';
                }
                if (stats.count.load(std::memory_order_relaxed) == 0) {
                    throw std::runtime_error("live recording cycle contained no CD events");
                }
                live_snapshots.push_back(
                    {stats.count.load(std::memory_order_relaxed), first, last});
                previous_last = last;
                pump_for(*events, *decoder,
                         std::chrono::milliseconds(options.gap_ms));
            }
            events->stop();
        }

        for (int cycle = 0; cycle < options.cycles; ++cycle) {
            verify_recording(paths[static_cast<std::size_t>(cycle)], cycle,
                             live_snapshots[static_cast<std::size_t>(cycle)]);
        }
        return EXIT_SUCCESS;
    } catch (const std::exception &error) {
        std::cerr << "ebc_camera_recording_test: " << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
