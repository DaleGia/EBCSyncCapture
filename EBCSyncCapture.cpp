/**
 * @file EBCSyncCapture.c
 * Copyright (c) 2023 Dale Giancono All rights reserved.
 *
 * @brief
 * TODO add me
 */
/*****************************************************************************/
/*INLCUDES                                                                   */
/*****************************************************************************/
#include <metavision/sdk/driver/camera.h>
#include <metavision/sdk/driver/biases.h>
#include <metavision/sdk/core/algorithms/periodic_frame_generation_algorithm.h>
#include <metavision/hal/facilities/i_ll_biases.h>
#include <metavision/hal/facilities/i_monitoring.h>
#include <metavision/hal/facilities/i_trigger_in.h>
#include <metavision/hal/facilities/i_roi.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <csignal>
#include <cstddef>
#include <ctime>
#include <filesystem>
#include <functional>
#include <future>
#include <iostream>
#include <mutex>
#include <optional>
#include <string>
#include <cstdlib>
#include <iomanip>
#include <limits>
#include <map>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <vector>

#include "EBCSyncCapture.hpp"
#include "PPSSync.hpp"
#include "GNSS.hpp"
#include "acquisition/bounded_queue.hpp"
#include "acquisition/decoded_source.hpp"
#include "acquisition/ring_buffer.hpp"
#include "bias/live_config.hpp"
#include "bias/diagnostic_log.hpp"
#include "timing/pps_epoch_input.hpp"
#include <ctime>
#include <unistd.h>
#include <metavision/hal/facilities/i_hw_identification.h>
#include <metavision/hal/facilities/i_geometry.h>
#include <metavision/hal/utils/raw_file_header.h>
#include "processing/live_science.hpp"
#include "profiles/live_profiles.hpp"
#include "recording/scientific_async_writer.hpp"
#include "recording/raw_validation.hpp"
#include "recording/window_audit.hpp"

