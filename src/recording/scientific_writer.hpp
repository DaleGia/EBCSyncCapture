#pragma once
#include "recording/profile_revision.hpp"
#include "performance/overload.hpp"
#include "detection/meteor_tracker.hpp"
#include "detection/lunar_flash.hpp"

#include "acquisition/event_block.hpp"
#include "recording/hdf5_stream.hpp"
#include "timing/clock_model.hpp"

#include <array>
#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <limits>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#include <fcntl.h>
#include <unistd.h>
#include <chrono>

namespace ebc::recording::scientific {

using ebc::acquisition::EventBlockRef;
using hdf5::File;
using hdf5::Group;
using hdf5::Table;
using hdf5::checked;

class CleanupReserve final {
public:
    CleanupReserve() = default;
    CleanupReserve(const CleanupReserve &) = delete;
    CleanupReserve &operator=(const CleanupReserve &) = delete;
    ~CleanupReserve() { release(); }

    void allocate(const std::filesystem::path &directory) {
        auto pattern = (directory / ".ebc-hdf5-reserve-XXXXXX").string();
        descriptor_ = ::mkostemp(pattern.data(), O_CLOEXEC);
        if (descriptor_ < 0) throw std::runtime_error("cannot allocate HDF5 cleanup reserve");
        if (::unlink(pattern.c_str()) != 0) {
            release();
            throw std::runtime_error("cannot unlink HDF5 cleanup reserve");
        }
        // An anonymous allocated extent remains available even when another
        // writer fills the filesystem. Releasing it lets HDF5 unwind cached
        // writes and close metadata after an ENOSPC error.
        const int error = ::posix_fallocate(descriptor_, 0, 2 * 1024 * 1024);
        if (error != 0) {
            release();
            throw std::runtime_error("cannot reserve HDF5 cleanup space: " + std::string(std::strerror(error)));
        }
    }

