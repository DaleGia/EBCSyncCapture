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
#include <metavision/sdk/ui/utils/mt_window.h>
#include <metavision/hal/facilities/i_ll_biases.h>
#include <metavision/hal/facilities/i_trigger_in.h>
#include <metavision/hal/facilities/i_roi.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <ctime>
#include <filesystem>
#include <functional>
#include <iostream>
#include <mutex>
#include <optional>
#include <string>
#include <cstdlib>
#include <iomanip>
#include <limits>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <vector>

#include "EBCSyncCapture.hpp"
#include "GUIProfilesWindow.hpp"
#include "PPSSync.hpp"
#include "GNSS.hpp"
#include "acquisition/bounded_queue.hpp"
#include "acquisition/decoded_source.hpp"
#include "acquisition/ring_buffer.hpp"
#include "GUIPerformanceWindow.hpp"
#include "bias/live_config.hpp"
#include "bias/diagnostic_log.hpp"
#include "timing/pps_epoch_input.hpp"
#include "GUIBiasDiagnostics.hpp"
#include <ctime>
#include <unistd.h>
#include <metavision/hal/facilities/i_hw_identification.h>
#include <metavision/hal/utils/raw_file_header.h>
#include "processing/live_science.hpp"
#include "profiles/live_profiles.hpp"
#include "recording/scientific_async_writer.hpp"
#include "recording/raw_validation.hpp"

