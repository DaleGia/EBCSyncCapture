#include <metavision/hal/device/device.h>
#include <metavision/hal/device/device_discovery.h>
#include <metavision/hal/facilities/i_event_decoder.h>
#include <metavision/hal/facilities/i_events_stream.h>
#include <metavision/hal/facilities/i_events_stream_decoder.h>
#include <metavision/hal/facilities/i_geometry.h>
#include <metavision/hal/facilities/i_ll_biases.h>
#include <metavision/hal/facilities/i_monitoring.h>
#include <metavision/hal/facilities/i_hw_identification.h>
#include <metavision/sdk/base/events/event_cd.h>

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

volatile std::sig_atomic_t interrupted = 0;

void handle_signal(int) {
    interrupted = 1;
}

struct Options {
    std::string bias;
    std::optional<int> center;
    int offset{10};
    int settle_ms{500};
    int settle_bin_ms{100};
    int measure_ms{1000};
    int warmup_ms{250};
    bool confirm_writes{false};
    bool baseline_only{false};
    bool upper_first{false};
};

int positive_integer(const std::string &value, const char *name) {
    std::size_t consumed = 0;
    const long parsed = std::stol(value, &consumed);
    if (consumed != value.size() || parsed <= 0 || parsed > std::numeric_limits<int>::max()) {
        throw std::invalid_argument(std::string(name) + " must be a positive integer");
    }
    return static_cast<int>(parsed);
}

Options parse_options(int argc, char **argv) {
    Options options;
    for (int index = 1; index < argc; ++index) {
        const std::string argument = argv[index];
        if (argument == "--confirm-writes") {
            options.confirm_writes = true;
            continue;
        }
        if (argument == "--baseline-only") {
            options.baseline_only = true;
            continue;
        }
        if (argument == "--upper-first") {
            options.upper_first = true;
            continue;
        }
        if (argument == "--help") {
            std::cout
                << "Usage: ebc_camera_bias_sweep --bias bias_diff_on|bias_diff_off "
                   "--confirm-writes [--offset N] [--settle-ms N] "
                   "[--settle-bin-ms N] [--measure-ms N] [--warmup-ms N] [--upper-first] [--center N]\n"
                   "Use --baseline-only to measure the current settings without writes.\n"
                   "\n"
                   "Runs a conservative, continuously streamed contrast-bias sweep. Values are\n"
                   "restricted to the camera-reported recommended range. --center selects an\n"
                   "absolute working value instead of the original bias for bracket measurements.\n"
                   "Every original bias is restored and verified before a successful exit.\n"
                   "Without --confirm-writes, settings are read-only.\n";
            std::exit(0);
        }
        if (index + 1 >= argc) {
            throw std::invalid_argument("missing value for " + argument);
        }
        const std::string value = argv[++index];
        if (argument == "--bias") {
            options.bias = value;
        } else if (argument == "--center") {
            std::size_t consumed = 0;
            const int center = std::stoi(value, &consumed);
            if (consumed != value.size()) throw std::invalid_argument("center must be an integer");
            options.center = center;
        } else if (argument == "--offset") {
            options.offset = positive_integer(value, "offset");
        } else if (argument == "--settle-ms") {
            options.settle_ms = positive_integer(value, "settle-ms");
        } else if (argument == "--settle-bin-ms") {
            options.settle_bin_ms = positive_integer(value, "settle-bin-ms");
        } else if (argument == "--measure-ms") {
            options.measure_ms = positive_integer(value, "measure-ms");
        } else if (argument == "--warmup-ms") {
            options.warmup_ms = positive_integer(value, "warmup-ms");
        } else {
            throw std::invalid_argument("unknown argument: " + argument);
        }
    }
    if (options.bias != "bias_diff_on" && options.bias != "bias_diff_off") {
        throw std::invalid_argument("--bias must be bias_diff_on or bias_diff_off");
    }
    if (options.settle_bin_ms > options.settle_ms) {
        throw std::invalid_argument("settle-bin-ms cannot exceed settle-ms");
    }
    if (options.baseline_only && options.center) {
        throw std::invalid_argument("--center changes the bracket value and cannot be used with --baseline-only");
    }
    return options;
}