namespace {

volatile std::sig_atomic_t shutdown_requested = 0;
constexpr std::array manual_bias_names{"bias_diff_on", "bias_diff_off", "bias_fo", "bias_hpf", "bias_refr"};

void request_shutdown(int) {
    shutdown_requested = 1;
}

void write_status_line(const std::string &line) {
    static std::mutex status_log_mutex;
    const std::lock_guard<std::mutex> guard(status_log_mutex);
    std::cerr << (line + '\n');
}

std::string camera_firmware(Metavision::Camera &camera) {
    const auto &sdk_version = camera.get_camera_configuration().firmware_version;
    if (!sdk_version.empty()) return sdk_version;
    const auto *identification = camera.get_device().get_facility<Metavision::I_HW_Identification>();
    if (!identification) return {};
    try {
        if (identification->get_integrator() != "IDS Imaging Development Systems GmbH") return {};
        // The IDS plugin reports its device firmware in HAL system information.
        const auto info = identification->get_system_info();
        const auto version = info.find("UE-39B0XCP Release Version");
        return version == info.end() ? std::string{} : version->second;
    } catch (const std::exception &error) {
        std::cerr << "Camera firmware readback unavailable: " << error.what() << '\n';
        return {};
    }
}

struct ApplicationOptions {
    std::chrono::milliseconds auto_exit{0};
    bool start_preview{false};
    bool headless{false};
    bool validation_replay_fault{false};
    bool start_detection{false};
    std::optional<std::filesystem::path> scientific_hdf5;
    bool continuous_hdf5{false};
    std::optional<int> hdf5_compression;
    std::optional<std::filesystem::path> raw_recording_root;
    std::uintmax_t raw_reserve_bytes{1ULL << 30};
    std::chrono::milliseconds raw_cycle{0};
    std::optional<std::chrono::milliseconds> raw_gap;
    ebc::recording::ObservationMetadata observing_metadata;
    std::optional<std::filesystem::path> detection_profile;
    ebc::performance::LiveConfig performance;
    bool performance_explicit{false};
    int validation_ui_delay_ms{0};
    std::chrono::milliseconds validation_hdf5_cycle{0};
    bool validation_reconnect{false};
    bool validation_pps{false};
    std::optional<std::filesystem::path> validation_replay;
    std::optional<std::filesystem::path> validation_camera_raw;
    std::optional<std::filesystem::path> recovery_audit;
    bool use_recording_settings{false};
    std::optional<std::filesystem::path> bias_calibration;
    std::optional<std::filesystem::path> pid_log;
    std::optional<std::filesystem::path> pps_epoch_fifo;
    ebc::bias::Mode bias_mode{ebc::bias::Mode::Manual};
    ebc::performance::ValidationStalls validation_stalls;
};

ApplicationOptions parse_options(int argc, char **argv) {
    ApplicationOptions options;
    bool have_auto_exit = false;
    for (int index = 1; index < argc; ++index) {
        const std::string argument = argv[index];
        if (argument == "--validation-science-stall-ms" || argument == "--validation-writer-stall-ms") {
            if (index + 1 >= argc) throw std::invalid_argument("missing validation stall duration");
            const std::string value = argv[++index];
            if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos)
                throw std::invalid_argument("validation stall must be an integer in 1..2000 ms");
            const auto duration = std::stoll(value);
            if (duration < 1 || duration > 2000)
                throw std::invalid_argument("validation stall must be in 1..2000 ms");
            auto &stall = argument == "--validation-science-stall-ms"
                ? options.validation_stalls.science : options.validation_stalls.writer;
            if (stall.count()) throw std::invalid_argument("duplicate validation stall option");
            stall = std::chrono::milliseconds(duration);
            continue;
        }
        if (argument == "--bias-calibration" || argument == "--bias-mode" || argument == "--pid-log") {
            if (index + 1 >= argc) throw std::invalid_argument("missing bias option value");
            const std::string value = argv[++index];
            if (argument == "--bias-calibration") options.bias_calibration = value;
            else if (argument == "--pid-log") options.pid_log = value;
            else if (value == "manual") options.bias_mode = ebc::bias::Mode::Manual;
            else if (value == "locked") options.bias_mode = ebc::bias::Mode::Locked;
            else if (value == "auto-tune") options.bias_mode = ebc::bias::Mode::AutoTune;
            else if (value == "auto-track") options.bias_mode = ebc::bias::Mode::AutoTrack;
            else throw std::invalid_argument("bias mode must be manual, locked, auto-tune or auto-track");
            continue;
        }
        if (argument == "--pps-epoch-fifo") {
            if (options.pps_epoch_fifo || index + 1 >= argc)
                throw std::invalid_argument("--pps-epoch-fifo requires one input path");
            options.pps_epoch_fifo = argv[++index];
            continue;
        }
        if (argument == "--record-from-settings") {
            options.use_recording_settings = true;
            continue;
        }
        if (argument == "--validation-replay-fault") {
            if (options.validation_replay_fault) throw std::invalid_argument("duplicate --validation-replay-fault");
            options.validation_replay_fault = true;
            continue;
        }
        if (argument == "--recovery-audit") {
            if (options.recovery_audit || index + 1 >= argc)
                throw std::invalid_argument("--recovery-audit requires one new output path");
            options.recovery_audit = std::filesystem::absolute(argv[++index]);
            continue;
        }
        if (argument == "--validation-camera-raw") {
            if (options.validation_camera_raw || index + 1 >= argc)
                throw std::invalid_argument("--validation-camera-raw requires one RAW file");
            options.validation_camera_raw = std::filesystem::absolute(argv[++index]);
            continue;
        }
        if (argument == "--validation-replay") {
            if (options.validation_replay || index + 1 >= argc)
                throw std::invalid_argument("--validation-replay requires one RAW file");
            options.validation_replay = argv[++index];
            continue;
        }
        if (argument == "--validation-pps") {
            options.validation_pps = true;
            continue;
        }
        if (argument == "--validation-reconnect") {
            options.validation_reconnect = true;
            continue;
        }
        if (argument == "--validation-hdf5-cycle-ms") {
            if (index + 1 >= argc) throw std::invalid_argument("missing HDF5 cycle interval");
            const std::string value = argv[++index];
            if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos)
                throw std::invalid_argument("HDF5 cycle interval must be an integer");
            const auto interval = std::stoll(value);
            if (interval < 400 || interval > 12000)
                throw std::invalid_argument("HDF5 cycle interval must be between 400 and 12000 ms");
            options.validation_hdf5_cycle = std::chrono::milliseconds(interval);
            continue;
        }
        if (argument == "--validation-ui-delay-ms") {
            if (index + 1 >= argc) throw std::invalid_argument("missing GUI validation delay");
            const std::string value = argv[++index];
            if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos)
                throw std::invalid_argument("GUI validation delay must be an integer");
            const auto number = std::stoll(value);
            if (number < 1 || number > 300) throw std::invalid_argument("GUI validation delay is 1..300 ms");
            options.validation_ui_delay_ms = static_cast<int>(number);
            continue;
        }
        if (argument == "--performance-config") {
            if (index + 1 >= argc)
                throw std::invalid_argument("--performance-config requires a JSON file");
            const std::filesystem::path path = argv[++index];
            std::ifstream input(path);
            if (!input) throw std::runtime_error("cannot open performance configuration " + path.string());
            options.performance_explicit = true;
            const auto config = nlohmann::json::parse(input);
            if (!config.is_object()) throw std::invalid_argument("performance configuration must be a JSON object");
            for (const auto &entry : config.items()) {
                const auto &value = entry.value();
                if (entry.key() == "policy") {
                    if (value == "preserve") options.performance.policy = ebc::performance::OverloadPolicy::Preserve;
                    else if (value == "realtime") options.performance.policy = ebc::performance::OverloadPolicy::Realtime;
                    else throw std::invalid_argument("performance policy must be preserve or realtime");
                } else if (entry.key() == "lag_threshold_us") {
                    if (!value.is_array() || value.size() != 3)
                        throw std::invalid_argument("lag_threshold_us requires three values");
                    options.performance.monitor.lag_threshold_us = value.get<std::array<std::int64_t, 3>>();
                } else if (entry.key() == "queue_threshold") {
                    if (!value.is_array() || value.size() != 3)
                        throw std::invalid_argument("queue_threshold requires three values");
                    options.performance.monitor.queue_threshold = value.get<std::array<double, 3>>();
                } else if (entry.key() == "recovery_samples") {
                    if (!value.is_number_integer() || value.get<std::int64_t>() < 1 ||
                        value.get<std::int64_t>() > 1000)
                        throw std::invalid_argument("recovery_samples must be in 1..1000");
                    options.performance.monitor.recovery_samples = value.get<std::size_t>();
                } else if (entry.key() == "report_interval_ms") {
                    if (!value.is_number_integer() || value.get<std::int64_t>() < 1000 ||
                        value.get<std::int64_t>() > 60000)
                        throw std::invalid_argument("report_interval_ms must be in 1000..60000");
                    options.performance.report_interval = std::chrono::milliseconds(value.get<std::int64_t>());
                } else {
                    throw std::invalid_argument("unknown performance option " + entry.key());
                }
            }
            const ebc::performance::Monitor checked_config(options.performance.monitor);
            continue;
        }
        if (argument == "--hdf5-compression") {
            if (options.hdf5_compression || index + 1 >= argc)
                throw std::invalid_argument("--hdf5-compression requires one value: none or 0..9");
            const std::string value = argv[++index];
            if (value == "none") options.hdf5_compression = -1;
            else if (value.size() == 1 && value[0] >= '0' && value[0] <= '9')
                options.hdf5_compression = value[0] - '0';
            else throw std::invalid_argument("--hdf5-compression must be none or 0..9");
            continue;
        }
        if (argument == "--detection-profile") {
            if (options.detection_profile || index + 1 >= argc)
                throw std::invalid_argument("--detection-profile requires one JSON file");
            options.detection_profile = argv[++index];
            options.start_detection = true;
            continue;
        }
        if (argument == "--target" || argument == "--telescope" || argument == "--filter") {
            if (index + 1 >= argc) throw std::invalid_argument("missing observing metadata value");
            const std::string value = argv[++index];
            if (argument == "--target") options.observing_metadata.target = value;
            if (argument == "--telescope") options.observing_metadata.telescope = value;
            if (argument == "--filter") options.observing_metadata.filter = value;
            continue;
        }
        if (argument == "--raw-reserve-bytes" || argument == "--raw-cycle-ms" || argument == "--raw-gap-ms") {
            if (index + 1 >= argc) throw std::invalid_argument("missing RAW option value");
            const std::string value = argv[++index];
            if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos)
                throw std::invalid_argument("RAW option must be a nonnegative integer");
            const auto number = std::stoull(value);
            if (argument == "--raw-reserve-bytes") options.raw_reserve_bytes = number;
            else if (argument == "--raw-cycle-ms") {
                if (number < 100 || number > 60'000) throw std::invalid_argument("RAW cycle must be 100..60000 ms");
                options.raw_cycle = std::chrono::milliseconds(number);
            } else {
                if (number > 60'000) throw std::invalid_argument("RAW gap must be 0..60000 ms");
                options.raw_gap = std::chrono::milliseconds(number);
            }
            continue;
        }
        if (argument == "--headless") {
            if (options.headless) throw std::invalid_argument("duplicate --headless");
            options.headless = true;
            continue;
        }
        if (argument == "--start-preview") {
            if (options.start_preview) {
                throw std::invalid_argument("--start-preview was specified more than once");
            }
            options.start_preview = true;
            continue;
        }
        if (argument == "--start-detection") {
            if (options.start_detection) {
                throw std::invalid_argument("--start-detection was specified more than once");
            }
            options.start_detection = true;
            continue;
        }
        if (argument == "--scientific-hdf5") {
            if (options.scientific_hdf5 || index + 1 >= argc) {
                throw std::invalid_argument(
                    "--scientific-hdf5 requires one unique output path");
            }
            const std::filesystem::path path = argv[++index];
            if (path.empty()) {
                throw std::invalid_argument(
                    "--scientific-hdf5 requires a non-empty output path");
            }
            options.scientific_hdf5 = path;
            options.start_detection = true;
            continue;
        }
        if (argument == "--continuous-hdf5") {
            if (options.scientific_hdf5 || index + 1 >= argc) {
                throw std::invalid_argument(
                    "--continuous-hdf5 requires one unique output path and "
                    "cannot be combined with --scientific-hdf5");
            }
            const std::filesystem::path path = argv[++index];
            if (path.empty()) {
                throw std::invalid_argument(
                    "--continuous-hdf5 requires a non-empty output path");
            }
            options.scientific_hdf5 = path;
            options.continuous_hdf5 = true;
            continue;
        }
        if (argument == "--raw-recording-root") {
            if (options.raw_recording_root || index + 1 >= argc) {
                throw std::invalid_argument(
                    "--raw-recording-root requires one existing directory");
            }
            const std::filesystem::path path = argv[++index];
            if (!std::filesystem::is_directory(path)) {
                throw std::invalid_argument(
                    "--raw-recording-root must be an existing directory");
            }
            options.raw_recording_root = std::filesystem::absolute(path);
            continue;
        }
        if (argument != "--auto-exit-ms" || have_auto_exit || index + 1 >= argc) {
            throw std::invalid_argument(
                "usage: EBCSyncCapture [--headless] [--start-preview] [--start-detection] "
                "[--detection-profile PROFILE.json] "
                "[--scientific-hdf5 UNIQUE_OUTPUT.h5] "
                "[--continuous-hdf5 UNIQUE_OUTPUT.h5] "
                "[--hdf5-compression none|0..9] [--performance-config CONFIG.json] "
                "[--raw-recording-root EXISTING_DIRECTORY] "
                "[--raw-reserve-bytes BYTES] [--raw-cycle-ms INTERVAL] [--raw-gap-ms INTERVAL] "
                "[--target NAME] [--telescope NAME] [--filter NAME] "
                "[--bias-mode manual|locked|auto-tune|auto-track] [--bias-calibration FILE.json] "
                "[--pid-log FILE.csv] [--pps-epoch-fifo PATH] [--record-from-settings] "
                "[--auto-exit-ms POSITIVE_INTEGER]");
        }
        const std::string value = argv[++index];
        std::size_t consumed = 0;
        const auto milliseconds = std::stoll(value, &consumed);
        if (consumed != value.size() || milliseconds <= 0 ||
            milliseconds > 86'400'000) {
            throw std::invalid_argument(
                "--auto-exit-ms must be between 1 and 86400000");
        }
        options.auto_exit = std::chrono::milliseconds{milliseconds};
        have_auto_exit = true;
    }
    if (options.validation_camera_raw &&
        (options.validation_replay || options.bias_calibration || options.bias_mode != ebc::bias::Mode::Manual ||
         options.pps_epoch_fifo || !options.auto_exit.count() || options.auto_exit > std::chrono::seconds(30) ||
         !std::filesystem::is_regular_file(*options.validation_camera_raw) ||
         std::filesystem::file_size(*options.validation_camera_raw) > (16ULL << 20)))
        throw std::invalid_argument("--validation-camera-raw requires a RAW file up to 16 MiB, Manual bias and bounded auto-exit");
    if (options.validation_replay && options.recovery_audit)
        throw std::invalid_argument("--recovery-audit is not available in the PID-only replay fixture");
    if (options.validation_replay_fault && !options.validation_replay)
        throw std::invalid_argument("--validation-replay-fault requires --validation-replay");
    if (options.validation_replay &&
        (!options.continuous_hdf5 || !options.pid_log || options.raw_recording_root ||
         options.validation_pps || options.validation_reconnect || options.pps_epoch_fifo ||
         options.start_preview || options.start_detection || options.bias_calibration ||
         options.auto_exit.count() < 1000 || options.auto_exit.count() > 10000))
        throw std::invalid_argument("validation replay requires continuous HDF5, a PID log, and a bounded auto-exit");
    if (options.validation_pps &&
        (!options.scientific_hdf5 || options.raw_recording_root || options.pps_epoch_fifo ||
         options.auto_exit.count() < 8500 || options.auto_exit.count() > 30000))
        throw std::invalid_argument("simulated PPS requires HDF5 alone and an auto-exit of 8.5–30 seconds");
    if (options.validation_reconnect &&
        (!options.raw_recording_root || !options.scientific_hdf5 || options.raw_cycle.count() ||
         options.validation_hdf5_cycle.count() || options.auto_exit.count() < 5000 ||
         options.auto_exit.count() > 30000))
        throw std::invalid_argument("reconnect validation requires RAW, HDF5 and an auto-exit of 5–30 seconds");
    if (options.validation_hdf5_cycle.count() &&
        (!options.raw_recording_root || options.raw_cycle.count() || options.scientific_hdf5 ||
         options.auto_exit.count() < 2500 || options.auto_exit.count() > 120000))
        throw std::invalid_argument("HDF5 cycling requires simultaneous RAW and an auto-exit of 2.5–120 seconds");
    if (options.raw_cycle.count() && (!options.raw_recording_root || options.auto_exit.count() == 0))
        throw std::invalid_argument("RAW cycling requires --raw-recording-root and --auto-exit-ms");
    if (options.raw_gap && !options.raw_cycle.count())
        throw std::invalid_argument("--raw-gap-ms requires --raw-cycle-ms");
    if (options.hdf5_compression && !options.scientific_hdf5 && !options.use_recording_settings)
        throw std::invalid_argument("--hdf5-compression requires an HDF5 recording mode");
    if ((options.validation_stalls.science.count() || options.validation_stalls.writer.count() ||
         options.validation_ui_delay_ms) &&
        (options.auto_exit.count() == 0 || options.auto_exit.count() > 30'000))
        throw std::invalid_argument("validation stalls require --auto-exit-ms up to 30000");
    if (options.validation_stalls.writer.count() && !options.scientific_hdf5)
        throw std::invalid_argument("writer stall requires a scientific HDF5 recording mode");
    if (ebc::bias::requires_calibration(options.bias_mode) && !options.bias_calibration)
        throw std::invalid_argument("automatic bias mode requires a verified camera calibration");
    if (options.use_recording_settings && (options.scientific_hdf5 || options.raw_recording_root))
        throw std::invalid_argument("--record-from-settings cannot be combined with explicit recording destinations");
    return options;
}

void apply_recording_settings(ApplicationOptions &options,
                              const ebc::profiles::ApplicationSettings &settings) {
    if (!options.use_recording_settings) return;
    if (!settings.error.empty()) throw std::invalid_argument(settings.error);
    if (settings.launch_recording_mode == 0) {
        options.start_preview = true;
        return;
    }
    const std::filesystem::path root = settings.raw_directory;
    if (root.empty() || !std::filesystem::is_directory(root))
        throw std::invalid_argument("select an output directory before arming the saved recording mode");
    if (settings.launch_recording_mode == 1 || settings.launch_recording_mode == 4)
        options.raw_recording_root = root;
    if (settings.launch_recording_mode >= 2) {
        const auto started = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        options.scientific_hdf5 = root / ("EBC-" + std::to_string(started) + ".h5");
        options.continuous_hdf5 = settings.launch_recording_mode == 2;
        if (!options.hdf5_compression) options.hdf5_compression = settings.compression;
    }
}

std::filesystem::path default_pid_log(std::int64_t started_ns) {
    std::filesystem::path state;
    if (const auto *xdg = std::getenv("XDG_STATE_HOME"); xdg && *xdg) state = xdg;
    else if (const auto *home = std::getenv("HOME"); home && *home)
        state = std::filesystem::path(home) / ".local" / "state";
    else state = std::filesystem::current_path();
    const auto directory = state / "EBCSyncCapture";
    std::filesystem::create_directories(directory);
    return directory / ("pid-" + std::to_string(started_ns) + "-" + std::to_string(::getpid()) + ".csv");
}

class LiveProcessing final {
public:
    static constexpr std::size_t preview_queue_blocks = 256;
    // At 20 MEv/s with full 512-event blocks, allow about 210 ms of
    // detection backlog. Queued blocks still share the fixed event pool.
    static constexpr std::size_t science_queue_blocks = 8192;
    static constexpr std::size_t default_writer_queue_commands = 4096;
    static constexpr std::size_t preview_queue_bytes = 128ULL * 1024 * 1024;
    static constexpr std::size_t science_queue_bytes = 512ULL * 1024 * 1024;
    static constexpr std::int64_t required_history_us = 2'000'000;
    static constexpr std::size_t event_pool_bytes = 1024ULL * 1024 * 1024;
    static constexpr std::size_t events_per_slot = 512;
    // Leave room for new callbacks while history and off-ring pins are resident.
    static constexpr std::size_t ring_bytes = 768ULL * 1024 * 1024;
    static constexpr std::size_t writer_queue_bytes = 512ULL * 1024 * 1024;

    using TriggerObserver =
        std::function<void(const ebc::detection::Candidate &, std::int64_t, std::int64_t)>;
    using Writer = ebc::recording::ScientificAsyncWriter;
    using WriterMetrics = ebc::recording::ScientificWriterMetrics;
    enum class RecordingPhase { Idle, Starting, Recording, Finalizing, Complete, Failed };
    struct RecordingStatus {
        RecordingPhase phase{RecordingPhase::Idle};
        std::filesystem::path path;
        std::string error;
    };

    void start_dark_survey(ebc::detection::HotPixelCalibration configuration) {
        std::lock_guard<std::mutex> lock(dark_mutex_);
        dark_survey_.emplace(std::move(configuration));
        dark_losses_ = input_losses();
        dark_from_ns_ = monotonic_now_ns();
        dark_success_ = false;
        dark_status_ = "Waiting for dark events (30 seconds of camera time)";
        dark_running_.store(true);
    }

    void cancel_dark_survey(const std::string &reason) {
        if (!dark_running_.load()) return;
        std::lock_guard<std::mutex> lock(dark_mutex_);
        if (!dark_survey_) return;
        dark_survey_.reset();
        dark_status_ = reason;
        dark_running_.store(false);
    }

    bool dark_running() const { return dark_running_.load(); }
    std::pair<std::string, bool> dark_status() {
        std::lock_guard<std::mutex> lock(dark_mutex_);
        return {dark_status_, dark_success_};
    }

    LiveProcessing(std::uint16_t width, std::uint16_t height,
                   Metavision::PeriodicFrameGenerationAlgorithm &frame_generator,
                   std::atomic<bool> &preview_enabled, bool detection_enabled,
                   const std::optional<std::filesystem::path> &scientific_output,
                   bool scientific_continuous, int hdf5_compression,
                   ebc::performance::LiveConfig performance,
                   ebc::performance::ValidationStalls validation_stalls,
                   ebc::bias::LiveController *bias,
                   ebc::recording::ScientificWriterInitialMetadata
                       scientific_metadata,
                   std::function<void(std::uint64_t)> timing_segment_sink,
                   std::function<void()> raw_gap_sink,
                   std::function<void(const ebc::acquisition::EventBlockRef &)>
                       observation_audit_sink,
                   ebc::profiles::LiveProfiles &profiles,
                   std::function<void(const ebc::recording::ProfileRevision &)> profile_audit_sink,
                   bool measure_work = false, TriggerObserver trigger_observer = {},
                   const std::optional<std::filesystem::path> &recovery_audit = {})
        : frame_generator_(frame_generator), preview_enabled_(preview_enabled),
          pool_(event_pool_bytes, events_per_slot),
          preview_queue_(preview_queue_blocks, preview_queue_bytes),
          science_queue_(science_queue_blocks, science_queue_bytes),
          ring_(required_history_us, ring_bytes),
          scientific_continuous_(scientific_continuous),
          detection_enabled_(detection_enabled || recovery_audit.has_value()),
          width_(width), height_(height), scientific_metadata_(scientific_metadata),
          performance_config_(performance),
          overload_policy_(performance.policy),
          bias_(bias),
          science_test_stall_(validation_stalls.science),
          timing_segment_sink_(std::move(timing_segment_sink)),
          raw_gap_sink_(std::move(raw_gap_sink)),
          observation_audit_sink_(std::move(observation_audit_sink)),
          profiles_(profiles), profile_audit_sink_(std::move(profile_audit_sink)),
          measure_work_(measure_work), trigger_observer_(std::move(trigger_observer)),
          writer_queue_commands_(validation_stalls.writer_command_limit
              ? validation_stalls.writer_command_limit : default_writer_queue_commands),
          validation_lunar_history_limit_(validation_stalls.lunar_history_event_limit),
          window_audit_(recovery_audit ? std::make_unique<ebc::recording::WindowAudit>(*recovery_audit) : nullptr),
          scientific_writer_(scientific_output
                                 ? std::make_shared<Writer>(
                                       *scientific_output, width, height, writer_queue_commands_,
                                       writer_queue_bytes, hdf5_compression,
                                       std::move(scientific_metadata), validation_stalls.writer)
                                 : nullptr),
          science_pipeline_((detection_enabled_ ||
                             (scientific_writer_ && !scientific_continuous_))
                                ? make_science_pipeline()
                                : nullptr),
          monitor_(performance.monitor),
          source_(width, height, [this](const ebc::acquisition::EventBlockRef &block) {
              begin_callback_segment(block->metadata(), block->first_camera_us());
              if (observation_audit_sink_) {
                  observation_audit_sink_(block);
              }
              segment_span_us_.store(block->last_camera_us() - trigger_segment_origin_us_,
                                     std::memory_order_relaxed);
              if (bias_) bias_->observe(block);
              if (science_queue_.try_push(block) != ebc::acquisition::PushResult::Accepted && bias_)
                  bias_->transient();
              if (preview_enabled_.load(std::memory_order_relaxed) &&
                  !preview_shed_.load(std::memory_order_relaxed)) {
                  preview_queue_.try_push(block);
              }
              monitor_.observe(
                  ebc::performance::Stage::Received,
                  {block->metadata().segment, block->last_camera_us(),
                   block->metadata().receipt_monotonic_ns,
                   block->end_event_index()});
          }, &pool_, [this](const ebc::acquisition::PoolLoss &gap) {
              begin_callback_segment(gap.metadata, gap.first_camera_us);
              pool_losses_.record(gap.metadata, gap.event_count, gap.first_camera_us,
                                  gap.last_camera_us, ebc::acquisition::RejectionReason::PoolExhausted);
              if (raw_gap_sink_) raw_gap_sink_();
              if (bias_) bias_->transient();
              segment_span_us_.store(gap.last_camera_us - trigger_segment_origin_us_,
                                     std::memory_order_relaxed);
              monitor_.observe(ebc::performance::Stage::Received,
                  {gap.metadata.segment, gap.last_camera_us, gap.metadata.receipt_monotonic_ns,
                   gap.metadata.first_event_index + gap.event_count});
          }) {
        publish_pipeline();
        if (scientific_output) publish_scientific(*scientific_output);
        science_worker_ = std::thread([this] { science_loop(); });
        try {
            preview_worker_ = std::thread([this] { preview_loop(); });
        } catch (...) {
            science_queue_.close();
            science_worker_.join();
            throw;
        }
    }

    LiveProcessing(const LiveProcessing &) = delete;
    LiveProcessing &operator=(const LiveProcessing &) = delete;

    ~LiveProcessing() { stop(); }

    void submit(const Metavision::EventCD *begin, const Metavision::EventCD *end) noexcept {
        const auto started = monotonic_now_ns();
        const auto utc_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        submit_with_receipt(begin, end, started, utc_ns);
        const auto elapsed = monotonic_now_ns() - started;
        ++callback_count_;
        callback_total_ns_ += elapsed;
        callback_max_ns_ = std::max(callback_max_ns_, elapsed);
        auto bucket = std::size_t{0};
        while (bucket + 1 < callback_latency_.size() && elapsed > (1LL << bucket) * 1000)
            ++bucket;
        ++callback_latency_[bucket];
    }

    void submit_with_receipt(const Metavision::EventCD *begin, const Metavision::EventCD *end,
                             std::int64_t monotonic_ns, std::int64_t utc_ns) noexcept {
        try {
            source_.submit(begin, end, monotonic_ns, utc_ns, [](const Metavision::EventCD &event) {
                return ebc::acquisition::Event{event.t, event.x, event.y,
                                               static_cast<std::uint8_t>(event.p)};
            });
        } catch (const std::exception &error) {
            callback_failures_.fetch_add(1, std::memory_order_relaxed);
            std::lock_guard<std::mutex> guard(error_mutex_);
            last_error_ = error.what();
        }
    }

    void prepare_new_stream() {
        source_.begin_new_stream();
        trigger_segment_hint_ = -1;
        trigger_segment_origin_us_ = 0;
        last_external_trigger_us_ = -1;
        segment_span_us_.store(0);
        heartbeat_ns_.store(-1);
    }

    void resume_scientific_controls() {
        std::lock_guard<std::mutex> lock(scientific_mutex_);
        scientific_transport_error_.clear();
    }

    void stream_heartbeat() noexcept {
        heartbeat_ns_.store(monotonic_now_ns(), std::memory_order_relaxed);
        if (bias_) bias_->heartbeat();
    }

    struct RawStatus {
        std::shared_ptr<ebc::recording::RawAsyncWriter> writer;
        std::uint64_t session{0};
        bool failed{false};
    };

    void start_performance(std::function<RawStatus()> raw,
                           std::function<std::uint64_t()> missed_pps) {
        performance_worker_ = std::thread([this, raw = std::move(raw), missed_pps = std::move(missed_pps)] {
            const auto start = monotonic_now_ns();
            while (!stopped_.load()) {
                try {
                    update_performance(raw(), missed_pps(), start);
                } catch (const std::exception &exception) {
                    std::cerr << "Performance monitor error " << exception.what() << '\n';
                }
                std::unique_lock<std::mutex> guard(performance_mutex_);
                performance_wake_.wait_for(guard, std::chrono::milliseconds(200),
                                           [this] { return stopped_.load(); });
            }
        });
    }

    ebc::performance::LiveSnapshot performance() {
        std::lock_guard<std::mutex> guard(performance_mutex_);
        return performance_snapshot_;
    }

    bool start_scientific(const std::filesystem::path &path, bool continuous, int compression) {
        const auto boundary = source_.snapshot().events;
        std::lock_guard<std::mutex> lock(scientific_mutex_);
        const auto phase = scientific_status_.phase;
        if (!scientific_transport_error_.empty() ||
            phase == RecordingPhase::Starting || phase == RecordingPhase::Recording ||
            phase == RecordingPhase::Finalizing) return false;
        scientific_request_ = ScientificRequest{path, continuous, compression, boundary};
        scientific_status_ = {RecordingPhase::Starting, path, {}};
        return true;
    }

    void stop_scientific() {
        const auto boundary = source_.snapshot().events;
        std::lock_guard<std::mutex> lock(scientific_mutex_);
        if (scientific_status_.phase == RecordingPhase::Recording) {
            scientific_stop_boundary_ = boundary;
            scientific_status_.phase = RecordingPhase::Finalizing;
        }
    }

    RecordingStatus scientific_status() {
        std::lock_guard<std::mutex> lock(scientific_mutex_);
        return scientific_status_;
    }

    void submit_epoch(const PPSAssociation &association) {
        if (!association.anchor) return;
        const auto &anchor = *association.anchor;
        std::lock_guard<std::mutex> guard(scientific_mutex_);
        const auto &writer = published_writer_;
        if (!writer || writer->failed()) return;
        if (anchor.segment != pps_writer_segment_ || anchor.camera_us < pps_writer_origin_) {
            std::cerr << "Associated PPS edge outside the current HDF5 segment origin\n";
            return;
        }
        if (!writer->try_pps({anchor.segment, anchor.camera_us, anchor.utc_ns,
                anchor.uncertainty_ns, association.intervalUs.value_or(0),
                association.jitterUs.value_or(0), static_cast<std::int64_t>(association.quality)}))
            record_processing_error(std::runtime_error("scientific writer rejected a PPS anchor"));
    }

    void submit_gnss(const GNSSSnapshot &snapshot) noexcept {
        constexpr auto unavailable = std::numeric_limits<std::int64_t>::min();
        ebc::recording::ScientificGnssSample sample;
        sample.receipt_monotonic_ns = snapshot.receiptMonotonicNanoseconds;
        sample.utc_ns = snapshot.timeValid ? snapshot.utcNanoseconds : -1;
        sample.uncertainty_ns =
            snapshot.timeUncertaintyNanoseconds.value_or(-1);
        sample.mode = snapshot.mode;
        sample.latitude_nanodeg =
            snapshot.positionValid
                ? static_cast<std::int64_t>(std::llround(snapshot.latitude * 1e9))
                : unavailable;
        sample.longitude_nanodeg =
            snapshot.positionValid
                ? static_cast<std::int64_t>(std::llround(snapshot.longitude * 1e9))
                : unavailable;
        sample.altitude_mm =
            snapshot.altitudeValid
                ? static_cast<std::int64_t>(std::llround(snapshot.altitudeMSL * 1e3))
                : unavailable;
        std::lock_guard<std::mutex> guard(scientific_mutex_);
        const auto &writer = published_writer_;
        if (writer && !writer->failed() && !writer->try_gnss(sample)) {
            processing_failures_.fetch_add(1, std::memory_order_relaxed);
            std::lock_guard<std::mutex> guard(error_mutex_);
            last_error_ = "scientific writer rejected a GNSS report: " +
                          writer->error();
        }
    }

    // Called by the SDK decoding thread alongside CD callbacks. Before the
    // first CD block or around a backwards trigger timestamp, retain the
    // exact trigger but leave the segment hint unresolved.
    void submit_external_trigger(const Metavision::EventExtTrigger &trigger,
                                 std::int64_t receipt_ns) noexcept {
        if (trigger.t < trigger_segment_origin_us_ || trigger.t < last_external_trigger_us_)
            trigger_segment_hint_ = -1;
        last_external_trigger_us_ = trigger.t;
        std::lock_guard<std::mutex> guard(scientific_mutex_);
        const auto &writer = published_writer_;
        if (!writer || writer->failed()) return;
        try {
            if (!writer->try_external_trigger(trigger_segment_hint_, trigger.t,
                                                         trigger.id, trigger.p, receipt_ns))
                throw std::runtime_error("scientific writer rejected an external trigger");
        } catch (const std::exception &error) {
            record_processing_error(error);
        }
    }

    void reset_preview() {
        std::lock_guard<std::mutex> guard(frame_mutex_);
        frame_generator_.reset();
    }

    void abort_scientific(const std::string &reason) {
        audit_input_interrupted_.store(true);
        std::lock_guard<std::mutex> guard(scientific_mutex_);
        scientific_transport_error_ = reason;
        if (scientific_request_) {
            scientific_request_.reset();
            scientific_status_.phase = RecordingPhase::Failed;
            scientific_status_.error = reason;
        }
        if (published_writer_) published_writer_->abort(reason);
    }

    bool scientific_finalized() const { return !last_scientific_failed_; }

    bool processing_succeeded() const {
        return callback_failures_.load() == 0 && processing_failures_.load() == 0;
    }

    void set_accumulation_time(std::uint32_t accumulation_us) {
        std::lock_guard<std::mutex> guard(frame_mutex_);
        frame_generator_.set_accumulation_time_us(accumulation_us);
    }

    void set_preview_fps(std::uint32_t fps) {
        std::lock_guard<std::mutex> guard(frame_mutex_);
        frame_generator_.set_fps(fps);
    }

    void set_policy(ebc::performance::OverloadPolicy policy) noexcept {
        overload_policy_.store(policy);
    }

    auto policy() const noexcept { return overload_policy_.load(); }

    void stop() noexcept {
        bool expected = false;
        if (!stopped_.compare_exchange_strong(expected, true)) {
            return;
        }
        performance_wake_.notify_all();
        if (performance_worker_.joinable()) performance_worker_.join();
        preview_queue_.close();
        science_queue_.close();
        if (preview_worker_.joinable()) {
            preview_worker_.join();
        }
        if (science_worker_.joinable()) {
            science_worker_.join();
        }
        const auto preview = preview_queue_.metrics();
        const auto science = science_queue_.metrics();
        const auto ring = science_pipeline_ ? science_pipeline_->ring_metrics() :
                                              ring_.metrics();
        const auto source = source_.snapshot();
        const auto pool = pool_.metrics();
        log_losses("pool", pool_losses_.take(), pool_losses_.unlogged_intervals());
        log_losses("science", science_queue_.take_loss_intervals(),
                   science_queue_.unlogged_loss_intervals());
        log_losses("preview", preview_queue_.take_loss_intervals(),
                   preview_queue_.unlogged_loss_intervals());
        log_losses("history",
                   science_pipeline_ ? science_pipeline_->take_ring_losses() : ring_.take_loss_intervals(),
                   science_pipeline_ ? science_pipeline_->unlogged_ring_losses() : ring_.unlogged_loss_intervals());
        const bool upstream_failure = input_losses() || ring.rejected_events || processing_failures_.load();
        const bool scientific_ok = !last_scientific_failed_;
        const auto writer = last_scientific_metrics_;
        monitor_.set_stream_expected(false);
        monitor_.set_queue(
            0, {preview.bytes, preview_queue_bytes, preview.high_water_bytes,
                preview_queue_.oldest_receipt_monotonic_ns()});
        monitor_.set_queue(
            1, {science.bytes, science_queue_bytes, science.high_water_bytes,
                science_queue_.oldest_receipt_monotonic_ns()});
        monitor_.set_history(ring.retained_history_us, required_history_us);
        monitor_.set_integrity_counters(
            source.pool_rejected_events + science.rejected_events + ring.rejected_events, 0, 0);
        const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                             std::chrono::steady_clock::now().time_since_epoch())
                             .count();
        const auto performance = monitor_.sample(now);
        std::cout << "Live processing summary: received_events=" << source.events
                  << " pool_capacity_bytes=" << pool.capacity_bytes
                  << " pool_high_water_bytes=" << pool.high_water_bytes
                  << " pool_rejected_events=" << source.pool_rejected_events
                  << " callback_count=" << callback_count_
                  << " callback_mean_ns=" << (callback_count_ ? callback_total_ns_ / callback_count_ : 0)
                  << " callback_p99_upper_us=" << callback_percentile(99)
                  << " callback_max_ns=" << callback_max_ns_
                  << " blocks=" << source.blocks
                  << " segments=" << source.segments
                  << " preview_accepted_events=" << preview.accepted_events
                  << " preview_rejected_events=" << preview.rejected_events
                  << " preview_queue_high_water_bytes="
                  << preview.high_water_bytes
                  << " processed_events=" << processed_events_
                  << " science_accepted_events=" << science.accepted_events
                  << " science_rejected_events=" << science.rejected_events
                  << " science_queue_high_water_bytes="
                  << science.high_water_bytes
                  << " ring_history_us=" << ring.retained_history_us
                  << " ring_high_water_bytes=" << ring.high_water_bytes
                  << " ring_rejected_events=" << ring.rejected_events
                  << " detection_enabled=" << static_cast<bool>(science_pipeline_)
                  << " skipped_detection_bins=" << skipped_detection_bins_.load()
                  << " continuous_fallback=" << fallback_active_.load()
                  << " detection_candidates="
                  << (science_pipeline_ ? science_pipeline_->candidate_count() : 0)
                  << " lunar_confirmed=" << (science_pipeline_ ? science_pipeline_->lunar_confirmed() : 0)
                  << " lunar_truncated=" << (science_pipeline_ ? science_pipeline_->lunar_truncated() : 0)
                  << " lunar_history_budget_evictions="
                  << (science_pipeline_ ? science_pipeline_->lunar_history_budget_evictions() : 0)
                  << " lunar_pending_budget_rejections="
                  << (science_pipeline_ ? science_pipeline_->lunar_pending_budget_rejections() : 0)
                  << " triggered_windows="
                  << (science_pipeline_ ? science_pipeline_->completed_window_count() : 0)
                  << " triggered_events="
                  << (science_pipeline_ ? science_pipeline_->completed_event_count() : 0)
                  << " incomplete_triggered_windows="
                  << (science_pipeline_ ? science_pipeline_->incomplete_window_count() : 0)
                  << " scientific_hdf5_enabled="
                  << had_scientific_writer_
                  << " scientific_written_events=" << writer.written_events
                  << " scientific_queue_high_water_bytes="
                  << writer.high_water_bytes
                  << " scientific_queue_high_water_commands=" << writer.high_water_commands
                  << " scientific_rejected_commands=" << writer.rejected_commands
                  << " scientific_rejected_events=" << writer.rejected_events
                  << " peak_sampled_recording_lag_us=" << peak_sampled_recording_lag_us_
                  << " scientific_finalized=" << writer.finalized
                  << " incoming_ev_s=" << performance.incoming_events_per_second
                  << " processed_ev_s=" << performance.processed_events_per_second
                  << " processing_lag_us="
                  << performance.processing_lag_us.value_or(-1)
                  << " peak_sampled_processing_lag_us=" << peak_sampled_lag_us_
                  << " max_queue_fill=" << performance.maximum_queue_fill
                  << " warning=" << static_cast<int>(performance.warning)
                  << " transport_loss=unknown"
                  << std::endl;
        if (measure_work_ && science_pipeline_) {
            const auto times = science_pipeline_->work_times();
            const auto ms = [](auto elapsed) { return std::chrono::duration<double, std::milli>(elapsed).count(); };
            std::cout << "Science stage timings: history_ms=" << ms(times.history)
                      << " lunar_input_ms=" << ms(times.lunar_input)
                      << " detector_ms=" << ms(times.detector)
                      << " lunar_confirmation_ms=" << ms(times.lunar_confirmation)
                      << " windows_ms=" << ms(times.windows) << std::endl;
        }
        if (upstream_failure || preview.rejected_events != 0 || !scientific_ok) {
            std::cerr << "Live processing integrity warning: callback_failures="
                      << callback_failures_.load()
                      << " preview_rejected_events=" << preview.rejected_events
                      << " science_rejected_events=" << science.rejected_events
                      << " ring_rejected_events=" << ring.rejected_events
                      << " processing_failures=" << processing_failures_.load();
            std::lock_guard<std::mutex> guard(error_mutex_);
            if (!last_error_.empty()) {
                std::cerr << " last_error=" << last_error_;
            }
            if (!scientific_status_.error.empty()) {
                std::cerr << " scientific_error=" << scientific_status_.error;
            }
            std::cerr << std::endl;
        }
    }

private:
    bool has_scientific_writer() const noexcept {
        return scientific_writer_ && !scientific_writer_->failed();
    }

    static std::int64_t monotonic_now_ns() {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    void update_performance(const RawStatus &raw_status, std::uint64_t missed_pps,
                            std::int64_t start) {
        using namespace ebc::performance;
        const auto now = monotonic_now_ns();
        std::shared_ptr<Writer> capture_writer;
        std::filesystem::path capture_path;
        RecordingPhase phase;
        std::uint64_t generation;
        bool capture_continuous;
        {
            std::lock_guard<std::mutex> guard(scientific_mutex_);
            capture_writer = published_writer_;
            capture_path = scientific_status_.path;
            phase = scientific_status_.phase;
            generation = scientific_generation_;
            capture_continuous = published_continuous_;
        }
        const auto pipeline = std::atomic_load(&published_pipeline_);
        LiveSnapshot snapshot;
        snapshot.preview = preview_queue_.metrics();
        snapshot.science = science_queue_.metrics();
        snapshot.pool = pool_.metrics();
        snapshot.history = pipeline ? pipeline->ring_metrics() : ring_.metrics();
        const auto source = source_.snapshot();
        const auto raw = raw_status.writer ? raw_status.writer->metrics() :
            ebc::recording::RawAsyncWriter::Metrics{};
        const auto writer = capture_writer ? capture_writer->metrics() :
            ebc::recording::ScientificWriterMetrics{};
        if (raw_status.writer) {
            snapshot.raw = {raw.bytes, raw_status.writer->capacity(), raw.high_water,
                raw.oldest_monotonic_ns, raw.buffers, raw_status.writer->maximum_buffers,
                raw.high_water_buffers};
        }
        snapshot.hdf5 = {writer.queued_bytes, writer_queue_bytes, writer.high_water_bytes,
            writer.oldest_monotonic_ns, writer.queued_commands, writer_queue_commands_,
            writer.high_water_commands};
        const QueueSample preview{snapshot.preview.bytes, preview_queue_bytes,
            snapshot.preview.high_water_bytes, preview_queue_.oldest_receipt_monotonic_ns(),
            snapshot.preview.blocks, preview_queue_blocks, snapshot.preview.high_water_blocks};
        const QueueSample science{snapshot.science.bytes, science_queue_bytes,
            snapshot.science.high_water_bytes, science_queue_.oldest_receipt_monotonic_ns(),
            snapshot.science.blocks, science_queue_blocks, snapshot.science.high_water_blocks};
        monitor_.set_queue(0, preview);
        monitor_.set_queue(1, science);
        monitor_.set_queue(2, snapshot.hdf5);
        monitor_.set_queue(3, snapshot.raw.capacity_bytes ? snapshot.raw : QueueSample{0, 1, 0, {}});
        monitor_.set_queue(4, {snapshot.pool.used_bytes, snapshot.pool.capacity_bytes,
                               snapshot.pool.high_water_bytes, {}});

        const bool full_history_expected = segment_span_us_.load() >= required_history_us;
        monitor_.set_history(snapshot.history.retained_history_us,
                             full_history_expected && pipeline ? required_history_us : 0);
        monitor_.set_stream_heartbeat(heartbeat_ns_.load());
        monitor_.set_stream_expected(now - start >= performance_config_.monitor.stream_stall_ns);
        if (generation != last_scientific_generation_ ||
            (!capture_writer && raw_status.session != last_raw_session_)) {
            monitor_.reset_written();
            observed_written_ = 0;
            last_raw_session_ = raw_status.session;
            last_scientific_generation_ = generation;
        }
        const auto written = capture_writer ? writer.last_written : raw.last_written;
        if (written && written->total_events != observed_written_) {
            monitor_.observe(Stage::Written, *written);
            observed_written_ = written->total_events;
        }
        const auto lost = source.pool_rejected_events + snapshot.science.rejected_events;
        monitor_.set_integrity_counters(lost, skipped_detection_bins_.load(), missed_pps);
        const bool raw_active = static_cast<bool>(raw_status.writer);
        const bool capture_failed = phase == RecordingPhase::Failed;
        const bool active = capture_writer || capture_failed || raw_active || raw_status.failed;
        const bool failed = capture_failed || writer.failed || raw.failed || raw_status.failed ||
            callback_failures_.load() != 0 || processing_failures_.load() != 0 ||
            (capture_writer && (lost != 0 || snapshot.history.rejected_events != 0));
        monitor_.set_recording_state(active, failed);

        std::error_code filesystem_error;
        const auto raw_path = raw_active ? std::optional{raw_status.writer->path()} : std::nullopt;
        const auto space_for = [](const auto &path) -> std::optional<std::uintmax_t> {
            std::error_code error;
            const auto space = std::filesystem::space(
                path.has_parent_path() ? path.parent_path() : ".", error);
            if (error) return std::nullopt;
            return space.available;
        };
        const auto raw_space = raw_path ? space_for(*raw_path) : std::nullopt;
        const auto hdf5_space = capture_writer ? space_for(capture_path) : std::nullopt;
        snapshot.disk_available = hdf5_space ? hdf5_space : raw_space;
        if (raw_space && hdf5_space) snapshot.disk_available = std::min(*raw_space, *hdf5_space);
        if (!active) snapshot.disk_available = space_for(std::filesystem::path{"."});
        auto hdf5_bytes = capture_writer ? std::filesystem::file_size(
            capture_path.string() + ".partial", filesystem_error) : 0;
        if (filesystem_error) hdf5_bytes = 0;
        const auto bytes = raw.written_bytes + hdf5_bytes;
        snapshot.output_bytes = bytes;
        if (active && (recording_started_ns_ == 0 || generation != previous_disk_scientific_generation_ ||
                                                     (raw_active && !capture_writer &&
                                                     raw_status.session != previous_disk_raw_session_)))
            recording_started_ns_ = now;
        if (!active) recording_started_ns_ = 0;
        if (recording_started_ns_ != 0) snapshot.recorded_seconds = (now - recording_started_ns_) / 1e9;
        snapshot.candidates = live_candidates_.load();
        const auto cpu = std::clock();
        if (previous_performance_ns_ > 0 && now > previous_performance_ns_) {
            const auto seconds = (now - previous_performance_ns_) / 1e9;
            snapshot.process_cpu_percent = 100.0 * (cpu - previous_cpu_) / CLOCKS_PER_SEC / seconds;
            if (raw_status.session == previous_disk_raw_session_ &&
                generation == previous_disk_scientific_generation_ && bytes >= previous_disk_bytes_)
                snapshot.disk_bytes_per_second = (bytes - previous_disk_bytes_) / seconds;
        }
        previous_disk_bytes_ = bytes;
        previous_disk_raw_session_ = raw_status.session;
        previous_disk_scientific_generation_ = generation;
        previous_cpu_ = cpu;
        previous_performance_ns_ = now;
        std::ifstream statm("/proc/self/statm");
        std::uint64_t virtual_pages, resident_pages;
        const auto page_size = ::sysconf(_SC_PAGESIZE);
        if (page_size > 0 && statm >> virtual_pages >> resident_pages)
            snapshot.rss_bytes = resident_pages * static_cast<std::uint64_t>(page_size);
        if (snapshot.disk_available && snapshot.disk_bytes_per_second > 0)
            snapshot.seconds_remaining = *snapshot.disk_available / snapshot.disk_bytes_per_second;

        const auto &config = performance_config_.monitor;
        constexpr std::uintmax_t fallback_minimum_space = 512ULL << 20;
        monitor_.set_low_storage(active && snapshot.disk_available &&
                                 *snapshot.disk_available < fallback_minimum_space);
        snapshot.metrics = monitor_.sample(now);
        peak_sampled_lag_us_ = std::max(peak_sampled_lag_us_, snapshot.metrics.processing_lag_us.value_or(0));
        peak_sampled_recording_lag_us_ = std::max(peak_sampled_recording_lag_us_,
                                                 snapshot.metrics.recording_lag_us.value_or(0));
        const auto fill = [](const QueueSample &queue) {
            return std::max(queue.capacity_bytes ?
                static_cast<double>(queue.used_bytes) / queue.capacity_bytes : 0.0,
                queue.command_capacity ?
                static_cast<double>(queue.commands) / queue.command_capacity : 0.0);
        };
        const bool critical_now = pipeline &&
            (snapshot.metrics.processing_lag_us.value_or(0) >= config.lag_threshold_us[2] ||
             fill(science) >= config.queue_threshold[2] ||
             (science.oldest_receipt_monotonic_ns &&
              now - *science.oldest_receipt_monotonic_ns >= config.lag_threshold_us[2] * 1000));
        const bool science_critical = science_backlog_.update(critical_now, config.recovery_samples);
        const bool fallback_feasible = capture_writer && !capture_continuous &&
            hdf5_space && *hdf5_space >= fallback_minimum_space &&
            fill(snapshot.hdf5) < config.queue_threshold[0] &&
            (!writer.oldest_monotonic_ns ||
             now - *writer.oldest_monotonic_ns < config.lag_threshold_us[1] * 1000);
        const auto actions = choose_actions(policy(), snapshot.metrics,
                                            science_critical, fallback_feasible, preview_shed_.load());
        const bool old_preview = preview_shed_.exchange(actions.shed_preview);
        if (bias_) bias_->overload(actions.request_bias_target);
        skip_detection_.store(actions.skip_detection);
        if (actions.continuous_fallback)
            request_fallback_.store(generation);
        snapshot.preview_shed = actions.shed_preview;
        snapshot.realtime_skip = skip_detection_.load();
        snapshot.continuous_fallback = fallback_active_.load();
        if (performance_config_.report_interval.count() && now >= next_performance_report_ns_) {
            next_performance_report_ns_ = now +
                std::chrono::duration_cast<std::chrono::nanoseconds>(performance_config_.report_interval).count();
            const auto &metrics = snapshot.metrics;
            const auto segment = metrics.latest_received ? static_cast<std::int64_t>(metrics.latest_received->segment) : -1;
            const auto time = metrics.latest_received ? metrics.latest_received->camera_us : -1;
            const auto report = nlohmann::json{
                {"monotonic_ns", now}, {"segment", segment}, {"camera_us", time},
                {"received_events", source.events}, {"incoming_eps", metrics.incoming_events_per_second},
                {"processed_eps", metrics.processed_events_per_second}, {"written_eps", metrics.written_events_per_second},
                {"rss_bytes", snapshot.rss_bytes}, {"queue_fill", metrics.maximum_queue_fill},
                {"lag_us", metrics.processing_lag_us.value_or(-1)}, {"history_us", metrics.retained_history_us},
                {"pool_peak_bytes", snapshot.pool.high_water_bytes},
                {"science_queue_peak_bytes", snapshot.science.high_water_bytes},
                {"raw_queue_peak_bytes", snapshot.raw.high_water_bytes},
                {"software_drops", metrics.software_dropped_events}, {"skipped_bins", metrics.skipped_detection_bins},
                {"stream_stalled", metrics.stream_stalled}, {"failed", failed},
                {"warning", static_cast<int>(metrics.warning)}, {"raw_active", raw_active}};
            write_status_line("Performance sample " + report.dump());
        }
        if (snapshot.metrics.warning != previous_warning_ || old_preview != snapshot.preview_shed ||
            snapshot.realtime_skip != previous_skip_ ||
            snapshot.metrics.recording_integrity != previous_integrity_ ||
            actions.request_bias_target != previous_bias_pressure_) {
            std::ostringstream transition;
            transition << "Performance transition monotonic_ns=" << now
                      << " segment=" << (snapshot.metrics.latest_received ?
                            std::to_string(snapshot.metrics.latest_received->segment) : "unknown")
                      << " source_exclusive=" << (snapshot.metrics.latest_received ?
                            std::to_string(snapshot.metrics.latest_received->total_events) : "unknown")
                      << " warning=" << static_cast<int>(snapshot.metrics.warning)
                      << " lag_us=" << snapshot.metrics.processing_lag_us.value_or(-1)
                      << " queue_fill=" << snapshot.metrics.maximum_queue_fill
                      << " history_us=" << snapshot.history.retained_history_us
                      << " preview_shed=" << snapshot.preview_shed
                      << " skip_detection=" << snapshot.realtime_skip
                      << " bias_pressure=" << actions.request_bias_target
                      << " writer_queue_age_ms=" << (writer.oldest_monotonic_ns ?
                          (now - *writer.oldest_monotonic_ns) / 1'000'000 : -1)
                      << " incoming_ev_s=" << snapshot.metrics.incoming_events_per_second
                      << " written_ev_s=" << snapshot.metrics.written_events_per_second
                      << " dropped=" << snapshot.metrics.software_dropped_events
                      << " failed=" << failed;
            write_status_line(transition.str());
            previous_warning_ = snapshot.metrics.warning;
            previous_skip_ = snapshot.realtime_skip;
            previous_integrity_ = snapshot.metrics.recording_integrity;
            previous_bias_pressure_ = actions.request_bias_target;
        }
        log_losses("pool", pool_losses_.take(), 0);
        log_losses("science", science_queue_.take_loss_intervals(), 0);
        log_losses("preview", preview_queue_.take_loss_intervals(), 0);
        log_losses("history",
            pipeline ? pipeline->take_ring_losses() : ring_.take_loss_intervals(), 0);
        std::lock_guard<std::mutex> guard(performance_mutex_);
        performance_snapshot_ = snapshot;
    }

    void begin_callback_segment(const ebc::acquisition::BlockMetadata &metadata,
                                std::int64_t camera_us) {
        if (metadata.sequence != 0) return;
        trigger_segment_hint_ = static_cast<std::int64_t>(metadata.segment);
        trigger_segment_origin_us_ = camera_us;
        last_external_trigger_us_ = -1;
        if (timing_segment_sink_) timing_segment_sink_(metadata.segment);
    }

    std::int64_t callback_percentile(std::uint64_t percentile) const {
        std::uint64_t total = 0;
        for (std::size_t bucket = 0; bucket < callback_latency_.size(); ++bucket) {
            total += callback_latency_[bucket];
            if (total * 100 >= callback_count_ * percentile)
                return 1LL << bucket;
        }
        return 0;
    }

    static void log_losses(const char *stage, const std::vector<ebc::acquisition::LossInterval> &losses,
                           std::uint64_t unlogged) {
        for (const auto &loss : losses) {
            std::cerr << "Event coverage gap stage=" << stage
                      << " reason=" << static_cast<int>(loss.reason)
                      << " segment=" << loss.segment
                      << " first_source=" << loss.first_event_index
                      << " events=" << loss.event_count
                      << " first_camera_us=" << loss.first_camera_us
                      << " last_camera_us=" << loss.last_camera_us << '\n';
        }
        if (unlogged)
            std::cerr << "Event coverage ledger saturated stage=" << stage
                      << " unlogged_intervals=" << unlogged << '\n';
    }

    void publish_pipeline() {
        std::atomic_store(&published_pipeline_, science_pipeline_);
    }

    void publish_scientific(const std::filesystem::path &path) {
        std::lock_guard<std::mutex> lock(scientific_mutex_);
        had_scientific_writer_ = true;
        published_continuous_ = scientific_continuous_;
        published_writer_ = scientific_writer_;
        if (!scientific_transport_error_.empty())
            published_writer_->abort(scientific_transport_error_);
        writer_generation_ = ++scientific_generation_;
        scientific_status_ = {RecordingPhase::Recording, path, {}};
    }

    std::uint64_t input_losses() const {
        return source_.snapshot().pool_rejected_events + science_queue_.metrics().rejected_events +
               callback_failures_.load();
    }

    void finish_pipeline() {
        if (science_pipeline_) {
            science_pipeline_->finish();
            return;
        }
        if (has_scientific_writer() && have_direct_writer_segment_ &&
            !scientific_writer_->try_end_segment(direct_writer_segment_, direct_writer_last_source_))
            throw std::runtime_error("scientific writer rejected the final timing segment");
    }

    void finish_scientific(bool shutdown, bool preserve_pipeline = false) {
        if (!scientific_writer_) {
            if (shutdown) finish_pipeline();
            return;
        }
        {
            std::lock_guard<std::mutex> lock(scientific_mutex_);
            published_writer_.reset();
            ++scientific_generation_;
            scientific_status_.phase = RecordingPhase::Finalizing;
            pps_writer_segment_ = std::numeric_limits<std::uint64_t>::max();
        }
        try {
            if (!preserve_pipeline) finish_pipeline();
        } catch (const std::exception &error) {
            scientific_writer_->abort(error.what());
            record_processing_error(error);
        }
        const auto history = science_pipeline_ ? science_pipeline_->ring_metrics() : ring_.metrics();
        if (input_losses() != writer_input_losses_ ||
            processing_failures_.load() != writer_processing_failures_ ||
            history.rejected_events != writer_history_losses_)
            scientific_writer_->abort("upstream acquisition or science-processing integrity failure");

        auto close = [writer = std::move(scientific_writer_)] {
            writer->close();
            return std::make_pair(writer->metrics(), writer->error());
        };
        starting_profile_.reset();
        if (shutdown) {
            update_scientific_completion(close());
            return;
        }
        try {
            scientific_close_ = std::async(std::launch::async, close);
        } catch (const std::system_error &) {
            update_scientific_completion(close());
        }
        have_direct_writer_segment_ = false;
        fallback_active_.store(false);
        applying_realtime_skip_ = false;
        if (!preserve_pipeline) {
            science_pipeline_ = detection_enabled_ ? make_science_pipeline() : nullptr;
            publish_pipeline();
        }
    }

    void update_scientific_completion(std::pair<WriterMetrics, std::string> result) {
        last_scientific_metrics_ = result.first;
        last_scientific_failed_ = !result.first.finalized;
        std::lock_guard<std::mutex> lock(scientific_mutex_);
        scientific_status_.phase = last_scientific_failed_ ? RecordingPhase::Failed :
            RecordingPhase::Complete;
        scientific_status_.error = std::move(result.second);
        std::cerr << "HDF5 " << (last_scientific_failed_ ? "incomplete " : "complete ")
                  << scientific_status_.path;
        if (last_scientific_failed_) std::cerr << ": " << scientific_status_.error;
        std::cerr << '\n';
    }

    // The science worker applies controls between immutable source blocks.
    // Camera buffers and RAW audit callbacks never wait for close or fsync.
    void service_scientific_controls(const ebc::acquisition::EventBlockRef &block) {
        if (scientific_close_.valid() &&
            scientific_close_.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready)
            update_scientific_completion(scientific_close_.get());

        bool stop_requested = false;
        std::optional<ScientificRequest> request;
        {
            std::lock_guard<std::mutex> lock(scientific_mutex_);
            const auto reached = [&block](auto boundary) {
                return !block || block->metadata().first_event_index >= boundary;
            };
            if (scientific_stop_boundary_ && reached(*scientific_stop_boundary_)) {
                scientific_stop_boundary_.reset();
                stop_requested = true;
            }
            if (!stopped_.load() && scientific_request_ && reached(scientific_request_->boundary))
                request = std::exchange(scientific_request_, std::nullopt);
        }
        const bool writer_failed = !stopped_.load() && scientific_writer_ && scientific_writer_->failed();
        if (stop_requested || writer_failed)
            finish_scientific(false, writer_failed && !stop_requested && window_audit_ && !fallback_active_.load());
        if (!request) return;
        try {
            starting_profile_ = profiles_.active();
            auto metadata = scientific_metadata_;
            const auto &profile = starting_profile_.value_or(profiles_.initial());
            metadata.filter_configuration_json = ebc::profiles::to_json(profile).dump();
            auto observation = nlohmann::json::parse(metadata.observation_json);
            observation["recording_mode"] = request->continuous ? "continuous_unfiltered" :
                "triggered_unfiltered";
            observation["started_utc_ns"] = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            metadata.observation_json = observation.dump();
            auto writer = std::make_shared<Writer>(request->path, width_, height_,
                writer_queue_commands_, writer_queue_bytes, request->compression, std::move(metadata));
            if (science_pipeline_) science_pipeline_->finish();
            scientific_continuous_ = request->continuous;
            science_pipeline_ = (detection_enabled_ || !scientific_continuous_)
                ? make_science_pipeline() : nullptr;
            if (science_pipeline_) ring_.clear_history();
            publish_pipeline();
            writer_input_losses_ = input_losses();
            writer_processing_failures_ = processing_failures_.load();
            writer_history_losses_ = science_pipeline_ ? 0 : ring_.metrics().rejected_events;
            scientific_writer_ = std::move(writer);
            publish_scientific(request->path);
        } catch (const std::exception &error) {
            starting_profile_.reset();
            last_scientific_failed_ = true;
            std::lock_guard<std::mutex> lock(scientific_mutex_);
            scientific_status_ = {RecordingPhase::Failed, request->path, error.what()};
            std::cerr << "HDF5 start failed: " << error.what() << '\n';
        }
    }

    void write_starting_profile(const ebc::acquisition::EventBlockRef &block) {
        if (!starting_profile_) return;
        const auto profile = std::exchange(starting_profile_, std::nullopt);
        if (!scientific_writer_->try_profile_revision({block->metadata().segment,
                block->first_camera_us(), block->metadata().first_event_index,
                profile->detector.revision, ebc::profiles::to_json(*profile).dump()}))
            throw std::runtime_error("scientific writer rejected the initial detection revision");
    }

    void survey_dark_block(const ebc::acquisition::EventBlockRef &block) {
        if (!dark_running_.load(std::memory_order_relaxed)) return;
        std::lock_guard<std::mutex> lock(dark_mutex_);
        if (!dark_survey_ || block->metadata().receipt_monotonic_ns < dark_from_ns_) return;
        try {
            if (input_losses() != dark_losses_)
                throw std::runtime_error("Dark capture rejected because software acquisition lost events");
            const auto windows = dark_survey_->windows();
            if (!dark_survey_->consume(*block)) {
                if (windows != dark_survey_->windows())
                    dark_status_ = "Dark capture " + std::to_string(dark_survey_->windows()) + " of 3 windows complete";
                return;
            }
            auto mask = std::make_shared<ebc::detection::HotPixelCalibration>(std::move(*dark_survey_).take());
            if (input_losses() != dark_losses_)
                throw std::runtime_error("Dark capture rejected because software acquisition lost events");
            profiles_.stage_mask(mask);
            dark_success_ = true;
            dark_status_ = "Calibration measured " + std::to_string(mask->pixels.size()) + " hot pixels";
        } catch (const std::exception &error) {
            dark_status_ = error.what();
        }
        dark_survey_.reset();
        dark_running_.store(false);
    }

    std::optional<ebc::processing::LiveSciencePipeline::Settings> apply_profile_at(
        std::uint64_t segment, std::int64_t boundary, std::uint64_t source,
        std::int64_t event_time, std::int64_t serialized_end) {
        auto settings = profiles_.apply_at(segment, boundary, source, event_time, serialized_end,
            [this](ebc::recording::ProfileRevision revision) {
                if (profile_audit_sink_) profile_audit_sink_(revision);
                if (has_scientific_writer() && !scientific_writer_->try_profile_revision(std::move(revision)))
                    throw std::runtime_error("scientific writer rejected detection configuration history");
            });
        if (settings && settings->lunar && validation_lunar_history_limit_)
            settings->lunar->maximum_history_events = validation_lunar_history_limit_;
        return settings;
    }

    void apply_idle_mask(const ebc::acquisition::EventBlockRef &block) {
        const auto segment = block->metadata().segment;
        const auto previous = idle_segment_ == segment ? idle_camera_us_ : -1;
        idle_segment_ = segment;
        idle_camera_us_ = block->last_camera_us();
        if (!profiles_.has_pending()) return;
        const auto profile = profiles_.active().value_or(profiles_.initial()).detector;
        const auto boundary = previous < profile.bin_origin_us ? profile.bin_origin_us :
            profile.bin_origin_us + ((previous - profile.bin_origin_us) / profile.bin_us + 1) * profile.bin_us;
        if (boundary > idle_camera_us_) return;
        const auto &events = block->events();
        const auto first = std::lower_bound(events.begin(), events.end(), boundary,
            [](const auto &event, auto timestamp) { return event.camera_us < timestamp; });
        apply_profile_at(segment, boundary, block->metadata().first_event_index +
                         (first - events.begin()), first->camera_us, -1);
    }

    void science_loop() noexcept {
        for (;;) {
            const auto block = science_queue_.wait_pop_for(std::chrono::milliseconds(20));
            try {
                service_scientific_controls(block);
                if (!block) {
                    if (stopped_.load() || science_queue_.metrics().closed) break;
                    continue;
                }
                if (science_test_stall_.count() && processed_events_ && block->metadata().receipt_monotonic_ns - science_start_ns_ >= 350'000'000) {
                    std::this_thread::sleep_for(science_test_stall_);
                    science_test_stall_ = {};
                }
                if (!processed_events_) science_start_ns_ = block->metadata().receipt_monotonic_ns;
                survey_dark_block(block);
                {
                    const auto &meta = block->metadata();
                    const auto timing = timeline_.observe_block(meta.first_event_index, block->events().size(),
                        block->first_camera_us(), block->last_camera_us(), meta.receipt_monotonic_ns,
                        meta.receipt_system_utc_ns, meta.sequence == 0);
                    if (timing.segment != meta.segment)
                        throw std::runtime_error("HDF5 timing segments disagree with acquisition segments");
                }
                if (science_pipeline_) {
                    const auto &meta = block->metadata();
                    const auto fallback_generation = request_fallback_.exchange(0);
                    const bool fallback_requested = fallback_generation &&
                        fallback_generation == writer_generation_ && !scientific_continuous_;
                    const bool skip_requested = skip_detection_.load(std::memory_order_relaxed);
                    const bool backlog = (fallback_requested || skip_requested) &&
                        ((monotonic_now_ns() - meta.receipt_monotonic_ns) / 1000 >=
                            performance_config_.monitor.lag_threshold_us[0] ||
                         science_queue_.metrics().blocks >= science_queue_blocks *
                            performance_config_.monitor.queue_threshold[0]);
                    if (has_scientific_writer() && !fallback_active_.load() && fallback_requested && backlog) {
                        science_pipeline_->enable_continuous_fallback();
                        fallback_active_.store(true);
                        log_overload_change(block, 2);
                    }
                    const bool skip = !fallback_active_.load() && backlog && skip_requested;
                    if (skip != applying_realtime_skip_) {
                        applying_realtime_skip_ = skip;
                        log_overload_change(block, skip ? 1 : 0);
                    }
                    if (trigger_observer_) trigger_block_receipt_ns_ = meta.receipt_monotonic_ns;
                    science_pipeline_->consume(block, skip);
                    idle_segment_ = meta.segment;
                    idle_camera_us_ = block->last_camera_us();
                    if (bias_ && science_pipeline_->take_transient_inhibition()) bias_->transient();
                    skipped_detection_bins_.store(science_pipeline_->skipped_detection_bins());
                    live_candidates_.store(science_pipeline_->candidate_count(), std::memory_order_relaxed);
                } else {
                    update_writer_segment(block);
                    apply_idle_mask(block);
                    ring_.append(block);
                }
                if (has_scientific_writer()) {
                    const bool continuous = scientific_continuous_ || fallback_active_.load();
                    const bool queued = continuous ? scientific_writer_->try_block(block, true) :
                        scientific_writer_->try_system_receipt(block);
                    if (!queued && !window_audit_) throw std::runtime_error("scientific writer rejected the event block or timing receipt: " +
                                                          scientific_writer_->error());
                }
                processed_events_ += block->events().size();
                monitor_.observe(
                    ebc::performance::Stage::Processed,
                    {block->metadata().segment, block->last_camera_us(),
                     std::chrono::duration_cast<std::chrono::nanoseconds>(
                         std::chrono::steady_clock::now().time_since_epoch())
                         .count(),
                     processed_events_});
            } catch (const std::exception &error) {
                record_processing_error(error);
            }
        }
        try {
            if (scientific_close_.valid()) update_scientific_completion(scientific_close_.get());
            finish_scientific(true);
            if (window_audit_) {
                audit_window_record({{"record", "end"}, {"processed_events", processed_events_},
                    {"coverage_known", input_losses() == 0 && processing_failures_.load() == 0 &&
                        skipped_detection_bins_.load() == 0 && !audit_input_interrupted_.load() &&
                        !shutdown_requested}});
                if (!window_audit_->close()) record_processing_error(std::runtime_error("window audit incomplete"));
            }
        } catch (const std::exception &error) {
            record_processing_error(error);
            last_scientific_failed_ = true;
        }
    }

    void audit_window_record(nlohmann::json record) {
        if (!window_audit_->append(record.dump()) && !audit_failure_reported_) {
            audit_failure_reported_ = true;
            std::cerr << "Window audit incomplete\n";
        }
    }

    void log_overload_change(const ebc::acquisition::EventBlockRef &block, std::int64_t action) {
        const auto &meta = block->metadata();
        std::cerr << "Detection policy boundary segment=" << meta.segment
                  << " source=" << meta.first_event_index << " camera_us=" << block->first_camera_us()
                  << " action=" << action << " cause=science_backlog" << '\n';
        if (has_scientific_writer() && !scientific_writer_->try_overload_change({
                static_cast<std::int64_t>(meta.segment), block->first_camera_us(),
                static_cast<std::int64_t>(meta.first_event_index), meta.receipt_monotonic_ns,
                static_cast<std::int64_t>(action == 2 ? ebc::performance::OverloadPolicy::Preserve :
                    ebc::performance::OverloadPolicy::Realtime), action, 1}))
            throw std::runtime_error("scientific writer rejected an overload transition");
    }

    std::shared_ptr<ebc::processing::LiveSciencePipeline>
    make_science_pipeline() {
        const auto profile = profiles_.active().value_or(profiles_.initial());
        auto lunar = ebc::profiles::lunar_confirmation(profile);
        if (lunar && validation_lunar_history_limit_) lunar->maximum_history_events = validation_lunar_history_limit_;
        return std::make_shared<ebc::processing::LiveSciencePipeline>(
            required_history_us, ring_bytes, profile.detector, profile.pre_trigger_us, profile.post_trigger_us,
            [this](std::uint64_t, const ebc::detection::Candidate &candidate) {
                if (trigger_observer_ && !candidate.segment_edge_truncated)
                    trigger_observer_(candidate, trigger_block_receipt_ns_, monotonic_now_ns());
                if (has_scientific_writer() &&
                    !scientific_writer_->try_candidate(candidate) && !window_audit_) {
                    throw std::runtime_error(
                        "scientific writer rejected a detection candidate: " +
                        scientific_writer_->error());
                }
            },
            [this](ebc::recording::MaterializedTriggerWindow &&window) {
                if (window_audit_) {
                    audit_window_record({{"record", "window"}, {"segment", window.segment},
                        {"begin_camera_us", window.begin_camera_us},
                        {"end_camera_us", window.end_camera_us_exclusive},
                        {"available_end_camera_us", window.available_end_camera_us_exclusive},
                        {"coverage_known", window.software_coverage_complete}});
                }
                if (!has_scientific_writer()) {
                    return;
                }
                const bool accepted =
                    scientific_continuous_
                        ? scientific_writer_->try_window_metadata(std::move(window))
                        : scientific_writer_->try_window(std::move(window));
                if (!accepted && !window_audit_) {
                    throw std::runtime_error(
                        "scientific writer rejected a trigger window: " +
                        scientific_writer_->error());
                }
            },
            [this](const ebc::acquisition::EventBlockRef &first) {
                if (!has_scientific_writer()) {
                    return;
                }
                if (!scientific_writer_->try_begin_segment(
                        first->metadata().segment, first->first_camera_us(),
                        timeline_.session_time_us(first->metadata().segment, first->first_camera_us()),
                        first->metadata().first_event_index)) {
                    throw std::runtime_error(
                        "scientific writer rejected a timing-segment start: " +
                        scientific_writer_->error());
                }
                register_pps_segment(first);
                write_starting_profile(first);
            },
            [this](std::uint64_t segment, std::uint64_t last_source) {
                if (has_scientific_writer() &&
                    !scientific_writer_->try_end_segment(segment, last_source)) {
                    throw std::runtime_error(
                        "scientific writer rejected a timing-segment end: " +
                        scientific_writer_->error());
                }
            }, [this](auto segment, auto boundary, auto source, auto event_time, auto serialized_end) {
                return apply_profile_at(segment, boundary, source, event_time, serialized_end);
            }, profile.kind == ebc::profiles::ObservationKind::Meteor,
            [this](const ebc::detection::MeteorTrack &track) {
                if (has_scientific_writer() && !scientific_writer_->try_meteor_track(track))
                    throw std::runtime_error("scientific writer rejected meteor fit history");
            }, [this](const ebc::performance::DetectionGap &gap) {
                if (window_audit_) audit_window_record({{"record", "detection_gap"}, {"segment", gap.segment},
                    {"begin_camera_us", gap.begin_us}, {"end_camera_us", gap.end_us}});
                std::cerr << "Detection coverage gap segment=" << gap.segment
                          << " begin_camera_us=" << gap.begin_us << " end_camera_us=" << gap.end_us
                          << " first_source=" << gap.first_source << " end_source=" << gap.end_source
                          << " skipped_bins=" << gap.bins << '\n';
                if (has_scientific_writer() && !scientific_writer_->try_detection_gap(gap))
                    throw std::runtime_error("scientific writer rejected a detection coverage gap");
            }, std::move(lunar), [this](const auto &flash) {
                if (has_scientific_writer() && !scientific_writer_->try_lunar_flash(flash))
                    throw std::runtime_error("scientific writer rejected lunar confirmation");
            }, measure_work_, ebc::profiles::detector_mask(profile));
    }

    void register_pps_segment(const ebc::acquisition::EventBlockRef &block) {
        std::lock_guard<std::mutex> guard(scientific_mutex_);
        pps_writer_segment_ = block->metadata().segment;
        pps_writer_origin_ = block->first_camera_us();
    }

    void update_writer_segment(
        const ebc::acquisition::EventBlockRef &block) {
        if (!has_scientific_writer()) {
            return;
        }
        const auto &metadata = block->metadata();
        if (!have_direct_writer_segment_ ||
            direct_writer_segment_ != metadata.segment) {
            if (have_direct_writer_segment_ &&
                !scientific_writer_->try_end_segment(
                    direct_writer_segment_, direct_writer_last_source_)) {
                throw std::runtime_error(
                    "scientific writer rejected a continuous timing-segment end: " +
                    scientific_writer_->error());
            }
            if (!scientific_writer_->try_begin_segment(
                    metadata.segment, block->first_camera_us(),
                    timeline_.session_time_us(metadata.segment, block->first_camera_us()),
                    metadata.first_event_index)) {
                throw std::runtime_error(
                    "scientific writer rejected a continuous timing-segment start: " +
                    scientific_writer_->error());
            }
            register_pps_segment(block);
            write_starting_profile(block);
            direct_writer_segment_ = metadata.segment;
            have_direct_writer_segment_ = true;
        }
        direct_writer_last_source_ = block->end_event_index();
    }

    void preview_loop() noexcept {
        std::uint64_t segment = 0;
        std::uint64_t next_source = 0;
        bool have_segment = false;
        std::vector<Metavision::EventCD> events;
        events.reserve(events_per_slot);
        while (const auto block = preview_queue_.wait_pop()) {
            if (!preview_enabled_.load(std::memory_order_relaxed) ||
                preview_shed_.load(std::memory_order_relaxed)) {
                continue;
            }
            try {
                events.clear();
                for (const auto &event : block->events()) {
                    events.emplace_back(event.x, event.y,
                                        static_cast<short>(event.polarity),
                                        event.camera_us);
                }
                std::lock_guard<std::mutex> guard(frame_mutex_);
                if (!have_segment || segment != block->metadata().segment ||
                    next_source != block->metadata().first_event_index) {
                    frame_generator_.reset();
                    segment = block->metadata().segment;
                    have_segment = true;
                }
                frame_generator_.process_events(events.cbegin(), events.cend());
                next_source = block->end_event_index();
            } catch (const std::exception &error) {
                record_processing_error(error);
            }
        }
    }

    void record_processing_error(const std::exception &error) noexcept {
        processing_failures_.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard<std::mutex> guard(error_mutex_);
        last_error_ = error.what();
    }

    Metavision::PeriodicFrameGenerationAlgorithm &frame_generator_;
    std::atomic<bool> &preview_enabled_;
    ebc::acquisition::EventBlockPool pool_;
    ebc::acquisition::LossLedger pool_losses_;
    ebc::acquisition::BoundedEventQueue preview_queue_;
    ebc::acquisition::BoundedEventQueue science_queue_;
    ebc::acquisition::UnfilteredRingBuffer ring_;
    bool scientific_continuous_;
    const bool detection_enabled_;
    const std::uint16_t width_, height_;
    const ebc::recording::ScientificWriterInitialMetadata scientific_metadata_;
    struct ScientificRequest {
        std::filesystem::path path;
        bool continuous;
        int compression;
        std::uint64_t boundary;
    };
    std::mutex scientific_mutex_;
    std::optional<ScientificRequest> scientific_request_;
    RecordingStatus scientific_status_;
    std::shared_ptr<Writer> published_writer_;
    std::uint64_t scientific_generation_{0};
    bool published_continuous_{false};
    std::optional<std::uint64_t> scientific_stop_boundary_;
    std::string scientific_transport_error_;
    std::future<std::pair<WriterMetrics, std::string>> scientific_close_;
    WriterMetrics last_scientific_metrics_;
    bool last_scientific_failed_{false};
    bool had_scientific_writer_{false};
    std::uint64_t writer_input_losses_{0};
    std::uint64_t writer_processing_failures_{0};
    std::uint64_t writer_history_losses_{0};
    std::uint64_t writer_generation_{0};
    std::optional<ebc::profiles::DetectionProfile> starting_profile_;
    const ebc::performance::LiveConfig performance_config_;
    std::atomic<ebc::performance::OverloadPolicy> overload_policy_;
    ebc::bias::LiveController *const bias_;
    std::chrono::milliseconds science_test_stall_;
    std::int64_t science_start_ns_{0};
    std::function<void(std::uint64_t)> timing_segment_sink_;
    std::function<void()> raw_gap_sink_;
    std::function<void(const ebc::acquisition::EventBlockRef &)>
        observation_audit_sink_;
    ebc::profiles::LiveProfiles &profiles_;
    std::mutex dark_mutex_;
    std::optional<ebc::detection::DarkPixelSurvey> dark_survey_;
    std::atomic<bool> dark_running_{false};
    std::uint64_t dark_losses_{0};
    std::int64_t dark_from_ns_{0};
    std::string dark_status_;
    bool dark_success_{false};
    std::uint64_t idle_segment_{0};
    std::int64_t idle_camera_us_{-1};
    std::function<void(const ebc::recording::ProfileRevision &)> profile_audit_sink_;
    const bool measure_work_;
    const TriggerObserver trigger_observer_;
    std::int64_t trigger_block_receipt_ns_{0};
    const std::size_t writer_queue_commands_;
    const std::size_t validation_lunar_history_limit_;
    std::unique_ptr<ebc::recording::WindowAudit> window_audit_;
    bool audit_failure_reported_{false};
    std::atomic<bool> audit_input_interrupted_{false};
    std::shared_ptr<Writer> scientific_writer_;
    std::shared_ptr<ebc::processing::LiveSciencePipeline> science_pipeline_;
    std::shared_ptr<ebc::processing::LiveSciencePipeline> published_pipeline_;
    ebc::performance::Monitor monitor_;
    ebc::acquisition::DecodedEventSource source_;
    std::array<std::uint64_t, 24> callback_latency_{};
    std::uint64_t callback_count_{0};
    std::uint64_t callback_total_ns_{0};
    std::int64_t callback_max_ns_{0};
    std::mutex performance_mutex_;
    std::condition_variable performance_wake_;
    std::thread performance_worker_;
    ebc::performance::LiveSnapshot performance_snapshot_;
    std::atomic<bool> preview_shed_{false};
    std::atomic<bool> skip_detection_{false};
    std::atomic<std::uint64_t> request_fallback_{0};
    std::atomic<bool> fallback_active_{false};
    std::atomic<std::int64_t> heartbeat_ns_{-1};
    std::atomic<std::int64_t> segment_span_us_{0};
    std::atomic<std::uint64_t> skipped_detection_bins_{0};
    std::atomic<std::uint64_t> live_candidates_{0};
    std::uint64_t processed_events_{0};
    std::uint64_t observed_written_{0};
    std::uint64_t last_raw_session_{0};
    std::uint64_t last_scientific_generation_{0};
    std::uint64_t previous_disk_raw_session_{0};
    std::uint64_t previous_disk_scientific_generation_{0};
    std::uint64_t previous_disk_bytes_{0};
    std::int64_t previous_performance_ns_{0};
    std::int64_t next_performance_report_ns_{0};
    std::int64_t recording_started_ns_{0};
    std::int64_t peak_sampled_lag_us_{0};
    std::int64_t peak_sampled_recording_lag_us_{0};
    std::clock_t previous_cpu_{0};
    ebc::performance::BacklogHysteresis science_backlog_;
    bool previous_skip_{false};
    bool previous_bias_pressure_{false};
    bool applying_realtime_skip_{false};
    ebc::performance::WarningLevel previous_warning_{ebc::performance::WarningLevel::Normal};
    ebc::performance::RecordingIntegrity previous_integrity_{ebc::performance::RecordingIntegrity::NotRecording};
    std::thread preview_worker_;
    std::thread science_worker_;
    std::mutex frame_mutex_;
    std::mutex error_mutex_;
    std::string last_error_;
    std::atomic<std::uint64_t> callback_failures_{0};
    std::atomic<std::uint64_t> processing_failures_{0};
    std::atomic<bool> stopped_{false};
    ebc::timing::SessionTimeline timeline_{1'000'000, false};
    std::uint64_t direct_writer_segment_{0};
    std::uint64_t direct_writer_last_source_{0};
    std::uint64_t pps_writer_segment_{std::numeric_limits<std::uint64_t>::max()};
    std::int64_t pps_writer_origin_{0};
    std::int64_t trigger_segment_hint_{-1};
    std::int64_t trigger_segment_origin_us_{0};
    std::int64_t last_external_trigger_us_{-1};
    bool have_direct_writer_segment_{false};
};

struct CameraStopGuard {
    Metavision::Camera &camera;
    ~CameraStopGuard() noexcept {
        try {
            if (camera.is_running()) {
                camera.stop();
            }
        } catch (...) {
        }
    }
};

struct GnssStopGuard {
    GNSS &gnss;
    ~GnssStopGuard() noexcept { gnss.stop(); }
};

} // namespace