namespace {

struct ApplicationOptions {
    std::chrono::milliseconds auto_exit{0};
    bool start_preview{false};
    bool start_detection{false};
    std::optional<std::filesystem::path> scientific_hdf5;
    bool continuous_hdf5{false};
    std::optional<int> hdf5_compression;
    std::optional<std::filesystem::path> raw_recording_root;
    std::uintmax_t raw_reserve_bytes{1ULL << 30};
    std::chrono::milliseconds raw_cycle{0};
    ebc::recording::ObservationMetadata observing_metadata;
    std::optional<std::filesystem::path> detection_profile;
    ebc::performance::LiveConfig performance;
    bool performance_explicit{false};
    int validation_ui_delay_ms{0};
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
            else if (value == "auto-tune") options.bias_mode = ebc::bias::Mode::AutoTune;
            else if (value == "auto-track") options.bias_mode = ebc::bias::Mode::AutoTrack;
            else throw std::invalid_argument("bias mode must be manual, auto-tune or auto-track");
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
        if (argument == "--raw-reserve-bytes" || argument == "--raw-cycle-ms") {
            if (index + 1 >= argc) throw std::invalid_argument("missing RAW option value");
            const std::string value = argv[++index];
            if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos)
                throw std::invalid_argument("RAW option must be a nonnegative integer");
            const auto number = std::stoull(value);
            if (argument == "--raw-reserve-bytes") options.raw_reserve_bytes = number;
            else {
                if (number < 100 || number > 60'000) throw std::invalid_argument("RAW cycle must be 100..60000 ms");
                options.raw_cycle = std::chrono::milliseconds(number);
            }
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
                "usage: EBCSyncCapture [--start-preview] [--start-detection] "
                "[--detection-profile PROFILE.json] "
                "[--scientific-hdf5 UNIQUE_OUTPUT.h5] "
                "[--continuous-hdf5 UNIQUE_OUTPUT.h5] "
                "[--hdf5-compression none|0..9] [--performance-config CONFIG.json] "
                "[--raw-recording-root EXISTING_DIRECTORY] "
                "[--raw-reserve-bytes BYTES] [--raw-cycle-ms INTERVAL] "
                "[--target NAME] [--telescope NAME] [--filter NAME] "
                "[--bias-mode manual|auto-tune|auto-track] [--bias-calibration FILE.json] "
                "[--pid-log FILE.csv] [--pps-epoch-fifo PATH] [--record-from-settings] "
                "[--auto-exit-ms POSITIVE_INTEGER]");
        }
        const std::string value = argv[++index];
        std::size_t consumed = 0;
        const auto milliseconds = std::stoll(value, &consumed);
        if (consumed != value.size() || milliseconds <= 0 ||
            milliseconds > 3'600'000) {
            throw std::invalid_argument(
                "--auto-exit-ms must be between 1 and 3600000");
        }
        options.auto_exit = std::chrono::milliseconds{milliseconds};
        have_auto_exit = true;
    }
    if (options.raw_cycle.count() && (!options.raw_recording_root || options.auto_exit.count() == 0))
        throw std::invalid_argument("RAW cycling requires --raw-recording-root and --auto-exit-ms");
    if (options.hdf5_compression && !options.scientific_hdf5 && !options.use_recording_settings)
        throw std::invalid_argument("--hdf5-compression requires an HDF5 recording mode");
    if ((options.validation_stalls.science.count() || options.validation_stalls.writer.count() ||
         options.validation_ui_delay_ms) &&
        (options.auto_exit.count() == 0 || options.auto_exit.count() > 30'000))
        throw std::invalid_argument("validation stalls require --auto-exit-ms up to 30000");
    if (options.validation_stalls.writer.count() && !options.scientific_hdf5)
        throw std::invalid_argument("writer stall requires a scientific HDF5 recording mode");
    if (options.bias_mode != ebc::bias::Mode::Manual && !options.bias_calibration)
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
    static constexpr std::size_t science_queue_blocks = 4096;
    static constexpr std::size_t writer_queue_commands = 4096;
    static constexpr std::size_t preview_queue_bytes = 128ULL * 1024 * 1024;
    static constexpr std::size_t science_queue_bytes = 512ULL * 1024 * 1024;
    static constexpr std::int64_t required_history_us = 2'000'000;
    static constexpr std::size_t event_pool_bytes = 1024ULL * 1024 * 1024;
    static constexpr std::size_t events_per_slot = 512;
    // Leave room for new callbacks while history and off-ring pins are resident.
    static constexpr std::size_t ring_bytes = 768ULL * 1024 * 1024;
    static constexpr std::size_t writer_queue_bytes = 512ULL * 1024 * 1024;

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
                   std::function<void(const ebc::recording::ProfileRevision &)> profile_audit_sink)
        : frame_generator_(frame_generator), preview_enabled_(preview_enabled),
          pool_(event_pool_bytes, events_per_slot),
          preview_queue_(preview_queue_blocks, preview_queue_bytes),
          science_queue_(science_queue_blocks, science_queue_bytes),
          ring_(required_history_us, ring_bytes),
          scientific_continuous_(scientific_continuous),
          performance_config_(performance),
          overload_policy_(performance.policy),
          bias_(bias),
          science_test_stall_(validation_stalls.science),
          scientific_path_(scientific_output),
          timing_segment_sink_(std::move(timing_segment_sink)),
          raw_gap_sink_(std::move(raw_gap_sink)),
          observation_audit_sink_(std::move(observation_audit_sink)),
          profiles_(profiles), profile_audit_sink_(std::move(profile_audit_sink)),
          scientific_writer_(scientific_output
                                 ? std::make_unique<ebc::recording::ScientificAsyncWriter>(
                                       *scientific_output, width, height, writer_queue_commands,
                                       writer_queue_bytes, hdf5_compression,
                                       std::move(scientific_metadata), validation_stalls.writer)
                                 : nullptr),
          science_pipeline_((detection_enabled ||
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

    void submit(const Metavision::EventCD *begin,
                const Metavision::EventCD *end) noexcept {
        const auto receipt = monotonic_now_ns();
        try {
            const auto receipt_system_utc =
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::system_clock::now().time_since_epoch())
                    .count();
            source_.submit(begin, end, receipt, receipt_system_utc,
                           [](const Metavision::EventCD &event) {
                return ebc::acquisition::Event{
                    event.t, event.x, event.y,
                    static_cast<std::uint8_t>(event.p)};
            });
        } catch (const std::exception &error) {
            callback_failures_.fetch_add(1, std::memory_order_relaxed);
            std::lock_guard<std::mutex> guard(error_mutex_);
            last_error_ = error.what();
        }
        const auto elapsed = monotonic_now_ns() - receipt;
        ++callback_count_;
        callback_total_ns_ += elapsed;
        callback_max_ns_ = std::max(callback_max_ns_, elapsed);
        auto bucket = std::size_t{0};
        while (bucket + 1 < callback_latency_.size() && elapsed > (1LL << bucket) * 1000)
            ++bucket;
        ++callback_latency_[bucket];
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

    void submit_epoch(const PPSAssociation &association) {
        if (!has_scientific_writer() || !association.anchor) return;
        const auto &anchor = *association.anchor;
        std::lock_guard<std::mutex> guard(pps_writer_mutex_);
        if (anchor.segment != pps_writer_segment_ || anchor.camera_us < pps_writer_origin_) {
            std::cerr << "Associated PPS edge outside the current HDF5 segment origin\n";
            return;
        }
        if (!scientific_writer_->try_pps({anchor.segment, anchor.camera_us, anchor.utc_ns,
                anchor.uncertainty_ns, association.intervalUs.value_or(0),
                association.jitterUs.value_or(0), static_cast<std::int64_t>(association.quality)}))
            record_processing_error(std::runtime_error("scientific writer rejected a PPS anchor"));
    }

    void submit_gnss(const GNSSSnapshot &snapshot) noexcept {
        if (!has_scientific_writer()) {
            return;
        }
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
        if (!scientific_writer_->try_gnss(sample)) {
            processing_failures_.fetch_add(1, std::memory_order_relaxed);
            std::lock_guard<std::mutex> guard(error_mutex_);
            last_error_ = "scientific writer rejected a GNSS report: " +
                          scientific_writer_->error();
        }
    }

    // Called by the SDK decoding thread alongside CD callbacks. Before the
    // first CD block or around a backwards trigger timestamp, retain the
    // exact trigger but leave the segment hint unresolved.
    void submit_external_trigger(const Metavision::EventExtTrigger &trigger,
                                 std::int64_t receipt_ns) noexcept {
        if (!has_scientific_writer()) return;
        if (trigger.t < trigger_segment_origin_us_ || trigger.t < last_external_trigger_us_)
            trigger_segment_hint_ = -1;
        last_external_trigger_us_ = trigger.t;
        try {
            if (!scientific_writer_->try_external_trigger(trigger_segment_hint_, trigger.t,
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
        if (scientific_writer_) scientific_writer_->abort(reason);
    }

    bool scientific_finalized() const {
        return !scientific_writer_ || scientific_writer_->metrics().finalized;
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
        const bool upstream_failure =
            callback_failures_.load() != 0 || source.pool_rejected_events != 0 ||
            science.rejected_events != 0 ||
            ring.rejected_events != 0 || processing_failures_.load() != 0;
        if (scientific_writer_ && upstream_failure) {
            scientific_writer_->abort(
                "upstream acquisition or science-processing integrity failure");
        }
        const bool scientific_ok =
            scientific_writer_ ? scientific_writer_->close() : true;
        const auto writer = scientific_writer_
                                ? scientific_writer_->metrics()
                                : ebc::recording::ScientificWriterMetrics{};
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
                  << static_cast<bool>(scientific_writer_)
                  << " scientific_written_events=" << writer.written_events
                  << " scientific_queue_high_water_bytes="
                  << writer.high_water_bytes
                  << " scientific_rejected_events=" << writer.rejected_events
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
            if (scientific_writer_ && !scientific_writer_->error().empty()) {
                std::cerr << " scientific_error=" << scientific_writer_->error();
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
        LiveSnapshot snapshot;
        snapshot.preview = preview_queue_.metrics();
        snapshot.science = science_queue_.metrics();
        snapshot.pool = pool_.metrics();
        snapshot.history = science_pipeline_ ? science_pipeline_->ring_metrics() : ring_.metrics();
        const auto source = source_.snapshot();
        const auto raw = raw_status.writer ? raw_status.writer->metrics() :
            ebc::recording::RawAsyncWriter::Metrics{};
        const auto writer = scientific_writer_ ? scientific_writer_->metrics() :
            ebc::recording::ScientificWriterMetrics{};
        if (raw_status.writer) {
            snapshot.raw = {raw.bytes, raw_status.writer->capacity(), raw.high_water,
                raw.oldest_monotonic_ns, raw.buffers, raw_status.writer->maximum_buffers,
                raw.high_water_buffers};
        }
        snapshot.hdf5 = {writer.queued_bytes, writer_queue_bytes, writer.high_water_bytes,
            writer.oldest_monotonic_ns, writer.queued_commands, writer_queue_commands,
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
                             full_history_expected && science_pipeline_ ? required_history_us : 0);
        monitor_.set_stream_heartbeat(heartbeat_ns_.load());
        monitor_.set_stream_expected(now - start >= performance_config_.monitor.stream_stall_ns);
        if (!scientific_writer_ && raw_status.session != last_raw_session_) {
            monitor_.reset_written();
            observed_written_ = 0;
            last_raw_session_ = raw_status.session;
        }
        const auto written = scientific_writer_ ? writer.last_written : raw.last_written;
        if (written && written->total_events != observed_written_) {
            monitor_.observe(Stage::Written, *written);
            observed_written_ = written->total_events;
        }
        const auto lost = source.pool_rejected_events + snapshot.science.rejected_events;
        monitor_.set_integrity_counters(lost, skipped_detection_bins_.load(), missed_pps);
        const bool raw_active = static_cast<bool>(raw_status.writer);
        const bool active = scientific_writer_ || raw_active || raw_status.failed;
        const bool failed = writer.failed || raw.failed || raw_status.failed ||
            callback_failures_.load() != 0 || processing_failures_.load() != 0 ||
            (scientific_writer_ && (lost != 0 || snapshot.history.rejected_events != 0));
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
        const auto hdf5_space = scientific_path_ ? space_for(*scientific_path_) : std::nullopt;
        snapshot.disk_available = hdf5_space ? hdf5_space : raw_space;
        if (raw_space && hdf5_space) snapshot.disk_available = std::min(*raw_space, *hdf5_space);
        if (!active) snapshot.disk_available = space_for(std::filesystem::path{"."});
        auto hdf5_bytes = scientific_path_ ? std::filesystem::file_size(
            scientific_path_->string() + ".partial", filesystem_error) : 0;
        if (filesystem_error) hdf5_bytes = 0;
        const auto bytes = raw.written_bytes + hdf5_bytes;
        snapshot.output_bytes = bytes;
        if (active && (recording_started_ns_ == 0 || (raw_active && !scientific_writer_ &&
                                                     raw_status.session != previous_disk_raw_session_)))
            recording_started_ns_ = now;
        if (!active) recording_started_ns_ = 0;
        if (recording_started_ns_ != 0) snapshot.recorded_seconds = (now - recording_started_ns_) / 1e9;
        snapshot.candidates = live_candidates_.load();
        const auto cpu = std::clock();
        if (previous_performance_ns_ > 0 && now > previous_performance_ns_) {
            const auto seconds = (now - previous_performance_ns_) / 1e9;
            snapshot.process_cpu_percent = 100.0 * (cpu - previous_cpu_) / CLOCKS_PER_SEC / seconds;
            if (raw_status.session == previous_disk_raw_session_ && bytes >= previous_disk_bytes_)
                snapshot.disk_bytes_per_second = (bytes - previous_disk_bytes_) / seconds;
        }
        previous_disk_bytes_ = bytes;
        previous_disk_raw_session_ = raw_status.session;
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
        const auto fill = [](const QueueSample &queue) {
            return std::max(queue.capacity_bytes ?
                static_cast<double>(queue.used_bytes) / queue.capacity_bytes : 0.0,
                queue.command_capacity ?
                static_cast<double>(queue.commands) / queue.command_capacity : 0.0);
        };
        const bool critical_now = science_pipeline_ &&
            (snapshot.metrics.processing_lag_us.value_or(0) >= config.lag_threshold_us[2] ||
             fill(science) >= config.queue_threshold[2] ||
             (science.oldest_receipt_monotonic_ns &&
              now - *science.oldest_receipt_monotonic_ns >= config.lag_threshold_us[2] * 1000));
        if (critical_now) {
            science_critical_ = true;
            science_recovery_ = 0;
        } else if (++science_recovery_ >= config.recovery_samples) {
            science_critical_ = false;
            science_recovery_ = 0;
        }
        const bool fallback_feasible = scientific_writer_ && !scientific_continuous_ &&
            hdf5_space && *hdf5_space >= fallback_minimum_space &&
            fill(snapshot.hdf5) < config.queue_threshold[0] &&
            (!writer.oldest_monotonic_ns ||
             now - *writer.oldest_monotonic_ns < config.lag_threshold_us[1] * 1000);
        if (bias_) bias_->overload(science_critical_ && !failed && !snapshot.metrics.stream_stalled);
        const auto actions = choose_actions(policy(), snapshot.metrics,
                                            science_critical_, fallback_feasible);
        const bool old_preview = preview_shed_.exchange(actions.shed_preview);
        skip_detection_.store(actions.skip_detection && old_preview);
        if (actions.continuous_fallback && old_preview)
            request_fallback_.store(true);
        snapshot.preview_shed = actions.shed_preview;
        snapshot.realtime_skip = skip_detection_.load();
        snapshot.continuous_fallback = fallback_active_.load();
        if (snapshot.metrics.warning != previous_warning_ || old_preview != snapshot.preview_shed ||
            snapshot.realtime_skip != previous_skip_ ||
            snapshot.metrics.recording_integrity != previous_integrity_) {
            std::cerr << "Performance transition monotonic_ns=" << now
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
                      << " writer_queue_age_ms=" << (writer.oldest_monotonic_ns ?
                          (now - *writer.oldest_monotonic_ns) / 1'000'000 : -1)
                      << " incoming_ev_s=" << snapshot.metrics.incoming_events_per_second
                      << " written_ev_s=" << snapshot.metrics.written_events_per_second
                      << " dropped=" << snapshot.metrics.software_dropped_events
                      << " failed=" << failed << '\n';
            previous_warning_ = snapshot.metrics.warning;
            previous_skip_ = snapshot.realtime_skip;
            previous_integrity_ = snapshot.metrics.recording_integrity;
        }
        log_losses("pool", pool_losses_.take(), 0);
        log_losses("science", science_queue_.take_loss_intervals(), 0);
        log_losses("preview", preview_queue_.take_loss_intervals(), 0);
        log_losses("history",
            science_pipeline_ ? science_pipeline_->take_ring_losses() : ring_.take_loss_intervals(), 0);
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

    void science_loop() noexcept {
        while (const auto block = science_queue_.wait_pop()) {
            try {
                if (science_test_stall_.count() && processed_events_ && block->metadata().receipt_monotonic_ns - science_start_ns_ >= 350'000'000) {
                    std::this_thread::sleep_for(science_test_stall_);
                    science_test_stall_ = {};
                }
                if (!processed_events_) science_start_ns_ = block->metadata().receipt_monotonic_ns;
                if (has_scientific_writer()) {
                    const auto &meta = block->metadata();
                    const auto timing = timeline_.observe_block(meta.first_event_index, block->events().size(),
                        block->first_camera_us(), block->last_camera_us(), meta.receipt_monotonic_ns,
                        meta.receipt_system_utc_ns, meta.sequence == 0);
                    if (timing.segment != meta.segment)
                        throw std::runtime_error("HDF5 timing segments disagree with acquisition segments");
                }
                if (science_pipeline_) {
                    const auto &meta = block->metadata();
                    const bool fallback_requested = request_fallback_.exchange(false);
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
                    science_pipeline_->consume(block, skip);
                    if (bias_ && science_pipeline_->take_transient_inhibition()) bias_->transient();
                    skipped_detection_bins_.store(science_pipeline_->skipped_detection_bins());
                    live_candidates_.store(science_pipeline_->candidate_count(), std::memory_order_relaxed);
                } else {
                    update_writer_segment(block);
                    ring_.append(block);
                }
                if (has_scientific_writer() && (scientific_continuous_ || fallback_active_.load()) &&
                    !scientific_writer_->try_block(block)) {
                    throw std::runtime_error(
                        "scientific writer rejected a continuous event block: " +
                        scientific_writer_->error());
                }
                if (has_scientific_writer() && !scientific_writer_->try_system_receipt(block))
                    throw std::runtime_error("scientific writer rejected block timing receipt");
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
        if (science_pipeline_) {
            try {
                science_pipeline_->finish();
            } catch (const std::exception &error) {
                record_processing_error(error);
            }
        } else if (has_scientific_writer() && have_direct_writer_segment_) {
            if (!scientific_writer_->try_end_segment(
                    direct_writer_segment_, direct_writer_last_source_)) {
                record_processing_error(std::runtime_error(
                    "scientific writer rejected a continuous timing-segment end: " +
                    scientific_writer_->error()));
            }
            have_direct_writer_segment_ = false;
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

    std::unique_ptr<ebc::processing::LiveSciencePipeline>
    make_science_pipeline() {
        const auto &profile = profiles_.initial();
        return std::make_unique<ebc::processing::LiveSciencePipeline>(
            required_history_us, ring_bytes, profile.detector, profile.pre_trigger_us, profile.post_trigger_us,
            [this](std::uint64_t, const ebc::detection::Candidate &candidate) {
                if (has_scientific_writer() &&
                    !scientific_writer_->try_candidate(candidate)) {
                    throw std::runtime_error(
                        "scientific writer rejected a detection candidate: " +
                        scientific_writer_->error());
                }
            },
            [this](ebc::recording::MaterializedTriggerWindow &&window) {
                if (!has_scientific_writer()) {
                    return;
                }
                const bool accepted =
                    scientific_continuous_
                        ? scientific_writer_->try_window_metadata(std::move(window))
                        : scientific_writer_->try_window(std::move(window));
                if (!accepted) {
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
                        timeline_.segments().back().session_origin_us,
                        first->metadata().first_event_index)) {
                    throw std::runtime_error(
                        "scientific writer rejected a timing-segment start: " +
                        scientific_writer_->error());
                }
                register_pps_segment(first);
            },
            [this](std::uint64_t segment, std::uint64_t last_source) {
                if (has_scientific_writer() &&
                    !scientific_writer_->try_end_segment(segment, last_source)) {
                    throw std::runtime_error(
                        "scientific writer rejected a timing-segment end: " +
                        scientific_writer_->error());
                }
            }, [this](auto segment, auto boundary, auto source, auto event_time, auto serialized_end) {
                return profiles_.apply_at(segment, boundary, source, event_time, serialized_end,
                    [this](ebc::recording::ProfileRevision revision) {
                        profile_audit_sink_(revision);
                        if (has_scientific_writer() && !scientific_writer_->try_profile_revision(std::move(revision)))
                            throw std::runtime_error("scientific writer rejected detection configuration history");
                    });
            }, profile.kind == ebc::profiles::ObservationKind::Meteor,
            [this](const ebc::detection::MeteorTrack &track) {
                if (has_scientific_writer() && !scientific_writer_->try_meteor_track(track))
                    throw std::runtime_error("scientific writer rejected meteor fit history");
            }, [this](const ebc::performance::DetectionGap &gap) {
                std::cerr << "Detection coverage gap segment=" << gap.segment
                          << " begin_camera_us=" << gap.begin_us << " end_camera_us=" << gap.end_us
                          << " first_source=" << gap.first_source << " end_source=" << gap.end_source
                          << " skipped_bins=" << gap.bins << '\n';
                if (has_scientific_writer() && !scientific_writer_->try_detection_gap(gap))
                    throw std::runtime_error("scientific writer rejected a detection coverage gap");
            }, ebc::profiles::lunar_confirmation(profile), [this](const auto &flash) {
                if (has_scientific_writer() && !scientific_writer_->try_lunar_flash(flash))
                    throw std::runtime_error("scientific writer rejected lunar confirmation");
            });
    }

    void register_pps_segment(const ebc::acquisition::EventBlockRef &block) {
        std::lock_guard<std::mutex> guard(pps_writer_mutex_);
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
                    timeline_.segments().back().session_origin_us,
                    metadata.first_event_index)) {
                throw std::runtime_error(
                    "scientific writer rejected a continuous timing-segment start: " +
                    scientific_writer_->error());
            }
            register_pps_segment(block);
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
    const bool scientific_continuous_;
    const ebc::performance::LiveConfig performance_config_;
    std::atomic<ebc::performance::OverloadPolicy> overload_policy_;
    ebc::bias::LiveController *const bias_;
    std::chrono::milliseconds science_test_stall_;
    std::int64_t science_start_ns_{0};
    const std::optional<std::filesystem::path> scientific_path_;
    std::function<void(std::uint64_t)> timing_segment_sink_;
    std::function<void()> raw_gap_sink_;
    std::function<void(const ebc::acquisition::EventBlockRef &)>
        observation_audit_sink_;
    ebc::profiles::LiveProfiles &profiles_;
    std::function<void(const ebc::recording::ProfileRevision &)> profile_audit_sink_;
    std::unique_ptr<ebc::recording::ScientificAsyncWriter> scientific_writer_;
    std::unique_ptr<ebc::processing::LiveSciencePipeline> science_pipeline_;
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
    std::atomic<bool> request_fallback_{false};
    std::atomic<bool> fallback_active_{false};
    std::atomic<std::int64_t> heartbeat_ns_{-1};
    std::atomic<std::int64_t> segment_span_us_{0};
    std::atomic<std::uint64_t> skipped_detection_bins_{0};
    std::atomic<std::uint64_t> live_candidates_{0};
    std::uint64_t processed_events_{0};
    std::uint64_t observed_written_{0};
    std::uint64_t last_raw_session_{0};
    std::uint64_t previous_disk_raw_session_{0};
    std::uint64_t previous_disk_bytes_{0};
    std::int64_t previous_performance_ns_{0};
    std::int64_t recording_started_ns_{0};
    std::int64_t peak_sampled_lag_us_{0};
    std::clock_t previous_cpu_{0};
    bool science_critical_{false};
    bool previous_skip_{false};
    bool applying_realtime_skip_{false};
    std::size_t science_recovery_{0};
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
    std::mutex pps_writer_mutex_;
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
                         std::optional<std::filesystem::path> ppsEpochFifo)
{
    this->observingMetadata = std::move(observingMetadata);
    this->rawReserveBytes = rawReserveBytes;
    this->rawCycle = rawCycle;
    this->accumulationTimeUs = settings.preview_window_us;
    this->fps = settings.preview_fps;
    this->controlScreen.tabs->setActiveTab(settings.selected_tab);
    if (!settings.raw_directory.empty() && std::filesystem::is_directory(settings.raw_directory))
        this->controlScreen.capture->saveLocation->setValue(settings.raw_directory);
    // GPSD updates only the thread-safe model. NanoGUI widgets are refreshed by
    // EBCControlScreen on the UI thread. A generic GPSD TPV timestamp is not
    // assumed to identify a PPS epoch.
    this->ppsSync.startSegment(0);
    this->isTransmissionEnabled.store(startPreview);
    this->controlScreen.setRefreshCallback([this] { this->updateTimingGUI(); });

    /* CONNECT TO CAMERA */
    // open the first available camera
    this->camera = Metavision::Camera::from_first_available();
    this->camera.add_runtime_error_callback([this](const Metavision::CameraException &error) {
        std::lock_guard<std::mutex> guard(this->cameraFaultMutex);
        if (this->cameraFault.empty()) this->cameraFault = error.what();
    });
    auto *biases = this->camera.get_device().get_facility<Metavision::I_LL_Biases>();
    if (!biases && biasCalibration)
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
            [this] { return this->camera.is_running(); },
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
    auto initial = ebc::profiles::defaults().front();
    if (detectionProfile) initial = ebc::profiles::load(*detectionProfile, width, height, history);
    else if (!settings.detection_profile.is_null()) {
        try {
            auto saved = ebc::profiles::from_json(settings.detection_profile);
            ebc::profiles::validate(saved, width, height, history);
            initial = std::move(saved);
        } catch (const std::exception &error) {
            settings.error = std::string("Saved profile: ") + error.what();
        }
    }
    const bool detectionEnabled = startDetection || (scientificOutput && !continuousHdf5);
    ebc::profiles::LiveProfiles profiles(initial, width, height, history);
    auto *profile_window = new GUIProfilesWindow(this->controlScreen, profiles, width, height,
                                                 history, detectionEnabled);
    auto *profile_status = new nanogui::Label(this->controlScreen.detection,
        detectionEnabled ? initial.name : "Detection disabled for this launch");
    auto *profile_button = new nanogui::Button(this->controlScreen.detection, "Detection profiles");
    profile_button->setCallback([profile_window] { profile_window->open(); });
    this->controlScreen.controlScreen->performLayout();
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
                               {"firmware_version", configuration.firmware_version},
                               {"event_encoding", configuration.data_encoding_format},
                               {"sensor_width", camera.geometry().width()},
                               {"sensor_height", camera.geometry().height()}}
                    .dump();
            metadata.filter_configuration_json = this->detectionConfiguration;
            metadata.observation_json =
                nlohmann::json{
                    {"session_time_basis",
                     "camera elapsed time with host monotonic gaps across segment resets"},
                    {"session_time_basis_uncertainty",
                     "transport latency is uncalibrated"},
                    {"absolute_utc_status", ppsEpochFifo ?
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
        });
    auto *capture_summary = new nanogui::Label(this->controlScreen.capture,
        scientificOutput ? (continuousHdf5 ? "Continuous HDF5" : "Triggered HDF5") : "Native RAW available");
    auto *capture_stats = new nanogui::Label(this->controlScreen.capture, "0 s  |  0 MB  |  0 candidates");
    auto *performance_status = this->controlScreen.performanceStatus;
    auto *performance_window = this->controlScreen.performance;
    std::array<nanogui::Label *, 8> performance_rows{};
    for (auto &row : performance_rows) {
        row = new nanogui::Label(performance_window, "Waiting for acquisition telemetry");
        row->setFixedWidth(570);
    }
    auto *set = this->controlScreen.settings;
    new nanogui::Label(set, "Preview refresh rate (frames/s)");
    auto *preview_rate = new nanogui::IntBox<int>(set, settings.preview_fps);
    preview_rate->setMinValue(1);
    preview_rate->setMaxValue(120);
    preview_rate->setEditable(true);
    preview_rate->setCallback([this, &live_processing](int value) {
        live_processing.set_preview_fps(value);
        this->fps = value;
    });
    new nanogui::Label(set, "Overload policy");
    auto *overload_policy = new nanogui::ComboBox(set, {"Preserve science", "Real-time detection"});
    overload_policy->setSelectedIndex(static_cast<int>(live_processing.policy()));
    overload_policy->setCallback([&live_processing](int selected) {
        live_processing.set_policy(static_cast<ebc::performance::OverloadPolicy>(selected));
    });
    new nanogui::Label(set, "Recording mode for the next armed launch");
    auto *launch_mode = new nanogui::ComboBox(set, {"Preview only", "Native RAW", "Continuous HDF5",
        "Triggered HDF5", "RAW and triggered HDF5"});
    launch_mode->setSelectedIndex(settings.launch_recording_mode);
    launch_mode->setCallback([&settings](int value) { settings.launch_recording_mode = value; });
    new nanogui::Label(set, "HDF5 compression for the next armed launch");
    auto *compression = new nanogui::IntBox<int>(set, settings.compression);
    compression->setMinValue(-1);
    compression->setMaxValue(9);
    compression->setEditable(true);
    compression->setTooltip("-1 stores uncompressed events. 0–9 select the lossless deflate level.");
    compression->setCallback([&settings](int value) { settings.compression = value; });
    new nanogui::Label(set, "Launch with --record-from-settings to arm the saved mode.");
    auto *settings_status = new nanogui::Label(set, settings.error.empty() ?
        "Settings are saved when you close the application" : settings.error);
    settings_status->setFixedWidth(570);
    const auto save_settings = [this, &settings, &live_processing, validationUiDelayMs] {
        settings.preview_window_us = this->accumulationTimeUs;
        settings.preview_fps = this->fps;
        if (!validationUiDelayMs) settings.selected_tab = this->controlScreen.tabs->activeTab();
        settings.raw_directory = this->controlScreen.capture->saveLocation->value();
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
    auto *save = new nanogui::Button(set, "Save settings");
    save->setCallback([save_settings, settings_status, &settings] {
        try {
            save_settings();
            settings.error.clear();
            settings_status->setCaption("Settings saved");
        } catch (const std::exception &error) {
            settings_status->setCaption(error.what());
        }
    });

    auto *bias_panel = this->controlScreen.cameraWindow;
    new nanogui::Label(bias_panel, "Bias mode");
    auto *mode_control = new nanogui::ComboBox(bias_panel,
        std::vector<std::string>{"Manual", "Auto Tune", "Locked", "Auto Track"});
    mode_control->setSelectedIndex(static_cast<int>(biasMode));
    mode_control->setEnabled(live_bias && live_bias->eligible());
    mode_control->setCallback([controller = live_bias.get()](int mode) {
        if (controller) controller->request_mode(static_cast<ebc::bias::Mode>(mode));
    });
    new nanogui::Label(bias_panel, "Pointing");
    auto *pointing = new nanogui::CheckBox(bias_panel, "Moving telescope");
    pointing->setEnabled(static_cast<bool>(live_bias));
    pointing->setCallback([controller = live_bias.get()](bool moving) {
        if (controller) controller->pointing(moving);
    });
    auto *restore = new nanogui::Button(bias_panel, "Restore original contrast biases");
    restore->setEnabled(live_bias && live_bias->eligible());
    restore->setCallback([controller = live_bias.get()] { if (controller) controller->request_restore(); });
    auto *bias_state = new nanogui::Label(bias_panel,
        live_bias && live_bias->eligible() ? "Manual" : "Calibration required for automatic modes");
    const std::array<nanogui::IntBox<int> *, 5> bias_fields{bias_panel->diffOn, bias_panel->diffOff,
        bias_panel->bandwidth, bias_panel->hpf, bias_panel->refr};
    const std::array<const char *, 5> bias_names{"bias_diff_on", "bias_diff_off", "bias_fo", "bias_hpf", "bias_refr"};
    std::array<bool, 5> bias_editable{};
    for (std::size_t i = 0; i < bias_fields.size(); ++i) {
        Metavision::LL_Bias_Info info;
        bias_editable[i] = biases && biases->get_bias_info(bias_names[i], info) && info.is_modifiable();
        bias_fields[i]->setEditable(bias_editable[i]);
        if (!bias_editable[i]) bias_fields[i]->setTooltip("This bias is unavailable or read-only on the connected camera");
    }
    this->controlScreen.controlScreen->performLayout();

    auto *pid_window = new GUIBiasDiagnostics(this->controlScreen.controlScreen, live_bias.get(),
        {calibration.controller.kp, calibration.controller.ki, calibration.controller.kd});
    auto *pid_button = new nanogui::Button(bias_panel, "PID diagnostics");
    pid_button->setEnabled(static_cast<bool>(live_bias));
    pid_button->setCallback([pid_window] { pid_window->setVisible(true); });
    this->controlScreen.controlScreen->performLayout();
    const auto graphics = this->controlScreen.controlScreen->nvgContext();
    pid_window->performLayout(graphics);
    pid_window->setSize(pid_window->preferredSize(graphics));

    this->controlScreen.setRefreshCallback(
        [this, profile_window, performance_status, performance_rows, &live_processing,
         controller = live_bias.get(), bias_panel, bias_fields, bias_editable, mode_control, bias_state, pid_window, capture_summary, capture_stats,
         scientificOutput, continuousHdf5,
         &profiles, profile_status, detectionEnabled, validationUiDelayMs,
         next_update = std::chrono::steady_clock::time_point{},
         validation_tab = 0,
         next_detail_update = std::chrono::steady_clock::time_point{}]() mutable {
            this->updateTimingGUI();
            if (profile_window->visible()) profile_window->refresh();
            const auto now = std::chrono::steady_clock::now();
            if (now < next_update) return;
            next_update = now + std::chrono::milliseconds(200);
            if (validationUiDelayMs) {
                this->controlScreen.tabs->setActiveTab(validation_tab);
                pid_window->setVisible(validation_tab == 2);
                validation_tab = (validation_tab + 1) % this->controlScreen.tabs->tabCount();
                std::this_thread::sleep_for(std::chrono::milliseconds(validationUiDelayMs));
            }
            if (detectionEnabled) profile_status->setCaption(profiles.status());
            const auto timing = this->ppsSync.statusAtMonotonic(
                std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count());
            const auto timing_label = timing.time.utc_ns ?
                std::string(ebc::timing::to_string(timing.time.quality)) : "GNSS UTC unavailable | host receipt";
            this->controlScreen.connectionStatus->setCaption(
                (this->camera.is_running() ? "Camera " + this->cameraName : "Camera disconnected") +
                "  |  " + timing_label);
            if (controller) {
                const auto state = controller->latest();
                if (state.sample.monotonic_ns > 0) {
                    mode_control->setSelectedIndex(static_cast<int>(state.decision.mode));
                    const bool editable = controller->manual_edits_permitted();
                    for (std::size_t i = 0; i < bias_fields.size(); ++i)
                        bias_fields[i]->setEditable(editable && bias_editable[i]);
                    if (state.actual_on && !bias_panel->diffOn->focused())
                        bias_panel->diffOn->setValue(*state.actual_on);
                    if (state.actual_off && !bias_panel->diffOff->focused())
                        bias_panel->diffOff->setValue(*state.actual_off);
                    const auto error = controller->error();
                    if (!error.empty()) bias_state->setCaption(error);
                    else if (controller->eligible()) bias_state->setCaption(
                        state.decision.inhibited ? state.decision.inhibition_reason : "Control active");
                }
            }
            pid_window->refresh();
            const auto perf = live_processing.performance();
            {
                std::ostringstream stats;
                stats << std::fixed << std::setprecision(1) << perf.recorded_seconds << " s  |  "
                      << perf.output_bytes / 1e6 << " MB  |  " << perf.candidates << " candidates";
                capture_stats->setCaption(stats.str());
            }
            if (scientificOutput) {
                std::ostringstream capture;
                capture << (continuousHdf5 || perf.continuous_fallback ? "Continuous HDF5: " : "Triggered HDF5: ")
                        << scientificOutput->filename().string();
                capture_summary->setCaption(capture.str());
            }
            const bool show_details = this->controlScreen.tabs->activeTab() == 4 && now >= next_detail_update;
            update_performance_widgets(perf, performance_status, performance_rows, show_details);
            if (show_details) next_detail_update = now + (perf.preview_shed ?
                std::chrono::milliseconds(1000) : std::chrono::milliseconds(200));
        });

    CameraStopGuard camera_stop_guard{this->camera};
    GnssStopGuard gnss_stop_guard{this->gnss};
    this->gnss.start([this, &live_processing](const GNSSSnapshot &snapshot) {
        live_processing.submit_gnss(snapshot);
        this->auditGnss(snapshot);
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

        // to render the frames, we create a window using the Window class of the UI module
    Metavision::MTWindow window(
        "Metavision SDK Get Started", 
        camera.geometry().width(),
        camera.geometry().height(),
        Metavision::BaseWindow::RenderMode::BGR);

    // we set a callback on the frame generator so that it calls the window object to display the generated frames
    frame_gen.set_output_callback(
        [&window]
        (Metavision::timestamp, cv::Mat &frame)
    { 
        // The MTWindow owns its rendering thread. Event polling is left to the
        // NanoGUI main loop on the application thread.
        window.show_async(frame, false);
    });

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

    /* Set the camera name */
    this->cameraName = camera.get_camera_configuration().serial_number;
    this->controlScreen.capture->connectedCamera->setValue(this->cameraName);


    /* Set what happens when the transmissionButton is pushed */
    this->controlScreen.capture->transmissionButton->setCallback(
        [this, &live_processing]
        {
            // Transmission controls preview only. Recording remains active.
            if(true == isTransmissionEnabled.load())
            {
                if(false == this->stopTransmission()) 
                {
                    std::cerr << "Failed to stop transmission" << std::endl;
                }
                else
                {
                    std::cout << "Transmission stopped" << std::endl;
                }
                live_processing.reset_preview();
            }
            else
            {
                if(false == this->startTransmission())
                {
                    std::cerr << "Failed to start transmission" << std::endl;
                }
                else
                {
                    std::cout << "Transmission started" << std::endl;
                }
            }

            this->updateGUI();
        });

        /* Set what happens when the recording button is pushed */
    this->controlScreen.capture->recordingButton->setCallback(
        [this]
        {
            // Recording controls the RAW writer only. Preview remains active.
            if(true == isRecordingEnabled.load())
            {
                this->stopRecording();
            }
            else
            {
                this->startRecording();
            }

            this->updateGUI();
        });

    /* Diff On Callback*/
    this->controlScreen.cameraWindow->diffOn->setCallback(
        [this, biases, controller = live_bias.get()](int value)
        {
            const bool ret = biases && this->setBiasWithHistory(*biases, "bias_diff_on", value, controller);
            this->updateGUI();
            return ret;
        });

    /* Diff Off Callback*/
    this->controlScreen.cameraWindow->diffOff->setCallback(
        [this, biases, controller = live_bias.get()](int value)
        {
            const bool ret = biases && this->setBiasWithHistory(*biases, "bias_diff_off", value, controller);
            this->updateGUI();
            return ret;
        });

    /* bandwidth Callback*/
    this->controlScreen.cameraWindow->bandwidth->setCallback(
        [this, biases, controller = live_bias.get()](int value)
        {
            const bool ret = biases && this->setBiasWithHistory(*biases, "bias_fo", value, controller);
            this->updateGUI();
            return ret;
        });

    /* hdf Callback*/
    this->controlScreen.cameraWindow->hpf->setCallback(
        [this, biases, controller = live_bias.get()](int value)
        {    
            const bool ret = biases && this->setBiasWithHistory(*biases, "bias_hpf", value, controller);
            this->updateGUI();
            return ret;
        });

    /* refr Callback*/
    this->controlScreen.cameraWindow->refr->setCallback(
        [this, biases, controller = live_bias.get()](int value)
        {
            const bool ret = biases && this->setBiasWithHistory(*biases, "bias_refr", value, controller);
            this->updateGUI();
            return ret;
        });

    this->controlScreen.cameraWindow->tau->setValue(this->accumulationTimeUs);

    this->controlScreen.cameraWindow->tau->setCallback(
        [this, &live_processing](int value)
        {
            this->accumulationTimeUs = value;
            /* Set the tau value */
            live_processing.set_accumulation_time(this->accumulationTimeUs);
            this->updateGUI();
            return true;
        });

    if (rawRecordingRoot)
    {
        this->controlScreen.capture->saveLocation->setValue(rawRecordingRoot->string());
        if (!this->startRecording())
        {
            throw std::runtime_error("failed to start requested RAW recording");
        }
    }
    this->updateGUI();

    /* Start the GUI*/
    live_processing.start_performance([this] {
        std::lock_guard<std::mutex> guard(this->recordingAuditMutex);
        return LiveProcessing::RawStatus{this->rawWriter, this->rawWriterGeneration,
                                         this->rawRecordingFailed.load()};
    }, [this] { return this->ppsSync.latest().missedPulses; });
    if (live_bias) live_bias->start();
    this->controlScreen.start(autoExit);
    if (live_bias) {
        live_bias->stop();
        if (!live_bias->error().empty()) std::cerr << "Bias controller " << live_bias->error() << '\n';
    }

    this->exitFlag.store(true);
    epoch_input.reset();
    this->controlScreen.setRefreshCallback({});
    const bool streamWasRunning = this->camera.is_running();
    const auto quiesced = this->lifecycle.quiesce_for_shutdown();
    std::string captureFailure;
    {
        std::lock_guard<std::mutex> guard(this->cameraFaultMutex);
        captureFailure = this->cameraFault;
    }
    if (captureFailure.empty() && (!streamWasRunning || !quiesced.ok))
        captureFailure = "camera stream did not stop cleanly";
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
    if (settings.error.empty()) {
        try { save_settings(); }
        catch (const std::exception &error) {
            std::cerr << "Could not save settings " << error.what() << '\n';
        }
    }
    if (pid_log) pid_log->sync();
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
    if (this->isRecordingEnabled.load() || !this->camera.is_running()) return false;
    this->recordingFailure.clear();
    if(false == this->createRecordingDirectory())
    {
        std::cerr << "Failed to create recording directory" << std::endl;
        this->controlScreen.capture->setRecordingStatus(
            "NOT RECORDING: session allocation failed");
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
        this->controlScreen.capture->setRecordingStatus("INCOMPLETE: " + reason);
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
        this->controlScreen.capture->setRecordingStatus(
            "INCOMPLETE: " + this->currentSavePath);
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
    this->controlScreen.capture->setRecordingStatus(
        "RECORDING: " + this->currentSavePath);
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
        this->controlScreen.capture->setRecordingStatus(
            "STOP FAILED - WRITER MAY BE ACTIVE: " + this->currentSavePath);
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
        this->controlScreen.capture->setRecordingStatus(
            "INCOMPLETE: " + this->currentSavePath);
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
        this->controlScreen.capture->setRecordingStatus("VERIFYING RAW: " + this->currentSavePath);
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
        this->controlScreen.capture->setRecordingStatus(
            "INCOMPLETE: " + this->currentSavePath);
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
    this->controlScreen.capture->setRecordingStatus(
        std::string(result.first ? "COMPLETE: " : "INCOMPLETE: ") + result.second);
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

void EBCSyncCapture::updateGUI()
{
    if(true == this->isTransmissionEnabled.load())
    {
        this->controlScreen.capture->transmissionButton->setBackgroundColor(
            this->controlScreen.capture->RED);
        this->controlScreen.capture->transmissionButton->setCaption(
            "Stop Transmission");
    }
    else
    {
        this->controlScreen.capture->transmissionButton->setBackgroundColor(
            this->controlScreen.capture->GREEN);
        this->controlScreen.capture->transmissionButton->setCaption(
            "Start Transmission");
    }

    if(true == this->isRecordingEnabled.load())
    {
        this->controlScreen.capture->recordingButton->setBackgroundColor(
            this->controlScreen.capture->RED);
        this->controlScreen.capture->recordingButton->setCaption(
            "Stop Recording");
    }
    else
    {
        this->controlScreen.capture->recordingButton->setBackgroundColor(
            this->controlScreen.capture->GREEN);
        this->controlScreen.capture->recordingButton->setCaption(
            "Start Recording");
    }

    if (!this->camera.is_running()) {
        this->controlScreen.capture->connectedCamera->setValue("CAMERA STREAM STOPPED");
        return;
    }
    auto *biases = this->camera.get_device().get_facility<Metavision::I_LL_Biases>();
    if (biases != nullptr)
    {
        std::lock_guard<std::mutex> guard(this->cameraBiasMutex);
        const auto available = biases->get_all_biases();
        const auto update = [&](auto *field, const char *name) {
            const auto found = available.find(name);
            if (found != available.end()) field->setValue(found->second);
        };
        update(this->controlScreen.cameraWindow->diffOn, "bias_diff_on");
        update(this->controlScreen.cameraWindow->diffOff, "bias_diff_off");
        update(this->controlScreen.cameraWindow->bandwidth, "bias_fo");
        update(this->controlScreen.cameraWindow->hpf, "bias_hpf");
        update(this->controlScreen.cameraWindow->refr, "bias_refr");
    }
}

void EBCSyncCapture::updateTimingGUI()
{
    this->pollRecordingCompletion();
    if (this->rawCycle.count() && std::chrono::steady_clock::now() >= this->nextRawCycle) {
        if (this->isRecordingEnabled.load()) this->stopRecording("scheduled validation cycle");
        else if (!this->recordingCompletion.valid()) this->startRecording();
        this->nextRawCycle = std::chrono::steady_clock::now() + this->rawCycle;
        this->updateGUI();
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
            this->updateGUI();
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
            this->updateGUI();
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
            this->updateGUI();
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
    this->controlScreen.gnssWindow->TimeUTCBox->setValue(
        gps.timeValid ? formatUtc(gps.utcNanoseconds) : "UNAVAILABLE");
    if (gps.positionValid)
    {
        std::ostringstream location;
        location << std::fixed << std::setprecision(7) << gps.latitude << ' ' << gps.longitude;
        this->controlScreen.gnssWindow->LocationBox->setValue(location.str());
    }
    else
    {
        this->controlScreen.gnssWindow->LocationBox->setValue("NO FIX");
    }
    this->controlScreen.gnssWindow->altitudeMSLBox->setValue(
        gps.altitudeValid ? std::to_string(gps.altitudeMSL) : "UNAVAILABLE");

    const auto pps = this->ppsSync.statusAtMonotonic(
        std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count());
    this->controlScreen.gnssWindow->PPSJitter->setValue(
        pps.jitterUs ? std::to_string(*pps.jitterUs) : "UNAVAILABLE");
    if (pps.time.utc_ns)
    {
        this->controlScreen.gnssWindow->SystemUTCPPS->setValue(formatUtc(*pps.time.utc_ns) +
            " (" + std::string(ebc::timing::to_string(pps.time.quality)) + ")");
        const auto seconds = static_cast<time_t>(*pps.time.utc_ns / 1'000'000'000LL);
        std::tm local{};
        char date[64]{};
        localtime_r(&seconds, &local);
        std::strftime(date, sizeof(date), "%Y-%m-%d %H:%M:%S %Z", &local);
        this->controlScreen.gnssWindow->SystemLocalPPS->setValue(date);
    }
    else
    {
        const std::string status = std::string("UNAVAILABLE (") +
                                   std::string(ebc::timing::to_string(pps.time.quality)) + ')';
        this->controlScreen.gnssWindow->SystemUTCPPS->setValue(status);
        this->controlScreen.gnssWindow->SystemLocalPPS->setValue(status);
    }
}

bool EBCSyncCapture::createRecordingDirectory()
{
    this->currentRootSavePath = this->controlScreen.capture->saveLocation->value();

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
        metadata.camera_firmware = configuration.firmware_version;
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
        this->controlScreen.capture->setRecordingStatus(
            "SESSION ALLOCATED: " + this->currentSavePath);
        return true;
    }
    catch (const std::exception &error)
    {
        std::cerr << "Could not allocate observation session: " << error.what() << std::endl;
        this->recordingSession.reset();
        return false;
    }
}



int main(int argc, char **argv)
{
    try
    {
        auto options = parse_options(argc, argv);
        auto settings = ebc::profiles::ApplicationSettings::load();
        apply_recording_settings(options, settings);
        if (!options.performance_explicit && settings.overload_policy == "realtime")
            options.performance.policy = ebc::performance::OverloadPolicy::Realtime;
        EBCSyncCapture application;
        application.run(options.auto_exit, options.start_preview,
                        options.start_detection, options.scientific_hdf5,
                        options.continuous_hdf5,
                        options.raw_recording_root, options.raw_reserve_bytes, options.raw_cycle,
                        options.observing_metadata, options.detection_profile,
                        options.hdf5_compression.value_or(1), options.performance,
                        options.validation_stalls, options.bias_calibration, options.bias_mode, options.pid_log,
                        std::move(settings), options.validation_ui_delay_ms, options.pps_epoch_fifo);
        return EXIT_SUCCESS;
    }
    catch (const std::exception &error)
    {
        std::cerr << "EBCSyncCapture failed: " << error.what() << std::endl;
        return EXIT_FAILURE;
    }
}