class BiasRestoreGuard {
public:
    BiasRestoreGuard(Metavision::I_LL_Biases &biases, std::map<std::string, int> originals) :
        biases_(biases), originals_(std::move(originals)) {}

    BiasRestoreGuard(const BiasRestoreGuard &) = delete;
    BiasRestoreGuard &operator=(const BiasRestoreGuard &) = delete;

    ~BiasRestoreGuard() {
        if (!restored_) {
            restore_best_effort();
        }
    }

    void restore_and_verify() {
        std::vector<std::string> failures;
        for (const auto &item : originals_) {
            if (biases_.get(item.first) != item.second && !biases_.set(item.first, item.second)) {
                failures.push_back(item.first + ":set_failed");
                continue;
            }
            const int readback = biases_.get(item.first);
            std::cout << "restore." << item.first << ".expected=" << item.second << '\n'
                      << "restore." << item.first << ".readback=" << readback << '\n';
            if (readback != item.second) {
                failures.push_back(item.first + ":readback=" + std::to_string(readback));
            }
        }
        if (!failures.empty()) {
            std::string message = "could not verify restoration of all original biases";
            for (const auto &failure : failures) {
                message += " " + failure;
            }
            throw std::runtime_error(message);
        }
        restored_ = true;
        std::cout << "restore.verified=1\n";
    }

private:
    void restore_best_effort() noexcept {
        bool success = true;
        for (const auto &item : originals_) {
            try {
                if (biases_.get(item.first) != item.second)
                    success = biases_.set(item.first, item.second) && success;
                success = (biases_.get(item.first) == item.second) && success;
            } catch (...) {
                success = false;
            }
        }
        std::cerr << "restore.best_effort=" << (success ? "verified" : "FAILED") << '\n';
    }

    Metavision::I_LL_Biases &biases_;
    std::map<std::string, int> originals_;
    bool restored_{false};
};

struct EventStats {
    explicit EventStats(int width, int height) :
        width(width), height(height), occupied(static_cast<std::size_t>(width * height), 0),
        grid(16U * 9U, 0) {}

    void reset() {
        enabled = false;
        on = 0;
        off = 0;
        first_camera_us = -1;
        last_camera_us = -1;
        std::fill(occupied.begin(), occupied.end(), 0);
        std::fill(grid.begin(), grid.end(), 0);
    }

    void observe(const Metavision::EventCD *begin, const Metavision::EventCD *end) {
        if (!enabled || begin == end) {
            return;
        }
        if (first_camera_us < 0) {
            first_camera_us = begin->t;
        }
        last_camera_us = (end - 1)->t;
        for (auto event = begin; event != end; ++event) {
            if (event->p) {
                ++on;
            } else {
                ++off;
            }
            if (event->x < width && event->y < height) {
                occupied[static_cast<std::size_t>(event->y * width + event->x)] = 1;
                const int gx = std::min(15, static_cast<int>(event->x) * 16 / width);
                const int gy = std::min(8, static_cast<int>(event->y) * 9 / height);
                ++grid[static_cast<std::size_t>(gy * 16 + gx)];
            }
        }
    }

    std::uint64_t active_pixels() const {
        return static_cast<std::uint64_t>(
            std::count(occupied.begin(), occupied.end(), static_cast<std::uint8_t>(1)));
    }

    std::uint64_t busiest_grid_cell() const {
        return *std::max_element(grid.begin(), grid.end());
    }

    int width;
    int height;
    bool enabled{false};
    std::uint64_t on{0};
    std::uint64_t off{0};
    std::int64_t first_camera_us{-1};
    std::int64_t last_camera_us{-1};
    std::vector<std::uint8_t> occupied;
    std::vector<std::uint64_t> grid;
};