/*****************************************************************************/
/* Class                                                                      */
/*****************************************************************************/
EBCSyncCapture::EBCSyncCapture() : lifecycle(*this, true)
{
};

EBCSyncCapture::~EBCSyncCapture()
{
    this->stop();
};
void EBCSyncCapture::run(std::chrono::milliseconds autoExit, bool startPreview,
                         bool startDetection,
                         const std::optional<std::filesystem::path> &scientificOutput,
                         bool continuousHdf5,
                         const std::optional<std::filesystem::path> &rawRecordingRoot,
                         std::uintmax_t rawReserveBytes, std::chrono::milliseconds rawCycle,
                         ebc::recording::ObservationMetadata observingMetadata,
                         std::optional<std::filesystem::path> detectionProfile,
                         int hdf5Compression, ebc::performance::LiveConfig performanceConfig,
                         ebc::performance::ValidationStalls validationStalls,
                         std::optional<std::filesystem::path> biasCalibration,
                         ebc::bias::Mode biasMode,
                         std::optional<std::filesystem::path> pidLogPath,
                         ebc::profiles::ApplicationSettings settings,
                         int validationUiDelayMs,
                         std::optional<std::filesystem::path> ppsEpochFifo,
                         std::chrono::milliseconds validationHdf5Cycle,
                         bool validationReconnect, bool validationPps,
                         std::optional<std::chrono::milliseconds> rawGap,
                         ebc::desktop::RunControls run_controls,
                         const std::optional<std::filesystem::path> &validation_camera_raw,
                         const std::optional<std::filesystem::path> &recovery_audit)
{
    this->observingMetadata = std::move(observingMetadata);
    this->rawReserveBytes = rawReserveBytes;
    this->rawCycle = rawCycle;
    this->rawGap = rawGap;
    this->accumulationTimeUs = settings.preview_window_us;
    this->fps = settings.preview_fps;
    controls.tab = settings.selected_tab;
    controls.preview_window_us = settings.preview_window_us;
    controls.preview_fps = settings.preview_fps;
    controls.launch_mode = settings.launch_recording_mode;
    controls.compression = settings.compression;
    controls.settings_status = settings.error;
    if (!settings.raw_directory.empty() && std::filesystem::is_directory(settings.raw_directory))
        controls.directory = settings.raw_directory;
    this->ppsSync.startSegment(0);
    this->isTransmissionEnabled.store(startPreview);

    const auto open_camera = [fixture = validation_camera_raw](const std::string &serial) {
        if (!fixture) {
            return serial.empty() ? Metavision::Camera::from_first_available() : Metavision::Camera::from_serial(serial);
        }
        Metavision::FileConfigHints hints;
        hints.time_shift(false).real_time_playback(true);
        hints.set("index", false);
        return Metavision::Camera::from_file(fixture->string(), hints);
    };
    this->camera = open_camera("");
    if (validation_camera_raw) {
        this->observingMetadata.target = "Validation RAW replay";
        std::cerr << "Validation RAW source " << *validation_camera_raw << '\n';
    }
    std::atomic<bool> camera_ready{false};
    auto *biases = this->camera.get_device().get_facility<Metavision::I_LL_Biases>();
    if (!biases && (biasCalibration || biasMode != ebc::bias::Mode::Manual))
        throw std::runtime_error("this camera does not expose the contrast bias facility");
    const auto calibration = biasCalibration ? ebc::bias::LiveCalibration::load(*biasCalibration,
        camera.get_camera_configuration().serial_number) : ebc::bias::LiveCalibration{};
    std::unique_ptr<ebc::bias::MetavisionHardware> bias_hardware;
    std::unique_ptr<ebc::bias::DiagnosticLog> pid_log;
    std::unique_ptr<ebc::bias::LiveController> live_bias;
    if (biases) {
        bias_hardware = std::make_unique<ebc::bias::MetavisionHardware>(*biases, calibration.directions);
        const auto header = ebc::bias::log_header(calibration.controller, *bias_hardware,
                                                  camera.get_camera_configuration().serial_number);
        const auto log_path = pidLogPath ? *pidLogPath :
            default_pid_log(header.at("started_utc_ns").get<std::int64_t>());
        pid_log = std::make_unique<ebc::bias::DiagnosticLog>(log_path, header);
        this->observingMetadata.pid_diagnostic_log = pid_log->path().string();
        std::cout << "PID diagnostic log " << pid_log->path() << '\n';
        live_bias = std::make_unique<ebc::bias::LiveController>(*bias_hardware,
            this->cameraBiasMutex, calibration.controller, calibration.overload_target_eps,
            [&camera_ready] { return camera_ready.load(); },
            [log = pid_log.get()](const auto &iteration) { log->append(ebc::bias::iteration_row(iteration)); },
            [log = pid_log.get()](const auto &result) {
                nlohmann::json readback = nlohmann::json::object();
                for (const auto &[name, value] : result.readback)
                    readback[name] = ebc::bias::optional_value(value);
                log->append({{"type", "restore"}, {"requested", result.requested}, {"readback", readback},
                             {"success", result.succeeded}, {"monotonic_ns", ebc::bias::monotonic_now_ns()}});
                std::cerr << (result.succeeded ? "Original contrast bias readback verified"
                                              : "Original contrast bias restore failed") << '\n';
            });
        if (!live_bias->request_mode(biasMode))
            throw std::invalid_argument("automatic bias mode requires calibrated limits covering the current settings");
    }

    /* Setup the way to generate the display of the frames */
    auto frame_gen = Metavision::PeriodicFrameGenerationAlgorithm(
        camera.geometry().width(),
        camera.geometry().height(),
        this->accumulationTimeUs, 
        this->fps);
    if (camera.geometry().width() <= 0 || camera.geometry().height() <= 0 ||
        camera.geometry().width() > std::numeric_limits<std::uint16_t>::max() ||
        camera.geometry().height() > std::numeric_limits<std::uint16_t>::max())
    {
        throw std::runtime_error("camera geometry cannot be represented by the event transport");
    }
    const auto width = static_cast<std::uint16_t>(camera.geometry().width());
    const auto height = static_cast<std::uint16_t>(camera.geometry().height());
    const auto history = LiveProcessing::required_history_us;
    const auto mask_serial = camera.get_camera_configuration().serial_number;
    const auto verify_mask = [this, &mask_serial, width, height, &validation_camera_raw](
        const std::shared_ptr<const ebc::detection::HotPixelCalibration> &mask) {
        if (!mask) return;
        if (mask->width != width || mask->height != height ||
            (!validation_camera_raw && mask->serial != mask_serial))
            throw std::invalid_argument("Hot-pixel mask does not match the connected camera");
        if (!validation_camera_raw) {
            std::lock_guard<std::mutex> guard(this->cameraBiasMutex);
            const auto *facility = camera.get_device().get_facility<Metavision::I_LL_Biases>();
            if (!facility || facility->get_all_biases() != mask->biases)
                throw std::invalid_argument("Hot-pixel mask was calibrated at different camera biases");
        }
    };
    auto initial = ebc::profiles::defaults().front();
    if (detectionProfile) {
        initial = ebc::profiles::load(*detectionProfile, width, height, history);
        verify_mask(initial.calibrated_mask);
    }
    else if (!settings.detection_profile.is_null()) {
        try {
            auto saved = ebc::profiles::from_json(settings.detection_profile);
            ebc::profiles::validate(saved, width, height, history);
            try { verify_mask(saved.calibrated_mask); }
            catch (const std::exception &error) {
                saved.calibrated_mask.reset();
                settings.error = error.what();
            }
            initial = std::move(saved);
        } catch (const std::exception &error) {
            settings.error = std::string("Saved profile: ") + error.what();
        }
    }
    const bool detectionEnabled = startDetection || recovery_audit || (scientificOutput && !continuousHdf5);
    ebc::profiles::LiveProfiles profiles(initial, width, height, history,
                                          validation_camera_raw ? std::string{} : mask_serial, verify_mask);
    controls.profiles = &profiles;
    controls.width = width;
    controls.height = height;
    controls.history_us = history;
    controls.profile_status = detectionEnabled ? initial.name : "Detection idle";
    this->detectionConfiguration = nlohmann::json{{"enabled", detectionEnabled},
        {"profile", ebc::profiles::to_json(profiles.initial())}}.dump();
    LiveProcessing live_processing(
        static_cast<std::uint16_t>(camera.geometry().width()),
        static_cast<std::uint16_t>(camera.geometry().height()), frame_gen,
        this->isTransmissionEnabled, startDetection, scientificOutput,
        continuousHdf5, hdf5Compression, performanceConfig, validationStalls, live_bias.get(),
        [&] {
            ebc::recording::ScientificWriterInitialMetadata metadata;
            const auto &configuration = camera.get_camera_configuration();
            metadata.camera_configuration_json =
                nlohmann::json{{"serial_number", configuration.serial_number},
                               {"firmware_version", camera_firmware(camera)},
                               {"event_encoding", configuration.data_encoding_format},
                               {"sensor_width", camera.geometry().width()},
                               {"sensor_height", camera.geometry().height()}}
                    .dump();
            metadata.filter_configuration_json = this->detectionConfiguration;
            metadata.observation_json =
                nlohmann::json{
                    {"event_source", validation_camera_raw ? "validation RAW replay" : "live camera"},
                    {"session_time_basis",
                     "camera elapsed time with host monotonic gaps across segment resets"},
                    {"session_time_basis_uncertainty",
                     "transport latency is uncalibrated"},
                    {"absolute_utc_status", validationPps ? "simulated PPS validation only" : ppsEpochFifo ?
                     "explicit receiver epoch FIFO enabled, anchors require valid matches" :
                     "unavailable without pulse-specific epochs; GPSD TPV reports are logged independently"},
                    {"profile_engine", "timestamp_surface_single_bin"},
                    {"recording_mode", continuousHdf5 ? "continuous_unfiltered"
                                                       : "triggered_unfiltered"}}
                    .dump();
            return metadata;
        }(),
        [this](std::uint64_t segment) { this->ppsSync.startSegment(segment); },
        [this] { this->pendingRawOverflow = true; },
        [this](const ebc::acquisition::EventBlockRef &block) {
            this->auditBlock(block);
        }, profiles, [this](const ebc::recording::ProfileRevision &revision) {
            std::lock_guard<std::mutex> guard(this->recordingAuditMutex);
            this->currentDetectionRevision = revision;
            this->detectionConfiguration = revision.json;
            if (this->rawWriter && this->recordingAudit)
                this->recordingAudit->try_profile_revision(revision);
        }, false, {}, recovery_audit);
    controls.triggered_hdf5 = scientificOutput ? !continuousHdf5 : settings.triggered_hdf5;
    auto hdf5_sequence = std::uint64_t{0};
    controls.toggle_hdf5 = [this, &live_processing, &hdf5_sequence] {
        using Phase = LiveProcessing::RecordingPhase;
        const auto phase = live_processing.scientific_status().phase;
        if (phase == Phase::Recording) {
            live_processing.stop_scientific();
            return;
        }
        if (phase == Phase::Starting || phase == Phase::Finalizing || !lifecycle.stream_running()) return;
        std::error_code error;
        if (!std::filesystem::is_directory(controls.directory, error)) {
            controls.hdf5_status = "Select an existing recording directory";
            return;
        }
        const auto utc_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        const auto file = controls.directory / ("EBC-" + std::to_string(utc_ns) + "-" +
            std::to_string(::getpid()) + "-" + std::to_string(++hdf5_sequence) + ".h5");
        live_processing.start_scientific(file, !controls.triggered_hdf5, controls.compression);
    };

    controls.change_preview_rate = [this, &live_processing](int value) {
        live_processing.set_preview_fps(value);
        controls.preview_fps = this->fps = value;
    };
    controls.overload_policy = static_cast<int>(live_processing.policy());
    controls.change_policy = [this, &live_processing](int selected) {
        live_processing.set_policy(static_cast<ebc::performance::OverloadPolicy>(selected));
        controls.overload_policy = selected;
    };
    const auto save_settings = [this, &settings, &live_processing, initial_tab = settings.selected_tab,
                                validationUiDelayMs] {
        settings.preview_window_us = controls.preview_window_us;
        settings.preview_fps = controls.preview_fps;
        settings.selected_tab = validationUiDelayMs ? initial_tab : controls.tab;
        settings.raw_directory = controls.directory.string();
        settings.triggered_hdf5 = controls.triggered_hdf5;
        settings.launch_recording_mode = controls.launch_mode;
        settings.compression = controls.compression;
        settings.overload_policy = live_processing.policy() == ebc::performance::OverloadPolicy::Preserve ?
            "preserve" : "realtime";
        std::string configuration_json;
        {
            std::lock_guard<std::mutex> guard(this->recordingAuditMutex);
            configuration_json = this->detectionConfiguration;
        }
        const auto configuration = nlohmann::json::parse(configuration_json);
        settings.detection_profile = configuration.contains("profile") ? configuration.at("profile") : configuration;
        settings.save();
    };
    controls.save_settings = [this, save_settings, &settings] {
        try {
            save_settings();
            settings.error.clear();
            controls.settings_status = "Settings saved";
        } catch (const std::exception &error) {
            controls.settings_status = error.what();
        }
    };

    controls.bias_mode = static_cast<int>(biasMode);
    controls.pid = live_bias.get();
    controls.gains = {calibration.controller.kp, calibration.controller.ki, calibration.controller.kd};
    controls.bias_restore_available = live_bias && live_bias->eligible();
    controls.bias_status = live_bias && live_bias->eligible() ? "Manual" : "Calibration required for automatic modes";
    controls.pointing = [controller = live_bias.get()](bool moving) {
        if (controller) controller->pointing(moving);
    };
    using Mask = std::shared_ptr<const ebc::detection::HotPixelCalibration>;
    Mask previous_mask;
    std::optional<Mask> mask_before_survey;
    std::string mask_message;
    std::chrono::steady_clock::time_point dark_deadline;
    std::chrono::steady_clock::time_point next_dark_light_check;
    const auto dark_illumination = [this] {
        try {
            if (auto *monitor = camera.get_device().get_facility<Metavision::I_Monitoring>())
                return monitor->get_illumination();
        } catch (const std::exception &) {
            // Readback is optional; the survey also checks event coverage and activity.
        }
        return -1;
    };
    const auto require_fixed_biases = [this] {
        if (!controls.streaming || (controls.bias_mode != static_cast<int>(ebc::bias::Mode::Manual) &&
                                   controls.bias_mode != static_cast<int>(ebc::bias::Mode::Locked)))
            throw std::runtime_error("Connect the camera and use Manual or Locked bias mode");
    };
    controls.calibrate_hot_pixels = [&, this](double rate) {
        try {
            require_fixed_biases();
            if (live_processing.dark_running()) return;
            if (dark_illumination() > 0)
                throw std::runtime_error("Camera reports light during dark calibration; cover the lens fully and retry");
            ebc::detection::HotPixelCalibration settings;
            settings.serial = mask_serial;
            settings.width = width;
            settings.height = height;
            settings.minimum_rate = rate;
            settings.created_utc_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            {
                std::lock_guard<std::mutex> guard(this->cameraBiasMutex);
                const auto *facility = camera.get_device().get_facility<Metavision::I_LL_Biases>();
                if (!facility) throw std::runtime_error("Camera bias readback is unavailable");
                settings.biases = facility->get_all_biases();
            }
            live_processing.start_dark_survey(std::move(settings));
            mask_before_survey = controls.hot_pixels;
            mask_message.clear();
            const auto now = std::chrono::steady_clock::now();
            dark_deadline = now + std::chrono::seconds(45);
            next_dark_light_check = now + std::chrono::seconds(2);
        } catch (const std::exception &error) { mask_message = error.what(); }
    };
    controls.cancel_hot_pixels = [&] {
        live_processing.cancel_dark_survey("Dark capture cancelled");
        mask_message.clear();
    };
    const auto stage_mask = [&](Mask next) {
        require_fixed_biases();
        if (live_processing.dark_running()) throw std::runtime_error("Cancel the dark capture first");
        verify_mask(next);
        profiles.stage_mask(next);
        previous_mask = controls.hot_pixels;
        mask_message = "Mask change pending next detection-bin boundary";
    };
    controls.clear_hot_pixels = [&] {
        try { stage_mask({}); }
        catch (const std::exception &error) { mask_message = error.what(); }
    };
    controls.restore_hot_pixels = [&] {
        try { stage_mask(previous_mask); }
        catch (const std::exception &error) { mask_message = error.what(); }
    };
    controls.load_hot_pixels = [&](const std::filesystem::path &path) {
        try {
            if (std::filesystem::file_size(path) > (2U << 20))
                throw std::runtime_error("Hot-pixel mask file exceeds 2 MiB");
            std::ifstream file(path);
            stage_mask(ebc::detection::read_hot_pixels(nlohmann::json::parse(file)));
        } catch (const std::exception &error) { mask_message = error.what(); }
    };
    controls.restore_biases = [controller = live_bias.get(), &live_processing] {
        if (controller && !live_processing.dark_running()) controller->request_restore();
    };
    controls.change_bias_mode = [this, controller = live_bias.get(), &live_processing](int mode) {
        if (!controller || live_processing.dark_running()) return;
        if (controller->request_mode(static_cast<ebc::bias::Mode>(mode)))
            controls.bias_mode = mode;
        else
            controls.bias_status = "Automatic modes require a verified camera calibration";
    };
    std::function<void()> recover_camera;
    controls.close_requested = [] { return shutdown_requested != 0; };
    controls.tick = [this, &live_processing, &profiles, controller = live_bias.get(),
                     validationHdf5Cycle, validationUiDelayMs, validationPps, &recover_camera,
                     &previous_mask, &mask_before_survey, &mask_message, &dark_deadline,
                     &next_dark_light_check, &dark_illumination,
                     last_timing_quality = ebc::timing::Quality::Invalid,
                     last_gui_warning = ebc::performance::WarningLevel::Normal,
                     last_gui_integrity = ebc::performance::RecordingIntegrity::NotRecording,
                     next_hdf5_cycle = std::chrono::steady_clock::now() + validationHdf5Cycle,
                     validation_recordings = 0, validation_profile_changed = false,
                     next_update = std::chrono::steady_clock::time_point{}, validation_tab = 0]() mutable {
        recover_camera();
        this->poll_observation();
        const auto now = std::chrono::steady_clock::now();
        if (now < next_update) return;
        next_update = now + std::chrono::milliseconds(200);
        if (validationUiDelayMs) {
            controls.tab = validation_tab;
            validation_tab = (validation_tab + 1) % 6;
            std::this_thread::sleep_for(std::chrono::milliseconds(validationUiDelayMs));
        }
        controls.profile_status = profiles.status();
        if (live_processing.dark_running() && (!controls.streaming || now >= dark_deadline))
            live_processing.cancel_dark_survey(!controls.streaming ? "Camera disconnected during dark capture" :
                "Dark capture timed out before three complete windows; check the camera stream");
        if (live_processing.dark_running() && now >= next_dark_light_check) {
            next_dark_light_check = now + std::chrono::seconds(2);
            if (dark_illumination() > 0)
                live_processing.cancel_dark_survey("Camera reports light during dark calibration; cover the lens fully and retry");
        }
        controls.dark_running = live_processing.dark_running();
        const auto mask_profile = profiles.active().value_or(profiles.initial());
        const auto [survey_status, survey_success] = live_processing.dark_status();
        if (mask_before_survey && !controls.dark_running) {
            if (survey_success) previous_mask = *mask_before_survey;
            mask_before_survey.reset();
        }
        controls.hot_pixels = mask_profile.calibrated_mask;
        controls.hot_pixels_enabled = mask_profile.hot_pixels.enabled;
        controls.hot_restore_available = previous_mask && previous_mask != controls.hot_pixels;
        if (mask_message == "Mask change pending next detection-bin boundary" && !profiles.has_pending())
            mask_message = "Mask change applied";
        controls.hot_pixel_status = mask_message.empty() ? survey_status : mask_message;
        const auto timing = this->ppsSync.statusAtMonotonic(
            std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count());
        controls.timing_quality = validationPps ? "Simulated PPS " +
            std::string(ebc::timing::to_string(timing.time.quality)) : timing.time.utc_ns ?
            std::string(ebc::timing::to_string(timing.time.quality)) : "GNSS UTC unavailable | host receipt";
        if (validationPps && timing.time.quality != last_timing_quality) {
            std::cerr << controls.timing_quality << '\n';
            last_timing_quality = timing.time.quality;
        }
        if (controller) {
            const auto state = controller->latest();
            if (state.sample.monotonic_ns > 0) {
                controls.bias_mode = static_cast<int>(state.decision.mode);
                const bool editable = controls.streaming && !controls.dark_running && controller->manual_edits_permitted();
                for (auto &field : controls.biases) field.writable = editable && field.limits.has_value();
                if (state.actual_on) controls.biases[0].readback = state.actual_on;
                if (state.actual_off) controls.biases[1].readback = state.actual_off;
                const auto error = controller->error();
                if (!error.empty()) controls.bias_status = error;
                else if (state.decision.mode == ebc::bias::Mode::Locked) controls.bias_status = "Locked";
                else if (controller->eligible()) controls.bias_status =
                    state.decision.inhibited ? state.decision.inhibition_reason : "Control active";
            }
        }
        controls.performance = live_processing.performance();
        using Phase = LiveProcessing::RecordingPhase;
        const auto hdf5 = live_processing.scientific_status();
        controls.hdf5_busy = hdf5.phase == Phase::Starting || hdf5.phase == Phase::Finalizing;
        controls.hdf5_recording = hdf5.phase == Phase::Recording;
        if (hdf5.phase != Phase::Idle) {
            const char *label = hdf5.phase == Phase::Starting ? "Starting HDF5 " :
                hdf5.phase == Phase::Recording ? "Recording HDF5 " :
                hdf5.phase == Phase::Finalizing ? "Finalizing HDF5 " :
                hdf5.phase == Phase::Complete ? "Complete HDF5 " : "Incomplete HDF5 ";
            controls.hdf5_status = label + hdf5.path.filename().string();
            controls.hdf5_details = hdf5.error.empty() ? hdf5.path.string() : hdf5.error;
        }
        if (validationHdf5Cycle.count() && now >= next_hdf5_cycle && !controls.hdf5_busy &&
            (controls.hdf5_recording || validation_recordings < 4)) {
            if (controls.hdf5_recording && validation_recordings == 2 && !validation_profile_changed) {
                auto profile = profiles.active().value_or(profiles.initial());
                profile.name += " revised";
                profiles.stage(std::move(profile));
                validation_profile_changed = true;
            } else {
                if (!controls.hdf5_recording) controls.triggered_hdf5 = validation_recordings++ % 2;
                controls.toggle_hdf5();
            }
            next_hdf5_cycle = now + validationHdf5Cycle;
        }
        const auto &metrics = controls.performance.metrics;
        if (validationUiDelayMs && (metrics.warning != last_gui_warning ||
                                   metrics.recording_integrity != last_gui_integrity)) {
            static constexpr std::array warnings{"Normal", "Advisory", "Warning", "Critical"};
            static constexpr std::array integrity{"Idle", "Active", "Active", "At risk", "FAILED"};
            write_status_line(std::string("GUI status ") + warnings.at(static_cast<std::size_t>(metrics.warning)) +
                " | " + integrity.at(static_cast<std::size_t>(metrics.recording_integrity)) +
                " preview=" + std::to_string(controls.preview));
            last_gui_warning = metrics.warning;
            last_gui_integrity = metrics.recording_integrity;
        }
    };

    CameraStopGuard camera_stop_guard{this->camera};
    GnssStopGuard gnss_stop_guard{this->gnss};
    if (!validation_camera_raw) {
        this->gnss.start([this, &live_processing](const GNSSSnapshot &snapshot) {
            live_processing.submit_gnss(snapshot);
            this->auditGnss(snapshot);
        });
    }

    if (run_controls) {
        frame_gen.set_output_callback([this](Metavision::timestamp, cv::Mat &frame) {
            controls.frames.publish(frame);
        });
    }

    const auto attach_camera_callbacks = [this, &live_processing, validationPps, &validation_camera_raw] {
        this->camera.add_runtime_error_callback([this](const Metavision::CameraException &error) {
            std::lock_guard<std::mutex> guard(this->cameraFaultMutex);
            if (this->cameraFault.empty()) this->cameraFault = error.what();
        });
        camera.cd().add_callback(
        [&live_processing]
        (const Metavision::EventCD *begin,
        const Metavision::EventCD *end)
        {
            live_processing.submit(begin, end);
        });
        // OpenEB calls RAW callbacks after all decoded callbacks for that buffer.
        // Commit the raw bytes and their decoded audit together at this boundary.
        camera.raw_data().add_callback([this, &live_processing](const std::uint8_t *data, std::size_t size) {
            live_processing.stream_heartbeat();
            {
                std::lock_guard<std::mutex> guard(this->recordingAuditMutex);
                if (this->rawWriter && this->recordingAudit) {
                    std::optional<ebc::performance::StageSample> progress;
                    if (!this->pendingRawBlocks.empty() && !this->pendingRawOverflow) {
                        const auto &last = this->pendingRawBlocks.back();
                        progress = ebc::performance::StageSample{last->metadata().segment,
                            last->last_camera_us(), last->metadata().receipt_monotonic_ns,
                            last->end_event_index() - this->pendingRawBlocks.front()->metadata().first_event_index};
                    }
                    if (!this->rawWriter->try_buffer(data, size, progress) || this->pendingRawOverflow)
                        this->recordingAudit->try_block(nullptr);
                    else
                        this->rawPayloadBytes += size;
                    for (const auto &block : this->pendingRawBlocks)
                        this->recordingAudit->try_block(block);
                }
            }
            this->pendingRawBlocks.clear();
            this->pendingRawBytes = 0;
            this->pendingRawOverflow = false;
        });

        if (validationPps || validation_camera_raw) return;
        /* ENABLE CAMERA PPS */
        auto *triggerIn = this->camera.get_device().get_facility<Metavision::I_TriggerIn>();
        if (triggerIn == nullptr)
        {
            std::cerr << "Camera does not expose an external trigger input facility" << std::endl;
        }
        else if (!triggerIn->enable(Metavision::I_TriggerIn::Channel::Main))
        {
            std::cerr << "Failed to enable the main external trigger input" << std::endl;
        }
        if (triggerIn != nullptr)
        {
            const auto channels = triggerIn->get_available_channels();
            const auto main = channels.find(Metavision::I_TriggerIn::Channel::Main);
            const short ppsChannel = main == channels.end() ? -1 : main->second;
            this->camera.ext_trigger().add_callback(
                [this, &live_processing, ppsChannel](const Metavision::EventExtTrigger *begin,
                       const Metavision::EventExtTrigger *end)
            {
                for (const Metavision::EventExtTrigger *ev = begin; ev < end; ++ev)
                {
                    const auto receipt = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now().time_since_epoch()).count();
                    live_processing.submit_external_trigger(*ev, receipt);
                    if (ev->p == 1 && ev->id == ppsChannel)
                    {
                        const auto snapshot =
                            this->ppsSync.observeRisingEdge(ev->t, receipt);
                        this->auditPps(ev->t, receipt, snapshot);
                    }
                }
            });
        }

    };
    attach_camera_callbacks();

    std::unique_ptr<ebc::timing::EpochInput> epoch_input;
    if (ppsEpochFifo) {
        epoch_input = std::make_unique<ebc::timing::EpochInput>(*ppsEpochFifo,
            [this, &live_processing](const auto &message) {
                const auto association = this->ppsSync.associateEpochDetailed(message);
                if (!association.anchor) {
                    std::cerr << "PPS epoch rejected status=" << static_cast<int>(association.status) << '\n';
                    return;
                }
                const auto &anchor = *association.anchor;
                live_processing.submit_epoch(association);
                ebc::recording::AuditPpsSample sample;
                sample.segment = anchor.segment;
                sample.camera_us = anchor.camera_us;
                sample.receipt_monotonic_ns = message.receipt_monotonic_ns;
                sample.utc_ns = anchor.utc_ns;
                sample.uncertainty_ns = anchor.uncertainty_ns;
                sample.interval_us = association.intervalUs;
                sample.jitter_us = association.jitterUs;
                sample.quality = std::string(ebc::timing::to_string(association.quality));
                sample.association_status = "matched";
                std::lock_guard<std::mutex> guard(this->recordingAuditMutex);
                if (this->recordingAudit) this->recordingAudit->try_pps(std::move(sample));
            },
            [](const auto &message) { std::cerr << "PPS epoch input " << message << '\n'; });
    }

    // Keep one camera stream alive for the lifetime of the connection. Preview
    // and RAW recording are consumers of this stream and must not reset its
    // timestamp domain when either consumer is toggled.
    if (!this->lifecycle.connect().ok)
    {
        throw std::runtime_error("failed to enter the connected camera state");
    }
    const auto streamStarted = this->lifecycle.start_streaming();
    if (!streamStarted.ok)
    {
        throw std::runtime_error("failed to start the continuous camera stream: " +
                                 (this->backendFailure.empty() ? streamStarted.message
                                                               : this->backendFailure));
    }
    if (startPreview && !this->lifecycle.set_preview(true).ok)
    {
        throw std::runtime_error("failed to enable the initial preview");
    }

    camera_ready.store(true);
    /* Set the camera name */
    this->cameraName = validation_camera_raw ? "Validation RAW replay" : camera.get_camera_configuration().serial_number;
    controls.toggle_preview = [this, &live_processing] {
        if (isTransmissionEnabled.load()) {
            this->stopTransmission();
            live_processing.reset_preview();
            controls.frames.take();
        } else {
            this->startTransmission();
        }
        refresh_capture_state();
    };
    controls.toggle_raw = [this] {
        if (isRecordingEnabled.load()) this->stopRecording();
        else this->startRecording();
        refresh_capture_state();
    };
    controls.change_bias = [this, controller = live_bias.get(), &live_processing](std::size_t index, int value) {
        const auto &field = controls.biases.at(index);
        if (!lifecycle.stream_running() || live_processing.dark_running() || !field.writable || !field.limits) return;
        const auto [minimum, maximum] = *field.limits;
        if (value < minimum || value > maximum || field.readback == value) return;
        auto *facility = camera.get_device().get_facility<Metavision::I_LL_Biases>();
        if (!facility || !setBiasWithHistory(*facility, manual_bias_names.at(index), value, controller))
            controls.bias_status = std::string("Could not apply ") + manual_bias_names.at(index);
        refresh_capture_state();
    };
    controls.change_preview_window = [this, &live_processing](int value) {
        controls.preview_window_us = this->accumulationTimeUs = value;
        live_processing.set_accumulation_time(this->accumulationTimeUs);
    };

    if (rawRecordingRoot) {
        controls.directory = *rawRecordingRoot;
        if (!this->startRecording()) throw std::runtime_error("failed to start requested RAW recording");
    }
    refresh_capture_state();

    const auto started_at = std::chrono::steady_clock::now();
    std::future<Metavision::Camera> camera_open;
    auto next_reconnect = started_at;
    auto validation_resumed_at = std::chrono::steady_clock::time_point::max();
    bool validation_fault_sent = false;
    bool validation_rearmed = false;
    recover_camera = [&] {
        using Phase = LiveProcessing::RecordingPhase;
        const auto now = std::chrono::steady_clock::now();
        if (validationReconnect && !validation_fault_sent &&
            now - started_at >= std::chrono::milliseconds(1200)) {
            std::lock_guard<std::mutex> guard(this->cameraFaultMutex);
            this->cameraFault = "injected camera transport loss";
            validation_fault_sent = true;
        }
        if (this->lifecycle.stream_running()) {
            std::string failure;
            {
                std::lock_guard<std::mutex> guard(this->cameraFaultMutex);
                failure = this->cameraFault;
            }
            if (!this->camera.is_running() && failure.empty()) failure = "camera stream stopped";
            if (failure.empty()) {
                if (validationReconnect && !validation_rearmed && now >= validation_resumed_at &&
                    live_processing.scientific_status().phase == Phase::Failed) {
                    validation_rearmed = this->startRecording() &&
                        live_processing.start_scientific(scientificOutput->parent_path() / "recovered.h5",
                                                        continuousHdf5, hdf5Compression);
                    if (!validation_rearmed) std::cerr << "Reconnect fixture could not rearm recording\n";
                    validation_resumed_at = std::chrono::steady_clock::time_point::max();
                }
                return;
            }

            std::cerr << "Camera transport lost: " << failure << '\n';
            live_processing.cancel_dark_survey("Camera disconnected during dark capture");
            camera_ready.store(false);
            if (live_bias) live_bias->request_mode(ebc::bias::Mode::Manual);
            {
                std::lock_guard<std::mutex> guard(this->cameraBiasMutex);
                if (bias_hardware) bias_hardware->attach(nullptr);
            }
            live_processing.abort_scientific(failure);
            if (this->isRecordingEnabled.load()) {
                this->recordingFailure = failure;
                this->stopRecording(failure);
            }
            const auto cleanup = this->lifecycle.transport_lost();
            if (!cleanup.ok) std::cerr << "Disconnect cleanup: " << cleanup.message << '\n';
            this->camera = Metavision::Camera();
            if (this->isRecordingEnabled.exchange(false)) {
                std::string audit_failure;
                this->closeRecordingAudit(audit_failure);
                this->rawRecordingFailed.store(true);
                if (this->recordingSession) {
                    try { this->recordingSession->mark_failed(failure); }
                    catch (const std::exception &error) {
                        std::cerr << "Could not mark interrupted RAW: " << error.what() << '\n';
                    }
                    this->recordingSession.reset();
                }
                controls.raw_status = "INCOMPLETE: " + this->currentSavePath;
            }
            this->pendingRawBlocks.clear();
            this->pendingRawBytes = 0;
            this->pendingRawOverflow = false;
            this->ppsSync.startSegment(this->ppsSync.latest().segment);
            live_processing.prepare_new_stream();
            this->refresh_capture_state();
            next_reconnect = now + std::chrono::milliseconds(700);
            return;
        }

        if (!camera_open.valid()) {
            if (now >= next_reconnect) {
                try {
                    camera_open = std::async(std::launch::async,
                        [open_camera, serial = this->cameraName] { return open_camera(serial); });
                } catch (const std::system_error &error) {
                    std::cerr << "Could not schedule camera reconnect: " << error.what() << '\n';
                    next_reconnect = now + std::chrono::seconds(2);
                }
            }
            return;
        }
        if (camera_open.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) return;
        try {
            auto reopened = camera_open.get();
            if (reopened.geometry().width() != width || reopened.geometry().height() != height)
                throw std::runtime_error("camera geometry changed while reconnecting");
            this->camera = std::move(reopened);
            attach_camera_callbacks();
            {
                std::lock_guard<std::mutex> guard(this->cameraFaultMutex);
                this->cameraFault.clear();
            }
            if (!this->lifecycle.connect().ok || !this->lifecycle.start_streaming().ok)
                throw std::runtime_error("could not restart camera stream: " + this->backendFailure);
            {
                std::lock_guard<std::mutex> guard(this->cameraBiasMutex);
                if (bias_hardware) bias_hardware->attach(
                    this->camera.get_device().get_facility<Metavision::I_LL_Biases>());
            }
            camera_ready.store(true);
            live_processing.resume_scientific_controls();
            if (this->isTransmissionEnabled.load()) this->lifecycle.set_preview(true);
            this->refresh_capture_state();
            std::cerr << "Camera reconnected " << this->cameraName << '\n';
            if (validationReconnect && !validation_rearmed)
                validation_resumed_at = now + std::chrono::milliseconds(350);
        } catch (const std::exception &error) {
            std::cerr << "Reconnect attempt: " << error.what() << '\n';
            this->lifecycle.transport_lost();
            this->camera = Metavision::Camera();
            next_reconnect = now + std::chrono::seconds(2);
        }
    };

    /* Start the GUI*/
    live_processing.start_performance([this] {
        std::lock_guard<std::mutex> guard(this->recordingAuditMutex);
        return LiveProcessing::RawStatus{this->rawWriter, this->rawWriterGeneration,
                                         this->rawRecordingFailed.load()};
    }, [this] { return this->ppsSync.latest().missedPulses; });
    std::atomic<bool> pps_fixture_stop{false};
    std::thread pps_fixture;
    if (validationPps) {
        pps_fixture = std::thread([this, &live_processing, &pps_fixture_stop] {
            const std::array pulse_seconds{0, 1, 2, 5, 6, 7};
            std::optional<std::int64_t> first;
            std::size_t next = 0;
            while (!pps_fixture_stop.load() && next < pulse_seconds.size()) {
                const auto received = live_processing.performance().metrics.latest_received;
                if (received) {
                    if (!first) first = received->camera_us + 300'000;
                    const auto pulse = *first + pulse_seconds[next] * 1'000'000;
                    if (received->camera_us >= pulse) {
                        const auto receipt = received->monotonic_ns;
                        const auto edge = this->ppsSync.observeRisingEdge(pulse, receipt);
                        if (edge.edgeAccepted) {
                            const auto match = this->ppsSync.associateEpochDetailed(
                                {1'700'000'000 + pulse_seconds[next], 0, receipt + 1, 5'000, true, receipt});
                            live_processing.submit_epoch(match);
                        }
                        ++next;
                    }
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
        });
    }
    if (live_bias) live_bias->start();
    std::exception_ptr control_failure;
    try {
        if (run_controls) {
            run_controls(controls, autoExit);
        } else {
            const auto start = std::chrono::steady_clock::now();
            while (!shutdown_requested && (!autoExit.count() || std::chrono::steady_clock::now() - start < autoExit)) {
                controls.tick();
                std::this_thread::sleep_for(std::chrono::milliseconds(15));
            }
        }
    } catch (...) {
        control_failure = std::current_exception();
    }
    pps_fixture_stop.store(true);
    if (pps_fixture.joinable()) pps_fixture.join();
    if (live_bias) {
        live_bias->stop();
        if (!live_bias->error().empty()) std::cerr << "Bias controller " << live_bias->error() << '\n';
    }

    this->exitFlag.store(true);
    epoch_input.reset();
    controls.tick = {};
    const bool streamWasRunning = this->lifecycle.stream_running() && this->camera.is_running();
    const auto quiesced = this->lifecycle.quiesce_for_shutdown();
    std::string captureFailure;
    {
        std::lock_guard<std::mutex> guard(this->cameraFaultMutex);
        captureFailure = this->cameraFault;
    }
    if (captureFailure.empty() && (!streamWasRunning || !quiesced.ok))
        captureFailure = "camera stream did not stop cleanly";
    if (captureFailure.empty() && control_failure) captureFailure = "observation controls failed";
    if (!captureFailure.empty())
        live_processing.abort_scientific(captureFailure);
    if (this->isRecordingEnabled.load())
    {
        if (!captureFailure.empty()) this->recordingFailure = captureFailure;
        this->stopRecording("observation shutdown", captureFailure.empty());
    }
    const auto shutdown = this->lifecycle.shutdown();
    if (!shutdown.ok)
    {
        std::cerr << "Camera lifecycle shutdown failed: " << shutdown.message;
        if (!this->backendFailure.empty())
        {
            std::cerr << ": " << this->backendFailure;
        }
        std::cerr << std::endl;
    }
    this->gnss.stop();
    live_processing.stop();
    this->pollRecordingCompletion(true);
    if (run_controls && settings.error.empty()) {
        try { save_settings(); }
        catch (const std::exception &error) {
            std::cerr << "Could not save settings " << error.what() << '\n';
        }
    }
    if (pid_log) pid_log->sync();
    if (control_failure) std::rethrow_exception(control_failure);
    if (!live_processing.scientific_finalized())
        throw std::runtime_error("scientific HDF5 failed to finalize; see processing diagnostics");
}

void EBCSyncCapture::stop()
{
    this->exitFlag.store(true);
}   


bool EBCSyncCapture::startTransmission()
{
    const auto result = this->lifecycle.set_preview(true);
    if (!result.ok)
    {
        std::cerr << "Cannot enable preview: " << result.message << std::endl;
        this->isTransmissionEnabled.store(false);
        return false;
    }
    this->isTransmissionEnabled.store(true);
    return true;
}

bool EBCSyncCapture::stopTransmission()
{
    const auto result = this->lifecycle.set_preview(false);
    if (result.ok)
    {
        this->isTransmissionEnabled.store(false);
    }
    return result.ok;
}

bool EBCSyncCapture::startRecording()
{
    this->pollRecordingCompletion();
    if (this->recordingCompletion.valid()) return false;
    if (this->isRecordingEnabled.load() || !this->lifecycle.stream_running()) return false;
    this->recordingFailure.clear();
    if(false == this->createRecordingDirectory())
    {
        std::cerr << "Failed to create recording directory" << std::endl;
        controls.raw_status = "NOT RECORDING: session allocation failed";
        return false;
    }
    this->backendFailure.clear();
    std::shared_ptr<ebc::recording::ObservationAuditWriter> pendingAudit;
    try {
        pendingAudit = std::make_shared<ebc::recording::ObservationAuditWriter>(
            *this->recordingSession);
    } catch (const std::exception &error) {
        const std::string reason = std::string("cannot start RAW audit worker: ") + error.what();
        try { this->recordingSession->mark_failed(reason); } catch (...) {}
        this->recordingSession.reset();
        controls.raw_status = "INCOMPLETE: " + reason;
        std::cerr << reason << '\n';
        return false;
    }
    {
        std::lock_guard<std::mutex> guard(this->recordingAuditMutex);
        this->recordingAudit = pendingAudit;
    }
    const auto recordingStarted = this->lifecycle.start_recording(this->currentSaveName);
    if (!recordingStarted.ok)
    {
        std::string startFailure = "Metavision RAW writer failed to start";
        if (!this->backendFailure.empty())
        {
            startFailure += ": " + this->backendFailure;
        }
        std::cerr << startFailure << std::endl;
        controls.raw_status = "INCOMPLETE: " + this->currentSavePath;
        {
            std::lock_guard<std::mutex> guard(this->recordingAuditMutex);
            this->recordingAudit.reset();
        }
        pendingAudit->close();
        pendingAudit.reset();
        if (this->recordingSession)
        {
            try
            {
                this->recordingSession->mark_failed(startFailure);
            }
            catch (...)
            {
            }
            this->recordingSession.reset();
        }
        return false;
    }
    this->isRecordingEnabled.store(true);
    controls.raw_status = "RECORDING: " + this->currentSavePath;
    this->nextDiskSpaceCheck = std::chrono::steady_clock::now();
    this->nextRawCycle = this->nextDiskSpaceCheck + this->rawCycle;
    return true;
}

bool EBCSyncCapture::stopRecording(const std::string &completionReason, bool captureQuiesced)
{
    this->backendFailure.clear();
    const auto recordingStopped = this->lifecycle.stop_recording(this->currentSaveName);
    if (!recordingStopped.ok)
    {
        std::string stopFailure = "RAW writer failed to stop";
        if (!this->backendFailure.empty())
        {
            stopFailure += ": " + this->backendFailure;
        }
        std::cerr << stopFailure << std::endl;
        this->recordingFailure = stopFailure;
        controls.raw_status = "STOP FAILED - WRITER MAY BE ACTIVE: " + this->currentSavePath;
        // The backend may still be writing. Keep the session and its audit
        // sink active so a later orderly shutdown can retry without silently
        // dropping timing rows. An unfinalised process exit remains visibly
        // interrupted rather than being mislabelled complete.
        return false;
    }

    std::string auditFailure;
    if (!this->closeRecordingAudit(auditFailure))
    {
        this->rawRecordingFailed.store(true);
        const std::string failure = "observation timing audit failed: " + auditFailure;
        std::cerr << failure << std::endl;
        controls.raw_status = "INCOMPLETE: " + this->currentSavePath;
        if (this->recordingSession && this->recordingSession->active())
        {
            try
            {
                const auto failureUtcNs =
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::system_clock::now().time_since_epoch())
                        .count();
                this->recordingSession->mark_failed(failure, failureUtcNs);
            }
            catch (...)
            {
            }
        }
        this->recordingSession.reset();
        this->isRecordingEnabled.store(false);
        return false;
    }

    try
    {
        const auto endUtcNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  std::chrono::system_clock::now().time_since_epoch())
                                  .count();
        if (!this->recordingSession)
        {
            throw std::logic_error("recording session metadata is missing");
        }
        if (!this->recordingSession->active())
        {
            throw std::logic_error(
                "RAW writer stopped after the observation was already marked failed");
        }
        {
            std::lock_guard<std::mutex> guard(this->cameraFaultMutex);
            if (!this->cameraFault.empty()) this->recordingFailure = this->cameraFault;
        }
        if (!captureQuiesced && !this->camera.is_running() && this->recordingFailure.empty())
            this->recordingFailure = "camera stream ended unexpectedly during recording";
        if (!this->recordingFailure.empty()) throw std::runtime_error(this->recordingFailure);
        const auto completedPath = this->recordingSession->final_directory().string();
        controls.raw_status = "VERIFYING RAW: " + this->currentSavePath;
        this->recordingCompletion = std::async(std::launch::async,
            [session = std::move(this->recordingSession), digest = this->recordingDigest,
             payloadBytes = this->rawPayloadBytes, endUtcNs, completionReason, completedPath]() {
                try {
                    const auto checked = ebc::recording::validate_raw(session->raw_path(),
                        session->log_path("system_clock"), digest, payloadBytes);
                    session->write_raw_verification(digest.count, digest.hash, digest.first_source,
                        digest.first_camera, digest.last_camera, payloadBytes,
                        checked.file_hash, checked.file_to_camera_offset_us);
                    session->finalize(endUtcNs, completionReason);
                    return std::make_pair(true, completedPath);
                } catch (const std::exception &error) {
                    const std::string message = session->working_directory().string() + ": " + error.what();
                    try { session->mark_failed(error.what(), endUtcNs); } catch (...) {}
                    return std::make_pair(false, message);
                }
            });
        this->isRecordingEnabled.store(false);
        return true;
    }
    catch (const std::exception &error)
    {
        this->rawRecordingFailed.store(true);
        std::cerr << "RAW data stopped but observation finalisation failed: "
                  << error.what() << std::endl;
        controls.raw_status = "INCOMPLETE: " + this->currentSavePath;
        if (this->recordingSession)
        {
            try
            {
                this->recordingSession->mark_failed(error.what());
            }
            catch (...)
            {
            }
            this->recordingSession.reset();
        }
        this->isRecordingEnabled.store(false);
        return false;
    }
}