    void release() noexcept {
        if (descriptor_ < 0) return;
        ::close(descriptor_);
        descriptor_ = -1;
    }

private:
    int descriptor_{-1};
};

class Writer final {
public:
    Writer(const std::filesystem::path &final_path, std::uint16_t width,
           std::uint16_t height, int compression = 1,
           std::int64_t nominal_block_us = 10'000)
        : final_path_(final_path), partial_path_(final_path.string() + ".partial"),
          width_(width), height_(height), nominal_block_us_(nominal_block_us) {
        if (width_ == 0 || height_ == 0 || height_ > 32'768 || compression < -1 || compression > 9 ||
            nominal_block_us_ <= 0 || nominal_block_us_ > 65'536 ||
            std::filesystem::exists(final_path_) || std::filesystem::exists(partial_path_)) {
            throw std::invalid_argument("invalid or colliding scientific HDF5 output");
        }
        if (compression >= 0) {
            unsigned capabilities = 0;
            if (H5Zfilter_avail(H5Z_FILTER_DEFLATE) <= 0 ||
                H5Zget_filter_info(H5Z_FILTER_DEFLATE, &capabilities) < 0 ||
                !(capabilities & H5Z_FILTER_CONFIG_ENCODE_ENABLED))
                throw std::runtime_error("HDF5 deflate encoding unavailable; use --hdf5-compression none");
        }
        cleanup_reserve_.allocate(output_directory());
        file_ = std::make_unique<File>(partial_path_.c_str());
        create_group("events");
        create_group("timing");
        create_group("camera");
        create_group("camera/configuration");
        create_group("processing");
        create_group("processing/filter_configuration");
        create_group("detections");
        create_group("performance");
        create_group("observation");
        file_->attr("schema", "EBC-scientific-1");
        file_->attr("complete", "no");
        const auto codec = compression < 0 ? std::string("none") : "deflate:" + std::to_string(compression);
        file_->attr("/events", "lossless_codec", codec.c_str());
        file_->attr("/events", "data_columns", "x_u16 y_with_p_bit15_u16 dt_us_u16");
        file_->attr("/events", "block_columns",
                    "segment offset source_index count base_camera_us coverage_begin_us coverage_end_us");
        file_->attr("/events", "trigger_columns",
                    "segment_hint camera_us channel polarity receipt_monotonic_ns");
        file_->attr("/timing", "integer_units", "camera_us utc_ns monotonic_ns");
        file_->attr("/timing", "segment_columns",
                    "segment origin_camera_us session_start_us first_source_index last_source_index_exclusive");
        file_->attr("/timing", "pps_columns",
                    "segment camera_us utc_ns uncertainty_ns interval_us jitter_us quality_code");
        file_->attr("/timing", "system_columns",
                    "segment source_index count last_camera_us receipt_monotonic_ns receipt_utc_ns");
        file_->attr("/timing", "gnss_columns",
                    "receipt_monotonic_ns utc_ns uncertainty_ns mode latitude_nanodeg longitude_nanodeg altitude_mm");
        file_->attr("/camera", "geometry", (std::to_string(width_) + "x" +
                                               std::to_string(height_))
                                                  .c_str());
        file_->attr("/camera", "bias_history_columns",
                    "session_us bias_code requested_value readback_value mode_code flags");
        file_->attr("/processing", "statistics_columns",
                    "session_us incoming_events processed_events written_events detection_lag_us recording_lag_us queue_bytes flags");
        file_->attr("/detections", "candidate_columns",
                    "segment camera_us x y supported_events unique_pixels window_us profile_revision");
        file_->attr("/detections", "event_range_columns",
                    "segment begin_camera_us end_camera_us first_source_index last_source_index_exclusive");
        file_->attr("/detections", "window_columns",
                    "segment requested_begin_camera_us requested_end_camera_us_exclusive available_end_camera_us_exclusive first_source_index last_source_index_exclusive integrity_flags termination_code candidate_count");

        data_ = std::make_unique<Table<std::uint16_t, 3>>(
            *file_, "events/data", H5T_NATIVE_USHORT, event_chunk_rows, compression);
        blocks_ = std::make_unique<Table<std::int64_t, 7>>(
            *file_, "events/blocks", H5T_NATIVE_LLONG, index_chunk_rows);
        external_triggers_ = std::make_unique<Table<std::int64_t, 5>>(
            *file_, "events/external_triggers", H5T_NATIVE_LLONG, 256);
        segments_ = std::make_unique<Table<std::int64_t, 5>>(
            *file_, "timing/segments", H5T_NATIVE_LLONG, 64);
        pps_ = std::make_unique<Table<std::int64_t, 7>>(
            *file_, "timing/pps", H5T_NATIVE_LLONG, 256);
        system_ = std::make_unique<Table<std::int64_t, 6>>(
            *file_, "timing/system", H5T_NATIVE_LLONG, 256);
        host_steps_ = std::make_unique<Table<std::int64_t, 4>>(
            *file_, "timing/host_clock_steps", H5T_NATIVE_LLONG, 64);
        file_->attr("/timing/host_clock_steps", "columns",
                    "segment first_source_index monotonic_delta_ns system_utc_delta_ns");
        gnss_ = std::make_unique<Table<std::int64_t, 7>>(
            *file_, "timing/gnss", H5T_NATIVE_LLONG, 256);
        biases_ = std::make_unique<Table<std::int64_t, 6>>(
            *file_, "camera/bias_history", H5T_NATIVE_LLONG, 256);
        camera_configurations_ = std::make_unique<Table<std::int64_t, 2>>(
            *file_, "camera/configuration/history", H5T_NATIVE_LLONG, 64);
        statistics_ = std::make_unique<Table<std::int64_t, 8>>(
            *file_, "processing/statistics", H5T_NATIVE_LLONG, 256);
        filter_configurations_ = std::make_unique<Table<std::int64_t, 2>>(
            *file_, "processing/filter_configuration/history", H5T_NATIVE_LLONG, 64);
        profile_boundaries_ = std::make_unique<Table<std::int64_t, 4>>(
            *file_, "processing/filter_configuration/boundaries", H5T_NATIVE_LLONG, 64);
        file_->attr("/processing/filter_configuration", "boundary_columns",
                    "segment camera_us first_source_index revision");
        candidates_ = std::make_unique<Table<std::int64_t, 8>>(
            *file_, "detections/candidates", H5T_NATIVE_LLONG, 256);
        detection_gaps_ = std::make_unique<Table<std::int64_t, 6>>(
            *file_, "performance/detection_gaps", H5T_NATIVE_LLONG, 256);
        overload_changes_ = std::make_unique<Table<std::int64_t, 7>>(
            *file_, "performance/overload_changes", H5T_NATIVE_LLONG, 256);
        file_->attr("/performance", "detection_gap_columns",
            "segment begin_camera_us end_camera_us_exclusive first_source end_source_exclusive bins");
        file_->attr("/performance", "overload_change_columns",
            "segment camera_us source_index receipt_monotonic_ns policy action cause");
        lunar_flashes_ = std::make_unique<Table<std::int64_t, 16>>(
            *file_, "detections/lunar_flashes", H5T_NATIVE_LLONG, 256);
        lunar_fits_ = std::make_unique<Table<double, 3>>(
            *file_, "detections/lunar_fits", H5T_NATIVE_DOUBLE, 256);
        lunar_trials_ = std::make_unique<Table<std::int64_t, 3>>(
            *file_, "detections/lunar_trials", H5T_NATIVE_LLONG, 256);
        file_->attr("/detections", "lunar_flash_columns",
            "seed_id segment trigger_us trigger_available_us confirmation_us confirmation_available_us "
            "onset_us last_camera_us first_source on_events off_events unique_pixels unique_on_pixels "
            "selected_window_us profile_revision flags");
        file_->attr("/detections", "lunar_fit_columns", "centroid_x centroid_y score");
        file_->attr("/detections", "lunar_trial_columns", "seed_id window_us on_events");
        meteor_tracks_ = std::make_unique<Table<std::int64_t, 8>>(
            *file_, "detections/meteor_tracks", H5T_NATIVE_LLONG, 256);
        meteor_fits_ = std::make_unique<Table<double, 7>>(
            *file_, "detections/meteor_fits", H5T_NATIVE_DOUBLE, 256);
        file_->attr("/detections", "meteor_track_columns",
                    "track_id segment first_camera_us last_camera_us observations profile_revision termination_code window_contributor");
        file_->attr("/detections", "meteor_fit_columns",
                    "x_at_last_px y_at_last_px vx_px_per_s vy_px_per_s speed_px_per_s rms_px score");
        ranges_ = std::make_unique<Table<std::int64_t, 5>>(
            *file_, "detections/event_ranges", H5T_NATIVE_LLONG, 256);
        windows_ = std::make_unique<Table<std::int64_t, 9>>(
            *file_, "detections/windows", H5T_NATIVE_LLONG, 256);
        window_candidates_ = std::make_unique<Table<std::int64_t, 2>>(
            *file_, "detections/window_candidates", H5T_NATIVE_LLONG, 256);
        missing_coverage_ = std::make_unique<Table<std::int64_t, 5>>(
            *file_, "detections/missing_coverage", H5T_NATIVE_LLONG, 256);
        file_->attr("/detections", "window_candidate_columns", "window_row candidate_id");
        file_->attr("/detections", "missing_coverage_columns",
                    "window_row begin_camera_us end_camera_us_exclusive first_missing_source end_missing_source_exclusive");
        // Configuration strings remain attributes so an empty valid file still
        // exposes every required group without inventing numeric rows.
        file_->attr("/camera/configuration", "current_json", "{}");
        file_->attr("/processing/filter_configuration", "current_json", "{}");
        file_->attr("/observation", "metadata_json", "{}");
    }

    ~Writer() { cleanup_reserve_.release(); }
    Writer(const Writer &) = delete;
    Writer &operator=(const Writer &) = delete;

    void add_segment(std::uint64_t segment, std::int64_t origin_camera_us,
                     std::int64_t session_start_us, std::uint64_t first_source_index,
                     std::uint64_t last_source_index_exclusive) {
        add_segment_state(segment, origin_camera_us, session_start_us,
                          first_source_index, last_source_index_exclusive, true);
    }

    // Live writers do not know the final observation-wide source index when a
    // segment begins. The segment row is published only at finalize, after the
    // caller closes the segment with its actual exclusive endpoint.
    void begin_segment(std::uint64_t segment, std::int64_t origin_camera_us,
                       std::int64_t session_start_us,
                       std::uint64_t first_source_index) {
        add_segment_state(segment, origin_camera_us, session_start_us,
                          first_source_index,
                          std::numeric_limits<std::uint64_t>::max(), false);
    }

    void end_segment(std::uint64_t segment,
                     std::uint64_t last_source_index_exclusive) {
        ensure_open();
        auto *state = find_segment(segment);
        if (!state || state->closed ||
            last_source_index_exclusive < state->first_source ||
            last_source_index_exclusive < state->maximum_written_source_exclusive ||
            last_source_index_exclusive >
                static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            throw std::invalid_argument("invalid live timing-segment endpoint");
        }
        state->last_source_exclusive = last_source_index_exclusive;
        state->closed = true;
    }

    // Used by the asynchronous continuous recorder. No event references
    // are retained. Index and timing rows keep their original boundaries.
    void begin_event_batch() {
        batch_events_.reserve(event_chunk_rows);
        batch_blocks_.reserve(index_chunk_rows);
        batch_system_.reserve(maximum_batch_receipts);
        batching_ = true;
    }

    void end_event_batch() {
        flush_event_batch();
        batching_ = false;
    }

    void append(const EventBlockRef &block) {
        if (!block) {
            throw std::invalid_argument("cannot append a null event block");
        }
        append_slice(block, 0, block->events().size(),
                     block->metadata().software_coverage_begin_us,
                     block->metadata().software_coverage_end_us);
    }

    void append_slice(const EventBlockRef &block, std::size_t begin_offset,
                      std::size_t end_offset, std::int64_t coverage_begin_us,
                      std::int64_t coverage_end_us) {
        ensure_open();
        if (!block || block->metadata().sensor_width != width_ ||
            block->metadata().sensor_height != height_ || begin_offset >= end_offset ||
            end_offset > block->events().size() || coverage_begin_us < 0 ||
            coverage_end_us < coverage_begin_us ||
            coverage_begin_us < block->metadata().software_coverage_begin_us ||
            coverage_end_us > block->metadata().software_coverage_end_us ||
            (block && begin_offset < block->events().size() &&
             (block->events()[begin_offset].camera_us < coverage_begin_us ||
              block->events()[end_offset - 1].camera_us > coverage_end_us))) {
            throw std::invalid_argument("event block does not match HDF5 geometry");
        }
        auto *segment = find_segment(block->metadata().segment);
        const auto first_source_index =
            block->metadata().first_event_index + begin_offset;
        const auto last_source_index_exclusive =
            block->metadata().first_event_index + end_offset;
        const auto &events = block->events();
        if (!segment || first_source_index < segment->first_source ||
            last_source_index_exclusive > segment->last_source_exclusive ||
            (have_source_events_ &&
             first_source_index < last_source_exclusive_) ||
            events[begin_offset].camera_us < segment->origin_camera_us ||
            (segment->last_camera_us >= 0 &&
             events[begin_offset].camera_us < segment->last_camera_us)) {
            throw std::invalid_argument("event block is outside its timing segment");
        }
        // Cap unpolled writes as well as the time between checks. Each packed
        // row is six bytes; allow space for compression overhead and indexing.
        require_write_space((end_offset - begin_offset) * 8 + 128);
        std::size_t begin = begin_offset;
        while (begin < end_offset) {
            const auto base = events[begin].camera_us;
            std::size_t end = begin + 1;
            while (end < end_offset && events[end].camera_us - base < nominal_block_us_ &&
                   events[end].camera_us - base <= 65'535) {
                ++end;
            }
            const bool stage = batching_ && end - begin <= event_chunk_rows;
            if (batching_ && (!stage || end - begin > event_chunk_rows - batch_events_.size() ||
                              batch_blocks_.size() == index_chunk_rows)) {
                flush_event_batch();
            }
            auto &packed = stage ? batch_events_ : packed_;
            if (!stage) {
                packed.clear();
                packed.reserve(end - begin);
            }
            for (std::size_t index = begin; index < end; ++index) {
                const auto &event = events[index];
                packed.push_back({event.x,
                                   static_cast<std::uint16_t>(event.y |
                                                              (event.polarity << 15)),
                                   static_cast<std::uint16_t>(event.camera_us - base)});
            }
            const Table<std::int64_t, 7>::Row row{
                to_i64(block->metadata().segment), to_i64(event_offset_),
                to_i64(block->metadata().first_event_index + begin),
                to_i64(end - begin), base, coverage_begin_us, coverage_end_us};
            if (stage) {
                batch_blocks_.push_back(row);
            } else {
                data_->append(packed.data(), packed.size());
                blocks_->add(row);
            }
            event_offset_ += end - begin;
            begin = end;
        }
        segment->last_camera_us = events[end_offset - 1].camera_us;
        segment->maximum_written_source_exclusive = std::max(
            segment->maximum_written_source_exclusive,
            last_source_index_exclusive);
        last_source_exclusive_ = last_source_index_exclusive;
        have_source_events_ = true;
    }

    void add_pps(std::uint64_t segment, std::int64_t camera_us, std::int64_t utc_ns,
                 std::int64_t uncertainty_ns, std::int64_t interval_us,
                 std::int64_t jitter_us, std::int64_t quality_code) {
        ensure_open();
        auto *state = find_segment(segment);
        if (camera_us < 0 || utc_ns < 0 || uncertainty_ns < 0 || interval_us < 0 ||
            quality_code <= 0 || !state ||
            camera_us < state->origin_camera_us ||
            (state->last_pps_camera_us >= 0 &&
             (camera_us <= state->last_pps_camera_us || utc_ns <= state->last_pps_utc_ns))) {
            throw std::invalid_argument("invalid associated PPS anchor");
        }
        pps_->add({to_i64(segment), camera_us, utc_ns, uncertainty_ns, interval_us,
                   jitter_us, quality_code});
        state->last_pps_camera_us = camera_us;
        state->last_pps_utc_ns = utc_ns;
    }

    void add_external_trigger(std::int64_t segment_hint, std::int64_t camera_us,
                              std::int64_t channel, std::int64_t polarity,
                              std::int64_t receipt_monotonic_ns) {
        ensure_open();
        if (segment_hint < -1 || camera_us < 0 || channel < 0 || channel > 32767 ||
            (polarity != 0 && polarity != 1) || receipt_monotonic_ns < -1)
            throw std::invalid_argument("invalid external trigger event");
        require_write_space(64);
        external_triggers_->add({segment_hint, camera_us, channel, polarity, receipt_monotonic_ns});
    }

    void add_system_receipt(std::uint64_t segment, std::uint64_t source_index,
                            std::uint64_t count, std::int64_t last_camera_us,
                            std::int64_t receipt_monotonic_ns,
                            std::int64_t receipt_utc_ns) {
        ensure_open();
        if (count == 0 || last_camera_us < 0 || receipt_monotonic_ns < 0 ||
            receipt_utc_ns < -1 || !find_segment(segment) ||
            (last_system_receipt_ && receipt_monotonic_ns < last_system_receipt_->first)) {
            throw std::invalid_argument("invalid system receipt");
        }
        if (receipt_utc_ns >= 0 && last_system_receipt_ && last_system_receipt_->second >= 0) {
            const auto monotonic_delta = receipt_monotonic_ns - last_system_receipt_->first;
            const auto utc_delta = receipt_utc_ns - last_system_receipt_->second;
            if (timing::host_receipt_step(monotonic_delta, utc_delta))
                host_steps_->add({to_i64(segment), to_i64(source_index), monotonic_delta, utc_delta});
        }
        const Table<std::int64_t, 6>::Row row{to_i64(segment), to_i64(source_index),
            to_i64(count), last_camera_us, receipt_monotonic_ns, receipt_utc_ns};
        if (batching_) {
            if (batch_system_.size() == maximum_batch_receipts) flush_event_batch();
            batch_system_.push_back(row);
        } else {
            system_->add(row);
        }
        last_system_receipt_ = std::make_pair(receipt_monotonic_ns, receipt_utc_ns);
    }

    void add_gnss(std::int64_t receipt_monotonic_ns, std::int64_t utc_ns,
                  std::int64_t uncertainty_ns, std::int64_t mode,
                  std::int64_t latitude_nanodeg, std::int64_t longitude_nanodeg,
                  std::int64_t altitude_mm) {
        ensure_open();
        if (receipt_monotonic_ns < 0 || utc_ns < -1 || uncertainty_ns < -1 || mode < 0) {
            throw std::invalid_argument("invalid GNSS sample");
        }
        gnss_->add({receipt_monotonic_ns, utc_ns, uncertainty_ns, mode,
                    latitude_nanodeg, longitude_nanodeg, altitude_mm});
    }

    void add_bias(std::int64_t session_us, std::int64_t bias_code,
                  std::int64_t requested_value, std::int64_t readback_value,
                  std::int64_t mode_code, std::int64_t flags) {
        ensure_open();
        if (session_us < 0 || bias_code < 0 || mode_code < 0 || flags < 0) {
            throw std::invalid_argument("invalid bias history row");
        }
        biases_->add({session_us, bias_code, requested_value, readback_value,
                      mode_code, flags});
    }

    void add_statistics(std::int64_t session_us, std::int64_t incoming_events,
                        std::int64_t processed_events, std::int64_t written_events,
                        std::int64_t detection_lag_us, std::int64_t recording_lag_us,
                        std::int64_t queue_bytes, std::int64_t flags) {
        ensure_open();
        if (session_us < 0 || incoming_events < 0 || processed_events < 0 ||
            written_events < 0 || detection_lag_us < -1 || recording_lag_us < -1 ||
            queue_bytes < 0 || flags < 0) {
            throw std::invalid_argument("invalid processing statistics row");
        }
        statistics_->add({session_us, incoming_events, processed_events, written_events,
                          detection_lag_us, recording_lag_us, queue_bytes, flags});
    }

    void add_candidate(std::uint64_t segment, std::int64_t camera_us,
                       std::uint16_t x, std::uint16_t y,
                       std::int64_t supported_events, std::int64_t unique_pixels,
                       std::int64_t window_us, std::int64_t profile_revision) {
        ensure_open();
        if (camera_us < 0 || x >= width_ || y >= height_ || supported_events < 0 ||
            unique_pixels < 0 || window_us <= 0 || profile_revision < 0 ||
            !find_segment(segment)) {
            throw std::invalid_argument("invalid detection candidate");
        }
        candidates_->add({to_i64(segment), camera_us, x, y, supported_events,
                          unique_pixels, window_us, profile_revision});
    }

    void add_detection_gap(const performance::DetectionGap &gap) {
        ensure_open();
        require_write_space(48);
        detection_gaps_->add({to_i64(gap.segment), gap.begin_us, gap.end_us,
            to_i64(gap.first_source), to_i64(gap.end_source), to_i64(gap.bins)});
    }

    void add_overload_change(const std::array<std::int64_t, 7> &change) {
        ensure_open();
        require_write_space(56);
        overload_changes_->add(change);
    }

    void add_lunar_flash(const detection::LunarFlash &flash) {
        ensure_open();
        if (!find_segment(flash.segment) || flash.id == 0 || flash.initial_trigger_us < 0 ||
            flash.trigger_available_us < flash.initial_trigger_us ||
            flash.confirmation_us < flash.initial_trigger_us ||
            flash.confirmation_available_us < flash.confirmation_us ||
            flash.integration_window_us <= 0 || flash.onset_us < 0 ||
            flash.trial_windows_us.size() != flash.on_counts_by_window.size() ||
            !std::isfinite(flash.centroid_x) || !std::isfinite(flash.centroid_y) ||
            !std::isfinite(flash.score))
            throw std::invalid_argument("invalid lunar flash audit");
        require_write_space(152 + flash.trial_windows_us.size() * 24);
        const auto flags = (flash.confirmed ? 1 : 0) | (flash.coverage_truncated ? 2 : 0);
        lunar_flashes_->add({to_i64(flash.id), to_i64(flash.segment), flash.initial_trigger_us,
            flash.trigger_available_us, flash.confirmation_us, flash.confirmation_available_us,
            flash.onset_us, flash.last_us, to_i64(flash.first_source_index), to_i64(flash.on_events),
            to_i64(flash.off_events), to_i64(flash.unique_pixels), to_i64(flash.unique_on_pixels),
            flash.integration_window_us, to_i64(flash.profile_revision), flags});
        lunar_fits_->add({flash.centroid_x, flash.centroid_y, flash.score});
        for (std::size_t i = 0; i < flash.trial_windows_us.size(); ++i)
            lunar_trials_->add({to_i64(flash.id), flash.trial_windows_us[i],
                                to_i64(flash.on_counts_by_window[i])});
    }

    void add_meteor_track(const detection::MeteorTrack &track) {
        ensure_open();
        const std::array<double, 7> fit{track.x, track.y, track.velocity_x_px_per_s,
            track.velocity_y_px_per_s, track.speed_px_per_s, track.rms_residual_px, track.score};
        if (!track.confirmed || !find_segment(track.segment) || track.first_camera_us < 0 ||
            track.last_camera_us < track.first_camera_us ||
            !std::all_of(fit.begin(), fit.end(), [](double value) { return std::isfinite(value); }))
            throw std::invalid_argument("invalid confirmed meteor fit");
        meteor_tracks_->add({to_i64(track.id), to_i64(track.segment), track.first_camera_us,
            track.last_camera_us, to_i64(track.observations), to_i64(track.profile_revision),
            static_cast<std::int64_t>(track.termination), to_i64(detection::meteor_window_contributor(track.id))});
        meteor_fits_->add(fit);
    }

    void add_event_range(std::uint64_t segment, std::int64_t begin_camera_us,
                         std::int64_t end_camera_us,
                         std::uint64_t first_source_index,
                         std::uint64_t last_source_index_exclusive) {
        ensure_open();
        if (begin_camera_us < 0 || end_camera_us < begin_camera_us ||
            last_source_index_exclusive < first_source_index ||
            !find_segment(segment)) {
            throw std::invalid_argument("invalid detection event range");
        }
        ranges_->add({to_i64(segment), begin_camera_us, end_camera_us,
                      to_i64(first_source_index), to_i64(last_source_index_exclusive)});
    }

    std::uint64_t add_trigger_window(std::uint64_t segment,
                            std::int64_t requested_begin_camera_us,
                            std::int64_t requested_end_camera_us_exclusive,
                            std::int64_t available_end_camera_us_exclusive,
                            std::int64_t first_source_index,
                            std::int64_t last_source_index_exclusive,
                            std::int64_t integrity_flags,
                            std::int64_t termination_code,
                            std::int64_t candidate_count) {
        ensure_open();
        if (requested_begin_camera_us < 0 ||
            requested_end_camera_us_exclusive <= requested_begin_camera_us ||
            available_end_camera_us_exclusive < requested_begin_camera_us ||
            available_end_camera_us_exclusive > requested_end_camera_us_exclusive ||
            first_source_index < -1 || last_source_index_exclusive < -1 ||
            ((first_source_index < 0) != (last_source_index_exclusive < 0)) ||
            (first_source_index >= 0 &&
             last_source_index_exclusive < first_source_index) ||
            integrity_flags < 0 || termination_code < 0 || candidate_count <= 0 ||
            !find_segment(segment)) {
            throw std::invalid_argument("invalid trigger window");
        }
        windows_->add({to_i64(segment), requested_begin_camera_us,
                       requested_end_camera_us_exclusive,
                       available_end_camera_us_exclusive, first_source_index,
                       last_source_index_exclusive, integrity_flags,
                       termination_code, candidate_count});
        return window_count_++;
    }

    void add_window_candidate(std::uint64_t window, std::uint64_t candidate) {
        window_candidates_->add({to_i64(window), to_i64(candidate)});
    }

    void add_missing_coverage(std::uint64_t window, std::int64_t begin, std::int64_t end,
                              std::int64_t first_missing, std::int64_t end_missing) {
        missing_coverage_->add({to_i64(window), begin, end, first_missing, end_missing});
    }

    void set_camera_configuration(const std::string &json) {
        set_json_attribute("/camera/configuration", "current_json", json);
    }

    void set_filter_configuration(const std::string &json) {
        set_json_attribute("/processing/filter_configuration", "current_json", json);
    }

    void set_observation_metadata(const std::string &json) {
        set_json_attribute("/observation", "metadata_json", json);
    }

    void add_camera_configuration(std::int64_t session_us, std::int64_t revision,
                                  const std::string &json) {
        add_configuration(*camera_configurations_, camera_configuration_revisions_,
                          "/camera/configuration", session_us, revision, json);
    }

    void add_filter_configuration(std::int64_t session_us, std::int64_t revision,
                                  const std::string &json) {
        add_configuration(*filter_configurations_, filter_configuration_revisions_,
                          "/processing/filter_configuration", session_us, revision,
                          json);
    }

    void add_profile_revision(const ProfileRevision &change) {
        const auto *segment = find_segment(change.segment);
        if (!segment || change.boundary_us < 0 || change.first_source < segment->first_source)
            throw std::invalid_argument("invalid profile boundary");
        const auto delta = std::max<std::int64_t>(0, change.boundary_us - segment->origin_camera_us);
        if (delta > std::numeric_limits<std::int64_t>::max() - segment->session_start_us)
            throw std::overflow_error("profile boundary session timestamp overflow");
        add_filter_configuration(segment->session_start_us + delta, to_i64(change.revision), change.json);
        set_filter_configuration(change.json);
        profile_boundaries_->add({to_i64(change.segment), change.boundary_us,
                                  to_i64(change.first_source), to_i64(change.revision)});
    }

    void append_empty_coverage(std::uint64_t segment, std::uint64_t source_index,
                               std::int64_t coverage_begin_us,
                               std::int64_t coverage_end_us) {
        ensure_open();
        if (coverage_begin_us < 0 || coverage_end_us < coverage_begin_us) {
            throw std::invalid_argument("invalid empty coverage block");
        }
        auto *state = find_segment(segment);
        if (!state || source_index < state->first_source ||
            source_index > state->last_source_exclusive) {
            throw std::invalid_argument("empty coverage is outside its timing segment");
        }
        blocks_->add({to_i64(segment), to_i64(event_offset_), to_i64(source_index), 0,
                      coverage_begin_us, coverage_begin_us, coverage_end_us});
        state->maximum_written_source_exclusive = std::max(
            state->maximum_written_source_exclusive, source_index);
    }

    // Best effort on an orderly failure. Keep the partial marker and give
    // HDF5 the reserved space to flush the failure metadata.
    using FailureRange = Table<std::int64_t, 6>::Row;
    void record_failure(const std::string &reason, const std::array<std::int64_t, 3> &counts,
                        const FailureRange *ranges, std::size_t range_count) {
        ensure_open();
        cleanup_reserve_.release();
        file_->attr("complete", "no");
        file_->attr("/performance", "writer_failure_reason", reason.c_str());
        file_->attr("/performance", "writer_tail_coverage", "unknown");
        file_->attr("/performance", "writer_failure_columns",
                    "rejected_commands rejected_payload_events unlisted_ranges");
        file_->attr("/performance", "writer_abandoned_columns",
                    "kind segment first_source last_source_exclusive first_camera_us last_camera_us_inclusive");
        file_->attr("/performance", "writer_abandoned_kinds",
                    "0 continuous_payload 1 trigger_window 2 timing_receipts");
        Table<std::int64_t, 3> summary(*file_, "performance/writer_failure", H5T_NATIVE_LLONG, 1);
        summary.add(counts);
        summary.close();
        Table<std::int64_t, 6> abandoned(*file_, "performance/writer_abandoned", H5T_NATIVE_LLONG, 64);
        abandoned.append(ranges, range_count);
        abandoned.close();
        checked(H5Fflush(file_->id, H5F_SCOPE_GLOBAL));
        sync_file(partial_path_);
        sync_directory(output_directory());
    }

    void finalize() {
        ensure_open();
        write_budget_ = 0;
        require_write_space(1);
        cleanup_reserve_.release();
        close_tables();
        file_->attr("complete", "yes");
        checked(H5Fflush(file_->id, H5F_SCOPE_GLOBAL));
        file_->close();
        file_.reset();
        sync_file(partial_path_);
        std::error_code error;
        std::filesystem::create_hard_link(partial_path_, final_path_, error);
        if (error) {
            throw std::runtime_error("failed to publish scientific HDF5: " + error.message());
        }
        sync_directory(output_directory());
        std::filesystem::remove(partial_path_, error);
        if (error) {
            throw std::runtime_error("published HDF5 retains partial link: " + error.message());
        }
        sync_directory(output_directory());
        finalized_ = true;
    }

private:
    static constexpr std::size_t event_chunk_rows = 32768;
    static constexpr std::size_t index_chunk_rows = 512;
    static constexpr std::size_t maximum_batch_receipts = 64;

    void flush_event_batch() {
        data_->append(batch_events_.data(), batch_events_.size());
        blocks_->append(batch_blocks_.data(), batch_blocks_.size());
        system_->append(batch_system_.data(), batch_system_.size());
        batch_events_.clear();
        batch_blocks_.clear();
        batch_system_.clear();
    }

    void require_write_space(std::size_t bytes) {
        const auto now = std::chrono::steady_clock::now();
        if (bytes > write_budget_ || now >= next_space_check_) {
            std::error_code error;
            const auto available = std::filesystem::space(output_directory(), error).available;
            constexpr std::uintmax_t margin = 512 * 1024;
            constexpr std::uintmax_t poll_budget = 1024 * 1024;
            if (error) throw std::runtime_error("scientific HDF5 free-space query failed: " + error.message());
            if (available < margin || available - margin < bytes)
                throw std::runtime_error("insufficient free space for scientific HDF5 write");
            write_budget_ = static_cast<std::size_t>(std::min(available - margin,
                std::max<std::uintmax_t>(poll_budget, bytes)));
            next_space_check_ = now + std::chrono::milliseconds(100);
        }
        write_budget_ -= bytes;
    }

    static std::int64_t to_i64(std::uint64_t value) {
        if (value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            throw std::overflow_error("HDF5 integer field overflow");
        }
        return static_cast<std::int64_t>(value);
    }

    static void sync_file(const std::filesystem::path &path) {
        const int descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (descriptor < 0) {
            throw std::runtime_error("cannot open HDF5 for sync: " +
                                     std::string(std::strerror(errno)));
        }
        const int result = ::fsync(descriptor);
        const int saved_errno = errno;
        ::close(descriptor);
        if (result != 0) {
            throw std::runtime_error("cannot sync HDF5: " +
                                     std::string(std::strerror(saved_errno)));
        }
    }

    static void sync_directory(const std::filesystem::path &path) {
        const int descriptor = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (descriptor < 0) {
            throw std::runtime_error("cannot open HDF5 directory for sync: " +
                                     std::string(std::strerror(errno)));
        }
        const int result = ::fsync(descriptor);
        const int saved_errno = errno;
        ::close(descriptor);
        if (result != 0) {
            throw std::runtime_error("cannot sync HDF5 directory: " +
                                     std::string(std::strerror(saved_errno)));
        }
    }

    std::filesystem::path output_directory() const {
        const auto parent = final_path_.parent_path();
        return parent.empty() ? std::filesystem::path(".") : parent;
    }

    void ensure_open() const {
        if (!file_ || finalized_) {
            throw std::logic_error("scientific HDF5 writer is closed");
        }
    }

    void create_group(const char *path) {
        Group group(*file_, path);
        group.close();
    }

    void set_json_attribute(const char *path, const char *key,
                            const std::string &json) {
        ensure_open();
        if (json.empty()) {
            throw std::invalid_argument("JSON metadata cannot be empty");
        }
        file_->attr(path, key, json.c_str());
    }

    void add_configuration(Table<std::int64_t, 2> &table,
                           std::vector<std::int64_t> &revisions,
                           const char *path, std::int64_t session_us,
                           std::int64_t revision, const std::string &json) {
        ensure_open();
        if (session_us < 0 || revision < 0 || json.empty() ||
            std::find(revisions.begin(), revisions.end(), revision) != revisions.end()) {
            throw std::invalid_argument("invalid or duplicate configuration revision");
        }
        const auto key = "revision_" + std::to_string(revision) + "_json";
        file_->attr(path, key.c_str(), json.c_str());
        table.add({session_us, revision});
        revisions.push_back(revision);
    }

    struct SegmentState {
        std::uint64_t id;
        std::int64_t origin_camera_us;
        std::int64_t session_start_us;
        std::uint64_t first_source;
        std::uint64_t last_source_exclusive;
        std::uint64_t maximum_written_source_exclusive;
        std::int64_t last_camera_us;
        std::int64_t last_pps_camera_us;
        std::int64_t last_pps_utc_ns;
        bool closed;
    };

    void add_segment_state(std::uint64_t segment, std::int64_t origin_camera_us,
                           std::int64_t session_start_us,
                           std::uint64_t first_source_index,
                           std::uint64_t last_source_index_exclusive,
                           bool closed) {
        ensure_open();
        if (origin_camera_us < 0 || session_start_us < 0 ||
            last_source_index_exclusive < first_source_index || find_segment(segment) ||
            segment > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) ||
            first_source_index >
                static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) ||
            (closed && last_source_index_exclusive >
                           static_cast<std::uint64_t>(
                               std::numeric_limits<std::int64_t>::max()))) {
            throw std::invalid_argument("invalid or duplicate timing segment");
        }
        segment_states_.push_back(
            {segment, origin_camera_us, session_start_us, first_source_index,
             last_source_index_exclusive, first_source_index, -1, -1, -1, closed});
    }