void pump_for(Metavision::I_EventsStream &stream, Metavision::I_EventsStreamDecoder &decoder,
              std::chrono::milliseconds duration) {
    const auto deadline = std::chrono::steady_clock::now() + duration;
    while (std::chrono::steady_clock::now() < deadline) {
        if (interrupted != 0) {
            throw std::runtime_error("interrupted");
        }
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

void set_and_verify(Metavision::I_LL_Biases &biases, const std::string &name, int value) {
    if (biases.get(name) != value && !biases.set(name, value)) {
        throw std::runtime_error("camera rejected " + name + "=" + std::to_string(value));
    }
    const int readback = biases.get(name);
    if (readback != value) {
        throw std::runtime_error(name + " readback mismatch: requested " + std::to_string(value) +
                                 ", got " + std::to_string(readback));
    }
}

template <typename Read>
void telemetry(const std::string &key, Read read) {
    try {
        const auto value = read();
        std::cout << key << '=' << value << '\n';
    } catch (const std::exception &) {
        std::cout << key << "=unavailable\n";
    }
}

} // namespace

int main(int argc, char **argv) {
    try {
        const Options options = parse_options(argc, argv);
        auto device = Metavision::DeviceDiscovery::open("");
        if (!device) {
            throw std::runtime_error("no camera could be opened");
        }
        auto *biases = device->get_facility<Metavision::I_LL_Biases>();
        auto *geometry = device->get_facility<Metavision::I_Geometry>();
        auto *stream = device->get_facility<Metavision::I_EventsStream>();
        auto *decoder = device->get_facility<Metavision::I_EventsStreamDecoder>();
        auto *cd = device->get_facility<Metavision::I_EventDecoder<Metavision::EventCD>>();
        auto *monitor = device->get_facility<Metavision::I_Monitoring>();
        if (!biases || !geometry || !stream || !decoder || !cd) {
            throw std::runtime_error("camera lacks a required bias, geometry, stream, or decoder facility");
        }

        const auto originals = biases->get_all_biases();
        if (auto *id = device->get_facility<Metavision::I_HW_Identification>())
            std::cout << "sweep.serial=" << id->get_serial() << '\n';
        std::cout << "sweep.monitoring_available=" << static_cast<bool>(monitor) << '\n';
        for (const auto &item : originals) {
            std::cout << "original." << item.first << '=' << item.second << '\n';
        }
        const auto original_it = originals.find(options.bias);
        if (original_it == originals.end()) {
            throw std::runtime_error("camera does not report requested bias " + options.bias);
        }
        Metavision::LL_Bias_Info info;
        if (!biases->get_bias_info(options.bias, info) || !info.is_modifiable()) {
            throw std::runtime_error("requested bias is not reported as modifiable");
        }
        const auto recommended = info.get_bias_recommended_range();
        std::cout << "sweep.bias=" << options.bias << '\n'
                  << "sweep.original=" << original_it->second << '\n'
                  << "sweep.recommended_min=" << recommended.first << '\n'
                  << "sweep.recommended_max=" << recommended.second << '\n';

        if (!options.confirm_writes && !options.baseline_only) {
            std::cout << "sweep.performed=0\nsweep.reason=--confirm-writes-not-supplied\n";
            return 2;
        }

        const int original = original_it->second;
        const int center = options.center.value_or(original);
        if (!options.baseline_only && (center < recommended.first || center > recommended.second)) {
            throw std::invalid_argument("sweep center is outside the camera-reported recommended range");
        }
        std::cout << "sweep.center=" << center << '\n';
        const auto lower_candidate = static_cast<std::int64_t>(center) - options.offset;
        const auto upper_candidate = static_cast<std::int64_t>(center) + options.offset;
        const int lower = static_cast<int>(
            std::max<std::int64_t>(recommended.first, lower_candidate));
        const int upper = static_cast<int>(
            std::min<std::int64_t>(recommended.second, upper_candidate));
        if (!options.baseline_only && (lower == center || upper == center)) {
            throw std::runtime_error("offset does not provide test points on both sides of the sweep center");
        }
        // Bracket every changed measurement with a baseline and visit both directions.
        const auto first_step = options.upper_first ? upper : lower;
        const auto second_step = options.upper_first ? lower : upper;
        const auto sequence = options.baseline_only ? std::vector<int>{original} :
            std::vector<int>{center, first_step, center, second_step, center,
                             second_step, center, first_step, center};

        std::optional<BiasRestoreGuard> restore;
        if (!options.baseline_only) restore.emplace(*biases, originals);
        EventStats stats(geometry->get_width(), geometry->get_height());
        cd->add_event_buffer_callback(
            [&](const Metavision::EventCD *begin, const Metavision::EventCD *end) {
                stats.observe(begin, end);
            });
        std::signal(SIGINT, handle_signal);
        std::signal(SIGTERM, handle_signal);

        stream->start();
        try {
            pump_for(*stream, *decoder, std::chrono::milliseconds(options.warmup_ms));
            std::cout << std::fixed << std::setprecision(3);
            for (std::size_t index = 0; index < sequence.size(); ++index) {
                const auto prefix = "sample." + std::to_string(index);
                if (monitor) telemetry(prefix + ".temperature_before_c",
                                       [&] { return monitor->get_temperature(); });
                if (!options.baseline_only) set_and_verify(*biases, options.bias, sequence[index]);
                int settle_remaining = options.settle_ms;
                std::size_t settle_index = 0;
                while (settle_remaining > 0) {
                    const int bin_ms = std::min(options.settle_bin_ms, settle_remaining);
                    stats.reset();
                    const auto settle_started = std::chrono::steady_clock::now();
                    stats.enabled = true;
                    pump_for(*stream, *decoder, std::chrono::milliseconds(bin_ms));
                    stats.enabled = false;
                    const double settle_seconds = std::chrono::duration<double>(
                        std::chrono::steady_clock::now() - settle_started).count();
                    const std::uint64_t settle_total = stats.on + stats.off;
                    std::cout << "settle." << index << '.' << settle_index
                              << ".host_duration_s=" << settle_seconds << '\n'
                              << "settle." << index << '.' << settle_index
                              << ".on_rate_eps=" << (stats.on / settle_seconds) << '\n'
                              << "settle." << index << '.' << settle_index
                              << ".off_rate_eps=" << (stats.off / settle_seconds) << '\n'
                              << "settle." << index << '.' << settle_index
                              << ".total_rate_eps=" << (settle_total / settle_seconds) << '\n'
                              << "settle." << index << '.' << settle_index
                              << ".busiest_16x9_cell_events=" << stats.busiest_grid_cell() << '\n';
                    settle_remaining -= bin_ms;
                    ++settle_index;
                }

                stats.reset();
                const auto started = std::chrono::steady_clock::now();
                stats.enabled = true;
                pump_for(*stream, *decoder, std::chrono::milliseconds(options.measure_ms));
                stats.enabled = false;
                const auto ended = std::chrono::steady_clock::now();
                const double seconds = std::chrono::duration<double>(ended - started).count();
                const std::uint64_t total = stats.on + stats.off;
                std::cout << "sample." << index << ".requested=" << sequence[index] << '\n'
                          << "sample." << index << ".readback=" << biases->get(options.bias) << '\n'
                          << "sample." << index << ".host_duration_s=" << seconds << '\n'
                          << "sample." << index << ".first_camera_us=" << stats.first_camera_us << '\n'
                          << "sample." << index << ".last_camera_us=" << stats.last_camera_us << '\n'
                          << "sample." << index << ".on_events=" << stats.on << '\n'
                          << "sample." << index << ".off_events=" << stats.off << '\n'
                          << "sample." << index << ".total_events=" << total << '\n'
                          << "sample." << index << ".on_rate_eps=" << (stats.on / seconds) << '\n'
                          << "sample." << index << ".off_rate_eps=" << (stats.off / seconds) << '\n'
                          << "sample." << index << ".total_rate_eps=" << (total / seconds) << '\n'
                          << "sample." << index << ".active_pixels=" << stats.active_pixels() << '\n'
                          << "sample." << index << ".busiest_16x9_cell_events="
                          << stats.busiest_grid_cell() << '\n';
                if (monitor) {
                    telemetry(prefix + ".temperature_after_c", [&] { return monitor->get_temperature(); });
                    telemetry(prefix + ".illumination_lux", [&] { return monitor->get_illumination(); });
                }
            }
            stream->stop();
        } catch (...) {
            stream->stop();
            throw;
        }
        if (restore) restore->restore_and_verify();
        else if (biases->get_all_biases() != originals)
            throw std::runtime_error("camera bias readback changed during read-only baseline");
        std::cout << "sweep.performed=1\nsweep.baseline_only=" << options.baseline_only
                  << "\nsweep.stream_restarted=0\n";
        return 0;
    } catch (const std::exception &error) {
        std::cerr << "ebc_camera_bias_sweep: " << error.what() << '\n';
        return 1;
    }
}