void EBCSyncCapture::pollRecordingCompletion(bool wait)
{
    if (!this->recordingCompletion.valid()) return;
    if (!wait && this->recordingCompletion.wait_for(std::chrono::seconds(0)) !=
                     std::future_status::ready) return;
    const auto result = this->recordingCompletion.get();
    controls.raw_status = std::string(result.first ? "COMPLETE: " : "INCOMPLETE: ") + result.second;
    this->rawRecordingFailed.store(!result.first);
    std::cerr << (result.first ? "RAW verified: " : "RAW verification failed: ") << result.second << '\n';
}

void EBCSyncCapture::auditBlock(
    const ebc::acquisition::EventBlockRef &block) noexcept
{
    // Only the decoding thread accesses this per-RAW-buffer staging area.
    if (block->storage_bytes() > 64 * 1024 * 1024 - this->pendingRawBytes) {
        this->pendingRawOverflow = true;
        return;
    }
    try {
        this->pendingRawBlocks.push_back(block);
        this->pendingRawBytes += block->storage_bytes();
    } catch (...) { this->pendingRawOverflow = true; }
}

void EBCSyncCapture::auditGnss(const GNSSSnapshot &snapshot) noexcept
{
    ebc::recording::AuditGnssSample sample;
    sample.receipt_monotonic_ns = snapshot.receiptMonotonicNanoseconds;
    if (snapshot.timeValid)
    {
        sample.utc_ns = snapshot.utcNanoseconds;
        sample.uncertainty_ns = snapshot.timeUncertaintyNanoseconds;
    }
    sample.mode = snapshot.mode;
    if (snapshot.positionValid)
    {
        sample.latitude_deg = snapshot.latitude;
        sample.longitude_deg = snapshot.longitude;
    }
    if (snapshot.altitudeValid)
    {
        sample.altitude_msl_m = snapshot.altitudeMSL;
    }
    sample.time_valid = snapshot.timeValid;
    sample.position_valid = snapshot.positionValid;
    std::lock_guard<std::mutex> guard(this->recordingAuditMutex);
    if (this->recordingAudit)
    {
        this->recordingAudit->try_gnss(std::move(sample));
    }
}