    SegmentState *find_segment(std::uint64_t id) {
        const auto found = std::find_if(segment_states_.begin(), segment_states_.end(),
                                        [id](const SegmentState &state) {
                                            return state.id == id;
                                        });
        return found == segment_states_.end() ? nullptr : &*found;
    }

    const SegmentState *find_segment(std::uint64_t id) const {
        const auto found = std::find_if(segment_states_.begin(), segment_states_.end(),
                                        [id](const SegmentState &state) {
                                            return state.id == id;
                                        });
        return found == segment_states_.end() ? nullptr : &*found;
    }

    void close_tables() {
        external_triggers_->close();
        meteor_fits_->close();
        lunar_flashes_->close();
        lunar_fits_->close();
        lunar_trials_->close();
        detection_gaps_->close();
        overload_changes_->close();
        meteor_tracks_->close();
        profile_boundaries_->close();
        missing_coverage_->close();
        window_candidates_->close();
        windows_->close();
        ranges_->close();
        candidates_->close();
        filter_configurations_->close();
        statistics_->close();
        camera_configurations_->close();
        biases_->close();
        gnss_->close();
        system_->close();
        host_steps_->close();
        pps_->close();
        for (const auto &segment : segment_states_) {
            if (!segment.closed) {
                throw std::logic_error("cannot finalize HDF5 with an open timing segment");
            }
            segments_->add({to_i64(segment.id), segment.origin_camera_us,
                            segment.session_start_us, to_i64(segment.first_source),
                            to_i64(segment.last_source_exclusive)});
        }
        segments_->close();
        blocks_->close();
        data_->close();
    }