void EBCSyncCapture::auditPps(std::int64_t cameraUs,
                              std::int64_t receiptMonotonicNs,
                              const PPSSnapshot &snapshot) noexcept
{
    ebc::recording::AuditPpsSample sample;
    sample.segment = snapshot.segment;
    sample.camera_us = cameraUs;
    sample.receipt_monotonic_ns = receiptMonotonicNs;
    sample.utc_ns = snapshot.time.utc_ns;
    sample.uncertainty_ns = snapshot.time.uncertainty_ns;
    sample.interval_us = snapshot.intervalUs;
    sample.jitter_us = snapshot.jitterUs;
    sample.quality = std::string(ebc::timing::to_string(snapshot.time.quality));
    sample.association_status = snapshot.edgeAccepted
                                    ? "accepted_unassociated"
                                    : (snapshot.duplicateEdge
                                           ? "duplicate_edge_rejected"
                                           : "invalid_edge_rejected");
    std::lock_guard<std::mutex> guard(this->recordingAuditMutex);
    if (this->recordingAudit)
    {
        this->recordingAudit->try_pps(std::move(sample));
    }
}

bool EBCSyncCapture::closeRecordingAudit(std::string &failure) noexcept
{
    std::shared_ptr<ebc::recording::ObservationAuditWriter> audit;
    {
        std::lock_guard<std::mutex> guard(this->recordingAuditMutex);
        audit = std::move(this->recordingAudit);
    }
    if (!audit)
    {
        failure = "audit writer was not active";
        return false;
    }
    if (!audit->close())
    {
        failure = audit->error();
        if (failure.empty())
        {
            failure = "unknown audit writer failure";
        }
        return false;
    }
    this->recordingDigest = audit->digest_after_close();
    return true;
}

bool EBCSyncCapture::start_stream()
{
    this->backendFailure.clear();
    try
    {
        if (this->camera.start())
        {
            return true;
        }
        this->backendFailure = "Metavision camera start returned false";
    }
    catch (const std::exception &error)
    {
        this->backendFailure = error.what();
    }
    return false;
}

bool EBCSyncCapture::stop_stream()
{
    this->backendFailure.clear();
    try
    {
        if (!this->camera.is_running() || this->camera.stop())
        {
            return true;
        }
        this->backendFailure = "Metavision camera stop returned false";
    }
    catch (const std::exception &error)
    {
        this->backendFailure = error.what();
    }
    return false;
}

bool EBCSyncCapture::start_recording(const std::string &path)
{
    this->backendFailure.clear();
    try
    {
        if (this->camera.get_device().get_facility<Metavision::I_LL_Biases>()) {
            auto biasPath = std::filesystem::path(path);
            biasPath.replace_extension(".bias");
            std::lock_guard<std::mutex> guard(this->cameraBiasMutex);
            this->camera.biases().save_to_file(biasPath.string());
        }
        auto *identification = this->camera.get_device().get_facility<Metavision::I_HW_Identification>();
        if (!identification) throw std::runtime_error("camera RAW header facility is unavailable");
        auto header = identification->get_header();
        header.add_date();
        std::ostringstream encoded_header;
        encoded_header << header;
        auto writer = std::make_shared<ebc::recording::RawAsyncWriter>(path, encoded_header.str());
        std::lock_guard<std::mutex> guard(this->recordingAuditMutex);
        this->rawPayloadBytes = 0;
        if (this->recordingAudit && this->currentDetectionRevision &&
            this->rawInitialDetectionConfiguration != this->detectionConfiguration)
            this->recordingAudit->try_profile_revision(*this->currentDetectionRevision);
        this->rawWriter = std::move(writer);
        ++this->rawWriterGeneration;
        this->rawRecordingFailed.store(false);
        return true;
    }
    catch (const std::exception &error)
    {
        this->backendFailure = error.what();
    }
    return false;
}