    std::filesystem::path final_path_;
    std::filesystem::path partial_path_;
    std::uint16_t width_{0};
    std::uint16_t height_{0};
    std::int64_t nominal_block_us_{0};
    std::unique_ptr<File> file_;
    std::unique_ptr<Table<std::uint16_t, 3>> data_;
    std::unique_ptr<Table<std::int64_t, 7>> blocks_;
    std::unique_ptr<Table<std::int64_t, 5>> external_triggers_;
    std::unique_ptr<Table<std::int64_t, 5>> segments_;
    std::unique_ptr<Table<std::int64_t, 7>> pps_;
    std::unique_ptr<Table<std::int64_t, 6>> system_;
    std::unique_ptr<Table<std::int64_t, 4>> host_steps_;
    std::optional<std::pair<std::int64_t, std::int64_t>> last_system_receipt_;
    std::unique_ptr<Table<std::int64_t, 7>> gnss_;
    std::unique_ptr<Table<std::int64_t, 6>> biases_;
    std::unique_ptr<Table<std::int64_t, 2>> camera_configurations_;
    std::unique_ptr<Table<std::int64_t, 8>> statistics_;
    std::unique_ptr<Table<std::int64_t, 2>> filter_configurations_;
    std::unique_ptr<Table<std::int64_t, 4>> profile_boundaries_;
    std::unique_ptr<Table<std::int64_t, 8>> candidates_;
    std::unique_ptr<Table<std::int64_t, 6>> detection_gaps_;
    std::unique_ptr<Table<std::int64_t, 7>> overload_changes_;
    std::unique_ptr<Table<std::int64_t, 16>> lunar_flashes_;
    std::unique_ptr<Table<double, 3>> lunar_fits_;
    std::unique_ptr<Table<std::int64_t, 3>> lunar_trials_;
    std::unique_ptr<Table<std::int64_t, 8>> meteor_tracks_;
    std::unique_ptr<Table<double, 7>> meteor_fits_;
    std::unique_ptr<Table<std::int64_t, 5>> ranges_;
    std::unique_ptr<Table<std::int64_t, 9>> windows_;
    std::unique_ptr<Table<std::int64_t, 2>> window_candidates_;
    std::unique_ptr<Table<std::int64_t, 5>> missing_coverage_;
    std::uint64_t window_count_{0};
    std::vector<Table<std::uint16_t, 3>::Row> packed_;
    std::vector<Table<std::uint16_t, 3>::Row> batch_events_;
    std::vector<Table<std::int64_t, 7>::Row> batch_blocks_;
    std::vector<Table<std::int64_t, 6>::Row> batch_system_;
    bool batching_{false};
    std::vector<SegmentState> segment_states_;
    std::vector<std::int64_t> camera_configuration_revisions_;
    std::vector<std::int64_t> filter_configuration_revisions_;
    std::uint64_t event_offset_{0};
    std::uint64_t last_source_exclusive_{0};
    bool have_source_events_{false};
    bool finalized_{false};
    std::size_t write_budget_{0};
    std::chrono::steady_clock::time_point next_space_check_{};
    // Destroy first if setup throws before the Writer destructor can run.
    CleanupReserve cleanup_reserve_;
};

} // namespace ebc::recording::scientific