bool EBCSyncCapture::stop_recording(const std::string &path)
{
    (void)path;
    this->backendFailure.clear();
    try
    {
        std::shared_ptr<ebc::recording::RawAsyncWriter> writer;
        {
            std::lock_guard<std::mutex> guard(this->recordingAuditMutex);
            writer = std::move(this->rawWriter);
        }
        if (!writer) throw std::runtime_error("RAW writer was not active");
        try {
            writer->close();
        } catch (const std::exception &error) {
            // The worker has already joined. Advance the lifecycle so the
            // session finalizer can mark the detached recording incomplete.
            this->rawRecordingFailed.store(true);
            this->recordingFailure = error.what();
        }
        return true;
    }
    catch (const std::exception &error)
    {
        this->backendFailure = error.what();
    }
    return false;
}

bool EBCSyncCapture::setBiasWithHistory(Metavision::I_LL_Biases &biases,
                                        const std::string &name, int value, ebc::bias::LiveController *control)
{
    std::lock_guard<std::mutex> guard(this->cameraBiasMutex);
    if (control && !control->manual_edits_permitted()) return false;
    const int previous = biases.get(name);
    if (!biases.set(name, value))
    {
        std::cerr << "Failed to set " << name << " to " << value << std::endl;
        return false;
    }
    const int readback = biases.get(name);
    if (!this->recordingSession || !this->recordingSession->active())
    {
        return true;
    }
    try
    {
        const auto receipt = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 std::chrono::steady_clock::now().time_since_epoch())
                                 .count();
        this->recordingSession->append_bias_change(
            -1, receipt, name, value, readback, "manual", "GUI adjustment");
        return true;
    }
    catch (const std::exception &error)
    {
        std::cerr << "Could not persist bias change; restoring " << name << ": "
                  << error.what() << std::endl;
        if (!biases.set(name, previous) || biases.get(name) != previous)
        {
            std::cerr << "Failed to restore " << name
                      << " after bias-history logging failure" << std::endl;
        }
        return false;
    }
}

void EBCSyncCapture::refresh_capture_state()
{
    controls.streaming = lifecycle.stream_running() && camera.is_running();
    controls.camera = cameraName;
    controls.preview = isTransmissionEnabled.load();
    controls.raw_recording = isRecordingEnabled.load();
    controls.raw_finalizing = recordingCompletion.valid();
    if (!controls.streaming) {
        for (auto &field : controls.biases) field = {};
        return;
    }
    auto *facility = camera.get_device().get_facility<Metavision::I_LL_Biases>();
    if (!facility) return;
    std::lock_guard<std::mutex> guard(cameraBiasMutex);
    const auto available = facility->get_all_biases();
    for (std::size_t index = 0; index < manual_bias_names.size(); ++index) {
        auto &field = controls.biases[index];
        field = {};
        const auto name = manual_bias_names[index];
        const auto found = available.find(name);
        if (found == available.end()) continue;
        field.readback = found->second;
        Metavision::LL_Bias_Info info;
        if (facility->get_bias_info(name, info) && info.is_modifiable()) {
            field.limits = info.get_bias_range();
            field.writable = !controls.pid || controls.pid->manual_edits_permitted();
        }
    }
}

void EBCSyncCapture::poll_observation()
{
    this->pollRecordingCompletion();
    controls.raw_finalizing = recordingCompletion.valid();
    controls.raw_recording = isRecordingEnabled.load();
    if (this->rawCycle.count() && std::chrono::steady_clock::now() >= this->nextRawCycle) {
        auto delay = this->rawCycle;
        if (this->isRecordingEnabled.load()) {
            this->stopRecording("scheduled validation cycle");
            delay = this->rawGap.value_or(this->rawCycle);
        } else if (!this->recordingCompletion.valid()) {
            this->startRecording();
        } else if (this->rawGap) {
            delay = std::chrono::milliseconds(200);
        }
        this->nextRawCycle = std::chrono::steady_clock::now() + delay;
        this->refresh_capture_state();
    }
    if (this->isRecordingEnabled.load()) {
        {
            std::lock_guard<std::mutex> guard(this->cameraFaultMutex);
            if (!this->cameraFault.empty()) this->recordingFailure = this->cameraFault;
        }
        if (!this->camera.is_running() && this->recordingFailure.empty())
            this->recordingFailure = "camera stream ended unexpectedly during recording";
        if (!this->recordingFailure.empty()) {
            this->stopRecording("camera transport/runtime failure");
            this->refresh_capture_state();
            return;
        }
    }
    const auto recordingFreeSpaceReserve = this->rawReserveBytes;
    const auto now = std::chrono::steady_clock::now();
    if (this->isRecordingEnabled.load() && this->recordingSession &&
        now >= this->nextDiskSpaceCheck)
    {
        this->nextDiskSpaceCheck = now + std::chrono::seconds(1);
        bool auditFailed = false;
        {
            std::lock_guard<std::mutex> guard(this->recordingAuditMutex);
            auditFailed = (this->recordingAudit && this->recordingAudit->metrics().failed) ||
                          (this->rawWriter && this->rawWriter->metrics().failed);
        }
        if (auditFailed)
        {
            // stopRecording drains/detaches the audit and preserves the
            // failed observation as partial. Do not wait for operator stop.
            this->rawRecordingFailed.store(true);
            this->stopRecording("automatic stop after RAW writer or timing audit failure");
            this->refresh_capture_state();
            return;
        }
        try
        {
            this->recordingSession->require_free_space(recordingFreeSpaceReserve);
        }
        catch (const std::exception &error)
        {
            const std::string reason =
                std::string("automatic stop at recording free-space reserve: ") +
                error.what();
            std::cerr << reason << std::endl;
            if (!this->stopRecording(reason))
            {
                std::cerr << "RAW recording could not be cleanly stopped after the "
                             "disk-space warning"
                          << std::endl;
            }
            this->refresh_capture_state();
        }
    }

    const auto formatUtc = [](std::int64_t utcNanoseconds) {
        const auto seconds = static_cast<time_t>(utcNanoseconds / 1'000'000'000LL);
        const auto nanoseconds = utcNanoseconds % 1'000'000'000LL;
        std::tm utc{};
        char date[32]{};
        gmtime_r(&seconds, &utc);
        std::strftime(date, sizeof(date), "%Y-%m-%d %H:%M:%S", &utc);
        std::ostringstream stream;
        stream << date << '.' << std::setfill('0') << std::setw(9) << nanoseconds << " Z";
        return stream.str();
    };

    const auto gps = this->gnss.snapshot();
    controls.timing[0] = gps.timeValid ? formatUtc(gps.utcNanoseconds) : "UNAVAILABLE";
    if (gps.positionValid)
    {
        std::ostringstream location;
        location << std::fixed << std::setprecision(7) << gps.latitude << ' ' << gps.longitude;
        controls.timing[4] = location.str();
    }
    else
    {
        controls.timing[4] = "NO FIX";
    }
    controls.timing[5] = gps.altitudeValid ? std::to_string(gps.altitudeMSL) : "UNAVAILABLE";

    const auto pps = this->ppsSync.statusAtMonotonic(
        std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count());
    controls.timing[3] = pps.jitterUs ? std::to_string(*pps.jitterUs) : "UNAVAILABLE";
    if (pps.time.utc_ns)
    {
        controls.timing[1] = formatUtc(*pps.time.utc_ns) +
            " (" + std::string(ebc::timing::to_string(pps.time.quality)) + ")";
        const auto seconds = static_cast<time_t>(*pps.time.utc_ns / 1'000'000'000LL);
        std::tm local{};
        char date[64]{};
        localtime_r(&seconds, &local);
        std::strftime(date, sizeof(date), "%Y-%m-%d %H:%M:%S %Z", &local);
        controls.timing[2] = date;
    }
    else
    {
        const std::string status = std::string("UNAVAILABLE (") +
                                   std::string(ebc::timing::to_string(pps.time.quality)) + ')';
        controls.timing[1] = status;
        controls.timing[2] = status;
    }
}

bool EBCSyncCapture::createRecordingDirectory()
{
    this->currentRootSavePath = controls.directory.string();

    if(this->currentRootSavePath == "")
    {
        std::cerr << "Please select a save location" << std::endl;
        return false;
    }

    try
    {
        const auto &configuration = this->camera.get_camera_configuration();
        ebc::recording::ObservationMetadata metadata;
        metadata.target = this->observingMetadata.target;
        metadata.telescope = this->observingMetadata.telescope;
        metadata.filter = this->observingMetadata.filter;
        metadata.pid_diagnostic_log = this->observingMetadata.pid_diagnostic_log;
        {
            std::lock_guard<std::mutex> guard(this->recordingAuditMutex);
            this->rawInitialDetectionConfiguration = this->detectionConfiguration;
            metadata.detection_configuration_json = this->rawInitialDetectionConfiguration;
        }
        metadata.camera_serial = configuration.serial_number;
        metadata.camera_firmware = camera_firmware(this->camera);
        metadata.event_encoding = configuration.data_encoding_format;
        if (this->camera.geometry().width() <= 0 || this->camera.geometry().height() <= 0 ||
            this->camera.geometry().width() > std::numeric_limits<std::uint16_t>::max() ||
            this->camera.geometry().height() > std::numeric_limits<std::uint16_t>::max())
        {
            throw std::runtime_error("camera geometry cannot be represented in metadata");
        }
        metadata.sensor_width = static_cast<std::uint16_t>(this->camera.geometry().width());
        metadata.sensor_height = static_cast<std::uint16_t>(this->camera.geometry().height());
        metadata.roi_width = metadata.sensor_width;
        metadata.roi_height = metadata.sensor_height;
        if (auto *roi = this->camera.get_device().get_facility<Metavision::I_ROI>()) {
            nlohmann::json configuration;
            try {
                configuration["enabled"] = roi->is_enabled();
                if (roi->is_enabled()) {
                    const auto windows = roi->get_windows();
                    configuration["windows"] = nlohmann::json::array();
                    for (const auto &window : windows)
                        configuration["windows"].push_back({{"x", window.x}, {"y", window.y},
                            {"width", window.width}, {"height", window.height}});
                    std::vector<bool> columns, rows;
                    if (roi->get_lines(columns, rows)) {
                        configuration["columns"] = columns;
                        configuration["rows"] = rows;
                    }
                }
            } catch (const std::exception &error) { configuration["readback_error"] = error.what(); }
            metadata.roi_configuration_json = configuration.dump();
        }
        metadata.software_version = "0.2.0";
#ifdef EBC_GIT_COMMIT
        metadata.git_commit = EBC_GIT_COMMIT;
#endif
        if (auto *cameraBiases = this->camera.get_device().get_facility<Metavision::I_LL_Biases>())
        {
            metadata.initial_biases = cameraBiases->get_all_biases();
        }
        if (auto *trigger = this->camera.get_device().get_facility<Metavision::I_TriggerIn>())
        {
            for (const auto &[channel, id] : trigger->get_available_channels())
            {
                metadata.trigger_inputs["channel_" + std::to_string(id)] =
                    trigger->is_enabled(channel);
            }
        }
        const auto timing = this->ppsSync.latest();
        metadata.timing_quality = std::string(ebc::timing::to_string(timing.time.quality));
        metadata.timing_uncertainty_ns = timing.time.uncertainty_ns.value_or(-1);
        const auto gps = this->gnss.snapshot();
        metadata.gnss_time_valid = gps.timeValid;
        metadata.gnss_position_valid = gps.positionValid;
        metadata.gnss_altitude_valid = gps.altitudeValid;
        if (gps.positionValid)
        {
            metadata.latitude_deg = gps.latitude;
            metadata.longitude_deg = gps.longitude;
        }
        if (gps.altitudeValid)
        {
            metadata.altitude_msl_m = gps.altitudeMSL;
        }
        const auto startUtcNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    std::chrono::system_clock::now().time_since_epoch())
                                    .count();
        this->recordingSession = std::make_unique<ebc::recording::ObservationSession>(
            this->currentRootSavePath, startUtcNs, std::move(metadata), this->rawReserveBytes);
        this->currentSavePath = this->recordingSession->working_directory().string();
        this->currentSaveName = this->recordingSession->raw_path().string();
        controls.raw_status = "SESSION ALLOCATED: " + this->currentSavePath;
        return true;
    }
    catch (const std::exception &error)
    {
        std::cerr << "Could not allocate observation session: " << error.what() << std::endl;
        this->recordingSession.reset();
        return false;
    }
}



namespace {

// A host-paced synthetic source exercises the real CD callback, science
// worker and optional continuous writer without opening a camera or GPSD.
void benchmark_throughput(const std::string &scenario,
                          const std::optional<std::filesystem::path> &output,
                          int compression, bool force_overload,
                          const std::string &trigger_profile = {}) {
    using Clock = std::chrono::steady_clock;
    const bool measure_triggers = !trigger_profile.empty();
    if (scenario != "sustained" && scenario != "burst" && !(measure_triggers && scenario == "quiet"))
        throw std::invalid_argument("usage: EBCSyncCapture --benchmark-throughput sustained|burst");

    constexpr std::uint16_t width = 1280, height = 720;
    const bool burst = scenario == "burst";
    // Keep the low-rate flash callback interval comparable to the burst's.
    const std::size_t batch_size = measure_triggers && !burst ? 512 : 8192;
    constexpr std::size_t pattern_size = 262144;
    const std::uint64_t rate = burst ? 20'000'000 : measure_triggers ? 1'000'000 : 10'000'000;
    const std::uint64_t duration_us = burst || measure_triggers ? 500'000 : 10'000'000;
    constexpr std::array<std::uint64_t, 8> onsets{
        102'100, 122'800, 143'500, 164'200, 184'900, 205'600, 226'300, 247'000};
    const std::uint64_t count = rate * duration_us / 1'000'000;

    std::vector<Metavision::EventCD> pattern;
    pattern.reserve(pattern_size);
    std::uint64_t generator = 0x45424353594e43ULL;
    for (std::size_t i = 0; i < pattern_size; ++i) {
        generator ^= generator >> 12;
        generator ^= generator << 25;
        generator ^= generator >> 27;
        const auto bits = generator * 0x2545f4914f6cdd1dULL;
        auto x = bits % width;
        if (measure_triggers && x >= 880 && x < 950) x = (x * 31 + ((bits >> 16) % height) * 17) % 880;
        pattern.emplace_back(x, (bits >> 16) % height, (bits >> 32) & 1, 0);
    }
    Metavision::PeriodicFrameGenerationAlgorithm frames(width, height, 10'000, 20);
    std::atomic<bool> preview{false};
    auto profile = ebc::profiles::defaults()[trigger_profile == "day" ? 1 : 0];
    ebc::profiles::LiveProfiles profiles(profile, width, height, LiveProcessing::required_history_us);
    struct TriggerTime {
        ebc::detection::Candidate candidate;
        std::int64_t receipt_ns;
        std::int64_t armed_ns;
    };
    std::vector<TriggerTime> triggers;
    LiveProcessing::TriggerObserver observe_trigger;
    if (measure_triggers) {
        observe_trigger = [&triggers](const auto &candidate, auto receipt, auto armed) {
            if (triggers.size() == 4096) throw std::runtime_error("trigger fixture exceeded its sample budget");
            triggers.push_back({candidate, receipt, armed});
        };
    }
    ebc::performance::ValidationStalls stalls;
    if (force_overload) stalls.writer = std::chrono::milliseconds(1500);
    const ebc::recording::ScientificWriterInitialMetadata metadata{
        "{}", ebc::profiles::to_json(profiles.initial()).dump(),
        measure_triggers
            ? R"({"event_source":"paced synthetic flashes","recording_mode":"triggered_unfiltered","absolute_utc":"unavailable"})"
            : R"({"event_source":"paced synthetic benchmark","recording_mode":"continuous_unfiltered","absolute_utc":"unavailable"})"};
    LiveProcessing science(width, height, frames, preview, true, output, output && !measure_triggers, compression,
        {}, stalls, nullptr, metadata, {}, {}, {}, profiles, {}, true, std::move(observe_trigger));
    science.start_performance([] { return LiveProcessing::RawStatus{}; }, [] { return 0; });

    std::uint64_t submitted = 0;
    std::int64_t maximum_schedule_late_us = 0;
    std::vector<Metavision::EventCD> injected(measure_triggers ? batch_size : 0);
    const auto started = Clock::now();
    while (submitted < count && !shutdown_requested) {
        const auto size = std::min<std::uint64_t>(batch_size, count - submitted);
        auto *begin = pattern.data() + submitted % pattern_size;
        if (measure_triggers) {
            std::copy_n(begin, size, injected.begin());
            begin = injected.data();
            const auto stride = rate / 200'000;
            for (const auto onset : onsets) {
                const auto first = onset * rate / 1'000'000;
                if (first >= submitted + size || first + 79 * stride < submitted) continue;
                for (std::uint64_t event = 0; event < 80; ++event) {
                    const auto source = first + event * stride;
                    if (source >= submitted && source < submitted + size) {
                        auto &sample = begin[source - submitted];
                        sample.x = 912 + event % 5;
                        sample.y = 603 + (event / 5) % 5;
                        sample.p = 1;
                    }
                }
            }
        }
        auto *end = begin + size;
        for (std::uint64_t i = 0; i < size; ++i)
            begin[i].t = (submitted + i) * 1'000'000 / rate;
        const auto due = started + std::chrono::microseconds((submitted + size) * 1'000'000 / rate);
        std::this_thread::sleep_until(due);
        maximum_schedule_late_us = std::max(maximum_schedule_late_us,
            std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - due).count());
        science.stream_heartbeat();
        science.submit(begin, end);
        submitted += size;
    }
    const auto feeding_completed = Clock::now();
    if (output && submitted != count) science.abort_scientific("recording benchmark interrupted");
    science.stop();
    const auto completed = Clock::now();
    const auto seconds = [](auto duration) { return std::chrono::duration<double>(duration).count(); };
    std::cout << "Throughput benchmark: scenario=" << scenario << " target_events_per_s=" << rate
              << " offered_events=" << submitted << " nominal_s=" << duration_us / 1e6
              << " feed_wall_s=" << seconds(feeding_completed - started)
              << " drain_wall_s=" << seconds(completed - feeding_completed)
              << " max_schedule_late_us=" << maximum_schedule_late_us << std::endl;
    const auto origin_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        started.time_since_epoch()).count();
    for (const auto &sample : triggers) {
        const auto &candidate = sample.candidate;
        std::cout << "Seed " << candidate.bin_end_us << ' ' << candidate.last_us << ' '
                  << candidate.centroid_x << ' ' << candidate.centroid_y << ' '
                  << sample.receipt_ns - origin_ns << ' ' << sample.armed_ns - origin_ns << '\n';
    }
    if (submitted != count) {
        if (output) throw std::runtime_error("recording benchmark interrupted");
        throw std::runtime_error("throughput benchmark interrupted");
    }
    if (output && !science.scientific_finalized())
        throw std::runtime_error("benchmark recording remained incomplete");
    if (!science.processing_succeeded()) throw std::runtime_error("callback or science worker failed during benchmark");
}

// Replay a bounded EVT3 fixture on its camera timeline through the same
// callback, detector, history and asynchronous writer used with a live camera.
void benchmark_window_margin(const std::filesystem::path &input,
                             const std::filesystem::path &output,
                             std::chrono::milliseconds writer_stall,
                             std::size_t writer_command_limit,
                             const std::optional<std::filesystem::path> &recovery_audit,
                             bool reference_lunar_history) {
    using Clock = std::chrono::steady_clock;
    if (!std::filesystem::is_regular_file(input) || std::filesystem::file_size(input) > (96ULL << 20))
        throw std::invalid_argument("window-margin replay requires a RAW file up to 96 MiB");
    Metavision::RawFileConfig config;
    config.do_time_shifting_ = false;
    config.build_index_ = false;
    auto device = Metavision::DeviceDiscovery::open_raw_file(input.string(), config);
    if (!device) throw std::runtime_error("cannot open margin fixture");
    auto *geometry = device->get_facility<Metavision::I_Geometry>();
    auto *stream = device->get_facility<Metavision::I_EventsStream>();
    auto *decoder = device->get_facility<Metavision::I_EventsStreamDecoder>();
    auto *cd = device->get_facility<Metavision::I_EventDecoder<Metavision::EventCD>>();
    if (!geometry || !stream || !decoder || !cd || geometry->get_width() != 1280 ||
        geometry->get_height() != 720)
        throw std::runtime_error("margin fixture requires 1280x720 decoded CD events");

    constexpr std::uint16_t width = 1280, height = 720;
    constexpr std::size_t callback_events = 8192;
    Metavision::PeriodicFrameGenerationAlgorithm frames(width, height, 10'000, 20);
    std::atomic<bool> preview{false};
    ebc::profiles::LiveProfiles profiles(ebc::profiles::defaults().front(), width, height,
                                         LiveProcessing::required_history_us);
    ebc::performance::ValidationStalls stalls;
    stalls.writer = writer_stall;
    stalls.writer_command_limit = writer_command_limit;
    if (reference_lunar_history) stalls.lunar_history_event_limit = 8'000'000;
    const ebc::recording::ScientificWriterInitialMetadata metadata{
        "{}", ebc::profiles::to_json(profiles.initial()).dump(),
        R"({"event_source":"paced margin fixture EVT3","recording_mode":"triggered_unfiltered","absolute_utc":"unavailable"})"};
    LiveProcessing science(width, height, frames, preview, true, output, false, -1,
        {}, stalls, nullptr, metadata, {}, {}, {}, profiles, {}, true, {}, recovery_audit);

    std::vector<Metavision::EventCD> batch;
    batch.reserve(callback_events);
    std::uint64_t offered = 0;
    std::optional<std::int64_t> camera_origin;
    Clock::time_point started;
    std::int64_t latest = -1;
    const auto submit = [&] {
        if (batch.empty() || shutdown_requested) return;
        std::this_thread::sleep_until(started + std::chrono::microseconds(latest - *camera_origin));
        science.stream_heartbeat();
        science.submit(batch.data(), batch.data() + batch.size());
        offered += batch.size();
        batch.clear();
    };
    cd->add_event_buffer_callback([&](const Metavision::EventCD *begin, const Metavision::EventCD *end) {
        for (; begin != end && !shutdown_requested; ++begin) {
            if (!camera_origin) {
                camera_origin = begin->t;
                started = Clock::now();
            }
            if (begin->t < latest || begin->t - *camera_origin > 5'000'000 ||
                offered + batch.size() >= 12'000'000)
                throw std::runtime_error("margin fixture exceeds the timestamp or event budget");
            if (batch.size() == callback_events ||
                (!batch.empty() && begin->t - batch.front().t >= 1000)) submit();
            latest = begin->t;
            batch.push_back(*begin);
        }
    });

    science.start_performance([] { return LiveProcessing::RawStatus{}; }, [] { return 0; });
    try {
        stream->start();
        while (!shutdown_requested) {
            const auto available = stream->wait_next_buffer();
            if (available < 0) break;
            if (available == 0) continue;
            const auto buffer = stream->get_latest_raw_data();
            decoder->decode(buffer->data(), buffer->data() + buffer->size());
        }
        submit();
    } catch (...) {
        science.abort_scientific("margin fixture decode failure");
        stream->stop();
        throw;
    }
    stream->stop();
    if (shutdown_requested || offered == 0) science.abort_scientific("margin fixture interrupted or empty");
    const auto fed = Clock::now();
    science.stop();
    std::cout << "Window margin replay: offered_events=" << offered << " writer_stall_ms="
              << writer_stall.count() << " feed_wall_ms="
              << (camera_origin ? std::chrono::duration_cast<std::chrono::milliseconds>(fed - started).count() : 0)
              << " drain_wall_ms=" << std::chrono::duration_cast<std::chrono::milliseconds>(
                     Clock::now() - fed).count() << std::endl;
    if (!science.scientific_finalized() || !science.processing_succeeded())
        throw std::runtime_error("window-margin recording remained incomplete");
}

// Offline fixture for the live science consumer and PID decision code. The
// artificial receipt clock and bias readback never enter a live observation.
class ReplayBiasHardware final : public ebc::bias::Hardware {
public:
    std::optional<ebc::bias::Capability> capability(const std::string &name) const override {
        if (!values_.count(name)) return std::nullopt;
        return ebc::bias::Capability{name, -16, 16, true, 1, true};
    }
    std::optional<int> read(const std::string &name) override { return values_.at(name); }
    bool write(const std::string &name, int value) override {
        values_.at(name) = value;
        return true;
    }
private:
    std::map<std::string, int> values_{{"bias_diff_on", 0}, {"bias_diff_off", 0}};
};

void validate_replay(const ApplicationOptions &options) {
    if (std::filesystem::file_size(*options.validation_replay) > (16ULL << 20))
        throw std::invalid_argument("validation needs a RAW fixture at most 16 MiB");
    Metavision::RawFileConfig config;
    config.do_time_shifting_ = false;
    config.build_index_ = false;
    auto device = Metavision::DeviceDiscovery::open_raw_file(options.validation_replay->string(), config);
    if (!device) throw std::runtime_error("could not open validation RAW");
    auto *geometry = device->get_facility<Metavision::I_Geometry>();
    auto *stream = device->get_facility<Metavision::I_EventsStream>();
    auto *decoder = device->get_facility<Metavision::I_EventsStreamDecoder>();
    auto *cd = device->get_facility<Metavision::I_EventDecoder<Metavision::EventCD>>();
    if (!geometry || !stream || !decoder || !cd || geometry->get_width() <= 0 ||
        geometry->get_width() > 65535 || geometry->get_height() <= 0 || geometry->get_height() > 32768)
        throw std::runtime_error("validation replay lacks decoder or supported geometry");

    const auto width = static_cast<std::uint16_t>(geometry->get_width());
    const auto height = static_cast<std::uint16_t>(geometry->get_height());
    Metavision::PeriodicFrameGenerationAlgorithm frame_generator(width, height, 10'000, 20);
    std::atomic<bool> preview_enabled{false};
    ebc::profiles::LiveProfiles profiles(ebc::profiles::defaults().front(), width, height,
                                         LiveProcessing::required_history_us);
    const ebc::recording::ScientificWriterInitialMetadata metadata{
        "{}", "{}", R"({"recording_mode":"continuous_unfiltered","timing_source":"simulated replay receipts"})"};
    LiveProcessing science(width, height, frame_generator, preview_enabled, false,
        options.scientific_hdf5, true, 0, options.performance, {}, nullptr, metadata,
        {}, {}, {}, profiles, {});
    science.start_performance([] { return LiveProcessing::RawStatus{}; }, [] { return 0; });

    ReplayBiasHardware bias;
    ebc::bias::Config bias_config;
    bias_config.update_interval_s = 0.1;
    bias_config.settling_s = 0.0;
    bias_config.total_target_eps = 1500;
    ebc::bias::Controller controller(bias, bias_config);
    controller.set_mode(ebc::bias::Mode::AutoTrack);
    auto header = ebc::bias::log_header(bias_config, bias, "simulated replay");
    header["started_utc_ns"] = 1'700'000'000'000'000'000LL;
    ebc::bias::DiagnosticLog log(*options.pid_log, header);

    std::atomic<bool> fault_injected{false};
    std::promise<void> start_replay;
    auto permission_to_start = start_replay.get_future();
    auto replay = std::async(std::launch::async, [&] {
        permission_to_start.get();
        const auto started_at = std::chrono::steady_clock::now();
        std::optional<std::int64_t> previous_camera;
        std::optional<std::int64_t> bin_end;
        std::int64_t elapsed_us = 0;
        std::uint64_t on_events = 0, off_events = 0;
        std::int64_t last_adjustment = 0;
        const auto consume = [&](const Metavision::EventCD *begin, const Metavision::EventCD *end) {
            if (begin == end || fault_injected.load()) return;
            const auto last = (end - 1)->t;
            if (previous_camera) {
                if (begin->t < *previous_camera)
                    throw std::runtime_error("validation fixture must use one camera timing segment");
                elapsed_us += std::max<std::int64_t>(1, last - *previous_camera);
            }
            previous_camera = last;
            if (elapsed_us > 8'000'000)
                throw std::runtime_error("validation fixture spans more than eight seconds");
            if (options.validation_replay_fault && elapsed_us >= 2'400'000) {
                science.abort_scientific("injected replay transport loss");
                fault_injected.store(true);
                return;
            }
            // Operational liveness uses wall-clock receipts even though the
            // recorded timing anchors in this fixture must be deterministic.
            science.stream_heartbeat();
            science.submit_with_receipt(begin, end, 1'000'000'000 + elapsed_us * 1000,
                1'700'000'000'000'000'000LL + elapsed_us * 1000);
            for (auto event = begin; event != end; ++event) {
                if (!bin_end) bin_end = event->t + 100'000;
                while (event->t >= *bin_end) {
                    ebc::bias::Iteration iteration;
                    iteration.camera_us = *bin_end;
                    iteration.requested_mode = ebc::bias::Mode::AutoTrack;
                    iteration.gains = {bias_config.kp, bias_config.ki, bias_config.kd};
                    iteration.sample = {(1'000'000 + *bin_end) * 1000, 0.1,
                                        std::exchange(on_events, 0), std::exchange(off_events, 0)};
                    iteration.decision = controller.update(iteration.sample);
                    if (iteration.decision.write_succeeded) last_adjustment = iteration.sample.monotonic_ns;
                    iteration.last_adjustment_ns = last_adjustment;
                    iteration.actual_on = bias.read(bias_config.on_name);
                    iteration.actual_off = bias.read(bias_config.off_name);
                    log.append(ebc::bias::iteration_row(iteration));
                    *bin_end += 100'000;
                }
                if (event->p) ++on_events;
                else ++off_events;
            }
            std::this_thread::sleep_until(started_at + std::chrono::microseconds(elapsed_us / 3));
        };
        cd->add_event_buffer_callback([&](const Metavision::EventCD *begin, const Metavision::EventCD *end) {
            while (begin != end) {
                const auto count = std::min<std::ptrdiff_t>(end - begin, 512);
                consume(begin, begin + count);
                begin += count;
            }
        });
        stream->start();
        try {
            while (true) {
                const auto available = stream->wait_next_buffer();
                if (available < 0 || fault_injected.load()) break;
                if (!available) continue;
                const auto buffer = stream->get_latest_raw_data();
                decoder->decode(buffer->data(), buffer->data() + buffer->size());
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        } catch (...) {
            stream->stop();
            science.abort_scientific("validation replay interrupted");
            throw;
        }
        stream->stop();
    });

    if (options.validation_ui_delay_ms) {
#ifdef EBC_BUILD_DESKTOP
        try {
            ebc::desktop::ObservationControls display;
            display.camera = "RAW replay";
            display.streaming = true;
            display.preview = !options.validation_replay_fault;
            display.width = width;
            display.height = height;
            display.preview_fps = 20;
            frame_generator.set_output_callback([&display](Metavision::timestamp, cv::Mat &frame) {
                display.frames.publish(frame);
            });
            preview_enabled.store(display.preview);
            display.tick = [&, next = std::chrono::steady_clock::now(), tab = 0, started = false]() mutable {
                if (!started) {
                    start_replay.set_value();
                    started = true;
                }
                const auto now = std::chrono::steady_clock::now();
                if (now < next) return;
                next = now + std::chrono::milliseconds(200);
                display.tab = tab;
                tab = (tab + 1) % 6;
                display.performance = science.performance();
                if (display.streaming && fault_injected.load()) {
                    display.streaming = false;
                    display.hdf5_status = "Incomplete HDF5";
                    display.hdf5_details = "injected replay transport loss";
                    write_status_line("GUI status Camera disconnected | Incomplete HDF5 preview=0");
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(options.validation_ui_delay_ms));
            };
            try {
                ebc::desktop::run_qt(display, options.auto_exit);
                if (display.preview && display.preview_frames_presented == 0)
                    throw std::runtime_error("Qt replay presented no preview frames");
                std::cout << "Qt replay presented " << display.preview_frames_presented << " preview frames" << std::endl;
                replay.get();
                science.stop();
            } catch (...) {
                try { start_replay.set_exception(std::current_exception()); } catch (const std::future_error &) {}
                if (replay.valid()) replay.wait();
                science.stop();
                throw;
            }
        } catch (...) {
            try { start_replay.set_exception(std::current_exception()); } catch (const std::future_error &) {}
            throw;
        }
#else
        start_replay.set_exception(std::make_exception_ptr(
            std::runtime_error("GUI replay validation requires the Qt desktop build")));
#endif
    } else start_replay.set_value();
    if (replay.valid()) replay.get();
    science.stop();
    log.sync();
    if (options.validation_replay_fault && !fault_injected.load())
        throw std::runtime_error("RAW fixture ended before the requested transport failure");
    if (!science.scientific_finalized())
        throw std::runtime_error(options.validation_replay_fault
            ? "injected replay transport loss: recording incomplete" : "validation replay lost data");
    if (fault_injected.load()) throw std::runtime_error("interrupted recording was incorrectly finalized");
}

} // namespace

int main(int argc, char **argv)
{
    try
    {
        if (argc > 1 && std::string(argv[1]) == "--benchmark-window-margin") {
            constexpr auto usage =
                "usage: EBCSyncCapture --benchmark-window-margin INPUT.raw OUTPUT.h5 STALL_MS "
                "[COMMAND_LIMIT [AUDIT.jsonl [--reference-lunar-history]]]";
            if (argc < 5 || argc > 8 || (argc == 8 && std::string(argv[7]) != "--reference-lunar-history"))
                throw std::invalid_argument(usage);
            const auto number = [usage](const std::string &value) {
                if (value.empty() || value.size() > 4 || value.find_first_not_of("0123456789") != std::string::npos)
                    throw std::invalid_argument(usage);
                return std::stoi(value);
            };
            const auto stall = number(argv[4]);
            const auto limit = argc >= 6 ? number(argv[5]) : 0;
            if (stall > 2000 || limit > 4096)
                throw std::invalid_argument(usage);
            std::signal(SIGINT, request_shutdown);
            std::signal(SIGTERM, request_shutdown);
            std::optional<std::filesystem::path> audit;
            if (argc >= 7) audit = argv[6];
            benchmark_window_margin(argv[2], argv[3], std::chrono::milliseconds(stall), limit, audit, argc == 8);
            return EXIT_SUCCESS;
        }
        if (argc > 1 && std::string(argv[1]) == "--benchmark-trigger-latency") {
            if (argc != 5 || (std::string(argv[2]) != "night" && std::string(argv[2]) != "day") ||
                (std::string(argv[3]) != "quiet" && std::string(argv[3]) != "burst"))
                throw std::invalid_argument("usage: EBCSyncCapture --benchmark-trigger-latency night|day quiet|burst OUTPUT.h5");
            std::signal(SIGINT, request_shutdown);
            std::signal(SIGTERM, request_shutdown);
            benchmark_throughput(argv[3], argv[4], -1, false, argv[2]);
            return EXIT_SUCCESS;
        }
        if (argc > 1 && std::string(argv[1]) == "--benchmark-throughput") {
            constexpr auto usage =
                "usage: EBCSyncCapture --benchmark-throughput sustained|burst "
                "[OUTPUT.h5 none|0..9 [--force-writer-overload]]";
            if (argc != 3 && argc != 5 && argc != 6) throw std::invalid_argument(usage);
            std::optional<std::filesystem::path> output;
            int compression = -1;
            const bool force_overload = argc == 6;
            if (argc >= 5) {
                output = argv[3];
                const std::string codec = argv[4];
                if (codec != "none") {
                    if (codec.size() != 1 || codec.front() < '0' || codec.front() > '9')
                        throw std::invalid_argument(usage);
                    compression = codec.front() - '0';
                }
                if (force_overload && (std::string(argv[5]) != "--force-writer-overload" ||
                                       std::string(argv[2]) != "burst"))
                    throw std::invalid_argument(usage);
            }
            std::signal(SIGINT, request_shutdown);
            std::signal(SIGTERM, request_shutdown);
            benchmark_throughput(argv[2], output, compression, force_overload);
            return EXIT_SUCCESS;
        }
        auto options = parse_options(argc, argv);
        if (options.validation_replay) {
            validate_replay(options);
            return EXIT_SUCCESS;
        }
        auto settings = ebc::profiles::ApplicationSettings::load();
        apply_recording_settings(options, settings);
        if (!options.performance_explicit && settings.overload_policy == "realtime")
            options.performance.policy = ebc::performance::OverloadPolicy::Realtime;
        std::signal(SIGINT, request_shutdown);
        std::signal(SIGTERM, request_shutdown);
        ebc::desktop::RunControls run_controls;
#ifdef EBC_BUILD_DESKTOP
        if (!options.headless) run_controls = ebc::desktop::run_qt;
#else
        if (options.start_preview || options.validation_ui_delay_ms)
            throw std::invalid_argument("preview and UI validation require the Qt desktop build");
#endif
        if (options.headless && (options.start_preview || options.validation_ui_delay_ms))
            throw std::invalid_argument("--headless cannot be combined with preview or UI validation");
        EBCSyncCapture application;
        application.run(options.auto_exit, options.start_preview,
                        options.start_detection, options.scientific_hdf5,
                        options.continuous_hdf5,
                        options.raw_recording_root, options.raw_reserve_bytes, options.raw_cycle,
                        options.observing_metadata, options.detection_profile,
                        options.hdf5_compression.value_or(1), options.performance,
                        options.validation_stalls, options.bias_calibration, options.bias_mode, options.pid_log,
                        std::move(settings), options.validation_ui_delay_ms, options.pps_epoch_fifo, options.validation_hdf5_cycle,
                        options.validation_reconnect, options.validation_pps, options.raw_gap, std::move(run_controls),
                        options.validation_camera_raw, options.recovery_audit);
        return EXIT_SUCCESS;
    }
    catch (const std::exception &error)
    {
        std::cerr << "EBCSyncCapture failed: " << error.what() << std::endl;
        return EXIT_FAILURE;
    }
}
