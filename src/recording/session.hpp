#pragma once
#include "recording/profile_revision.hpp"

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <map>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

#include <fcntl.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE (1 << 0)
#endif

namespace ebc::recording {

struct ObservationMetadata {
    std::string camera_serial;
    std::string camera_firmware;
    std::string event_encoding;
    std::uint16_t sensor_width{0};
    std::uint16_t sensor_height{0};
    std::string software_version;
    std::string git_commit;
    std::string target;
    std::string telescope;
    std::string filter;
    std::string detection_configuration_json;
    std::string pid_diagnostic_log;
    std::uint16_t roi_x{0};
    std::uint16_t roi_y{0};
    std::uint16_t roi_width{0};
    std::uint16_t roi_height{0};
    std::string roi_configuration_json{"{\"status\":\"unavailable\"}"};
    std::map<std::string, int> initial_biases;
    std::map<std::string, bool> trigger_inputs;
    std::string timing_quality{"NO_SIGNAL"};
    std::int64_t timing_uncertainty_ns{-1};
    bool gnss_time_valid{false};
    bool gnss_position_valid{false};
    bool gnss_altitude_valid{false};
    double latitude_deg{0};
    double longitude_deg{0};
    double altitude_msl_m{0};
};

class ObservationSession final {
public:
    ObservationSession(const std::filesystem::path &root, std::int64_t start_utc_ns,
                       ObservationMetadata metadata, std::uintmax_t minimum_free_bytes = 0)
        : root_(root), start_utc_ns_(start_utc_ns), metadata_(std::move(metadata)) {
        if (root_.empty() || start_utc_ns_ < 0) {
            throw std::invalid_argument("invalid observation session request");
        }
        std::error_code error;
        if (!std::filesystem::is_directory(root_, error) || error) {
            throw std::runtime_error("recording root is not an accessible directory");
        }
        const auto space = std::filesystem::space(root_, error);
        if (error) {
            throw std::runtime_error("cannot query recording filesystem: " + error.message());
        }
        if (space.available < minimum_free_bytes) {
            throw std::runtime_error("insufficient free space for recording admission");
        }

        allocate_unique_directory();
        try {
            create_logs();
            write_initial_bias_history();
            if (!metadata_.detection_configuration_json.empty()) {
                const auto config_path = partial_path_ / "detection_configuration.json";
                std::ofstream config(config_path);
                config.exceptions(std::ios::failbit | std::ios::badbit);
                config << metadata_.detection_configuration_json << '\n';
                config.close();
                sync_file(config_path);
                append_log("detection_configuration", ",,,,detection_configuration.json");
            }
            write_status("active", -1, {});
        } catch (...) {
            try {
                write_status("failed", -1, "session initialisation failed");
            } catch (...) {
            }
            throw;
        }
    }

    ~ObservationSession() {
        if (active_) {
            try {
                write_status("interrupted", -1, "session destroyed before finalisation");
            } catch (...) {
            }
        }
    }

    ObservationSession(const ObservationSession &) = delete;
    ObservationSession &operator=(const ObservationSession &) = delete;
    ObservationSession(ObservationSession &&) = delete;
    ObservationSession &operator=(ObservationSession &&) = delete;

    const std::string &name() const noexcept { return name_; }
    bool active() const noexcept { return active_; }
    const std::filesystem::path &working_directory() const noexcept { return partial_path_; }
    const std::filesystem::path &final_directory() const noexcept { return final_path_; }
    std::filesystem::path raw_path() const { return partial_path_ / (name_ + ".raw"); }
    std::filesystem::path hdf5_path() const { return partial_path_ / (name_ + ".h5"); }

    std::filesystem::path log_path(const std::string &name) const {
        if (name.empty() || name.find('/') != std::string::npos ||
            name.find("..") != std::string::npos) {
            throw std::invalid_argument("invalid log name");
        }
        return partial_path_ / (name + ".csv");
    }

    void require_free_space(std::uintmax_t required_bytes) const {
        std::error_code error;
        const auto space = std::filesystem::space(partial_path_, error);
        if (error || space.available < required_bytes) {
            throw std::runtime_error(error ? "disk-space query failed: " + error.message()
                                           : "recording filesystem free-space threshold reached");
        }
    }

    void append_bias_change(std::int64_t camera_us,
                            std::int64_t receipt_monotonic_ns,
                            const std::string &name, int requested, int readback,
                            const std::string &mode, const std::string &reason) {
        if (!active_ || name.empty() || camera_us < -1 || receipt_monotonic_ns < -1) {
            throw std::invalid_argument("invalid bias history row");
        }
        std::ostringstream row;
        row << camera_us << ',' << receipt_monotonic_ns << ',' << csv_field(name) << ','
            << requested << ',' << readback << ',' << csv_field(mode) << ','
            << csv_field(reason);
        append_log("bias_history", row.str());
    }

    void append_timing_segment(std::uint64_t segment,
                               std::int64_t origin_camera_us,
                               std::int64_t session_start_us,
                               std::uint64_t start_source_index,
                               std::uint64_t end_source_index) {
        if (!active_ || origin_camera_us < 0 || session_start_us < 0 ||
            end_source_index < start_source_index) {
            throw std::invalid_argument("invalid timing segment row");
        }
        std::ostringstream row;
        row << segment << ',' << origin_camera_us << ',' << session_start_us << ','
            << start_source_index << ',' << end_source_index;
        append_log("timing_segments", row.str());
    }

    void append_system_clock(std::uint64_t segment, std::uint64_t source_index,
                             std::int64_t camera_us,
                             std::int64_t receipt_monotonic_ns,
                             std::int64_t receipt_utc_ns,
                             bool host_step_detected) {
        if (!active_ || camera_us < 0 || receipt_monotonic_ns < 0 ||
            receipt_utc_ns < 0) {
            throw std::invalid_argument("invalid system clock row");
        }
        std::ostringstream row;
        row << segment << ',' << source_index << ',' << camera_us << ','
            << receipt_monotonic_ns << ',' << receipt_utc_ns << ','
            << (host_step_detected ? 1 : 0);
        append_log("system_clock", row.str());
    }

    void append_gnss(std::int64_t receipt_monotonic_ns,
                     std::optional<std::int64_t> utc_ns,
                     std::optional<std::int64_t> uncertainty_ns, int mode,
                     std::optional<double> latitude_deg,
                     std::optional<double> longitude_deg,
                     std::optional<double> altitude_msl_m, bool time_valid,
                     bool position_valid) {
        if (!active_ || receipt_monotonic_ns < 0 || mode < 0 ||
            (time_valid && !utc_ns) || (position_valid &&
             (!latitude_deg || !longitude_deg))) {
            throw std::invalid_argument("invalid GNSS row");
        }
        std::ostringstream row;
        row << receipt_monotonic_ns << ',';
        append_optional(row, utc_ns);
        row << ',';
        append_optional(row, uncertainty_ns);
        row << ',' << mode << ',';
        row << std::setprecision(std::numeric_limits<double>::max_digits10);
        append_optional(row, latitude_deg);
        row << ',';
        append_optional(row, longitude_deg);
        row << ',';
        append_optional(row, altitude_msl_m);
        row << ',' << (time_valid ? 1 : 0) << ',' << (position_valid ? 1 : 0);
        append_log("gnss", row.str());
    }

    void append_pps(std::uint64_t segment, std::int64_t camera_us,
                    std::int64_t receipt_monotonic_ns,
                    std::optional<std::int64_t> utc_ns,
                    std::optional<std::int64_t> uncertainty_ns,
                    std::optional<std::int64_t> interval_us,
                    std::optional<std::int64_t> jitter_us,
                    const std::string &quality,
                    const std::string &association_status) {
        if (!active_ || camera_us < 0 || receipt_monotonic_ns < 0 ||
            quality.empty() || association_status.empty()) {
            throw std::invalid_argument("invalid PPS row");
        }
        std::ostringstream row;
        row << segment << ',' << camera_us << ',' << receipt_monotonic_ns << ',';
        append_optional(row, utc_ns);
        row << ',';
        append_optional(row, uncertainty_ns);
        row << ',';
        append_optional(row, interval_us);
        row << ',';
        append_optional(row, jitter_us);
        row << ',' << csv_field(quality) << ',' << csv_field(association_status);
        append_log("pps", row.str());
    }

    void mark_failed(const std::string &reason, std::int64_t end_utc_ns = -1) {
        if (!active_) {
            throw std::logic_error("observation session is not active");
        }
        write_status("failed", end_utc_ns, reason);
        active_ = false;
    }

    void append_detection_revision(const ProfileRevision &change) {
        if (!active_) throw std::logic_error("inactive detection configuration session");
        const auto filename = "detection_revision_" + std::to_string(change.revision) + ".json";
        const auto path = partial_path_ / filename;
        std::ofstream output(path, std::ios::binary);
        output.exceptions(std::ios::failbit | std::ios::badbit);
        output << change.json << '\n';
        output.close();
        sync_file(path);
        std::ostringstream row;
        row << change.segment << ',' << change.boundary_us << ',' << change.first_source
            << ',' << change.revision << ',' << filename;
        append_log("detection_configuration", row.str());
    }

    void append_raw_diagnostics(std::int64_t receipt_ns, std::uint64_t segment,
                                std::int64_t camera_us, std::optional<double> incoming_rate,
                                double audit_queue_fill) {
        if (!active_) throw std::logic_error("inactive diagnostic session");
        std::ostringstream row;
        row << receipt_ns << ',' << segment << ',' << camera_us << ',';
        append_optional(row, incoming_rate);
        // Processing/written rates and latencies are unavailable at this RAW
        // audit stage. Empty fields are unknown, not measured zeros.
        row << ",,,,," << audit_queue_fill << ",0,,0,pending_raw_replay";
        append_log("diagnostics", row.str());
    }

    std::filesystem::path block_receipts_path() const {
        return partial_path_ / "block_receipts.bin";
    }

    void seal_block_receipts() const { sync_file(block_receipts_path()); }

    void write_raw_verification(std::uint64_t events, std::uint64_t hash,
                                std::uint64_t first_source, std::int64_t first_camera,
                                std::int64_t last_camera, std::uint64_t payload_bytes,
                                std::uint64_t file_hash, std::int64_t timestamp_offset_us) {
        if (!active_) throw std::logic_error("session is inactive");
        sync_file(raw_path());
        const auto path = partial_path_ / "raw_verification.json";
        std::ofstream output(path);
        output.exceptions(std::ios::failbit | std::ios::badbit);
        output << "{\"schema\":\"EBC-raw-verification-1\",\"verified\":true,"
                  "\"timestamp_shift\":\"preserve\",\"events\":" << events
               << ",\"first_source_index\":" << first_source
               << ",\"first_camera_us\":" << first_camera
               << ",\"last_camera_us\":" << last_camera
               << ",\"payload_bytes\":" << payload_bytes
               << ",\"file_to_camera_offset_us\":" << timestamp_offset_us
               << ",\"file_tuple_fingerprint_fnv64\":\"" << file_hash << "\""
               << ",\"tuple_fingerprint_fnv64\":\"" << hash << "\"}\n";
        output.close();
        sync_file(path);
    }

    void finalize(std::int64_t end_utc_ns, const std::string &reason = {}) {
        if (!active_ || end_utc_ns < start_utc_ns_) {
            throw std::logic_error("invalid observation finalisation");
        }
        write_status("finalizing", end_utc_ns, reason);
        // Commit the complete manifest while the directory is still visibly
        // partial. The no-replace rename is then the single publication point,
        // so a final directory can never appear with a finalizing manifest.
        write_status("complete", end_utc_ns, reason);
        atomic_rename_no_replace(partial_path_, final_path_);
        partial_path_ = final_path_;
        sync_directory(root_);
        active_ = false;
    }

private:
    template <typename Value>
    static void append_optional(std::ostream &output,
                                const std::optional<Value> &value) {
        if (value) {
            output << *value;
        }
    }

    static std::string csv_field(const std::string &value) {
        if (value.find_first_of(",\"\r\n") == std::string::npos) {
            return value;
        }
        std::string result{"\""};
        for (const char character : value) {
            result += character;
            if (character == '\"') {
                result += '\"';
            }
        }
        result += '\"';
        return result;
    }

    static std::string escape_json(const std::string &value) {
        std::ostringstream result;
        for (const unsigned char character : value) {
            switch (character) {
            case '"':
                result << "\\\"";
                break;
            case '\\':
                result << "\\\\";
                break;
            case '\b':
                result << "\\b";
                break;
            case '\f':
                result << "\\f";
                break;
            case '\n':
                result << "\\n";
                break;
            case '\r':
                result << "\\r";
                break;
            case '\t':
                result << "\\t";
                break;
            default:
                if (character < 0x20) {
                    result << "\\u" << std::hex << std::setw(4) << std::setfill('0')
                           << static_cast<int>(character) << std::dec;
                } else {
                    result << character;
                }
            }
        }
        return result.str();
    }

    static std::string utc_name(std::int64_t utc_ns) {
        const auto seconds = static_cast<time_t>(utc_ns / 1'000'000'000LL);
        const auto nanoseconds = utc_ns % 1'000'000'000LL;
        std::tm utc{};
        if (gmtime_r(&seconds, &utc) == nullptr) {
            throw std::runtime_error("UTC timestamp is outside platform range");
        }
        std::ostringstream result;
        result << std::put_time(&utc, "%Y%m%dT%H%M%S") << '.' << std::setw(9)
               << std::setfill('0') << nanoseconds << 'Z';
        return result.str();
    }

    static void sync_file(const std::filesystem::path &path) {
        const int descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (descriptor < 0) {
            throw std::runtime_error("cannot open file for sync: " +
                                     std::string(std::strerror(errno)));
        }
        const int result = ::fsync(descriptor);
        const int saved_errno = errno;
        ::close(descriptor);
        if (result != 0) {
            throw std::runtime_error("cannot sync file: " +
                                     std::string(std::strerror(saved_errno)));
        }
    }

    static void sync_directory(const std::filesystem::path &path) {
        const int descriptor = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (descriptor < 0) {
            throw std::runtime_error("cannot open directory for sync: " +
                                     std::string(std::strerror(errno)));
        }
        const int result = ::fsync(descriptor);
        const int saved_errno = errno;
        ::close(descriptor);
        if (result != 0) {
            throw std::runtime_error("cannot sync directory: " +
                                     std::string(std::strerror(saved_errno)));
        }
    }

    static void atomic_rename_no_replace(const std::filesystem::path &source,
                                         const std::filesystem::path &destination) {
#ifdef SYS_renameat2
        if (::syscall(SYS_renameat2, AT_FDCWD, source.c_str(), AT_FDCWD,
                      destination.c_str(), RENAME_NOREPLACE) == 0) {
            return;
        }
        const int error = errno;
        throw std::runtime_error("cannot publish observation without overwrite: " +
                                 std::string(std::strerror(error)));
#else
        (void)source;
        (void)destination;
        throw std::runtime_error("atomic no-replace directory rename is unavailable");
#endif
    }

    void allocate_unique_directory() {
        const auto base = utc_name(start_utc_ns_);
        for (unsigned suffix = 0; suffix < 10'000; ++suffix) {
            std::ostringstream candidate;
            candidate << base;
            if (suffix != 0) {
                candidate << '-' << std::setw(4) << std::setfill('0') << suffix;
            }
            name_ = candidate.str();
            final_path_ = root_ / name_;
            partial_path_ = root_ / (name_ + ".partial");
            std::error_code error;
            if (std::filesystem::exists(final_path_, error)) {
                continue;
            }
            if (error) {
                throw std::runtime_error("cannot inspect recording destination: " +
                                         error.message());
            }
            if (std::filesystem::create_directory(partial_path_, error)) {
                sync_directory(root_);
                return;
            }
            if (error && error != std::errc::file_exists) {
                throw std::runtime_error("cannot allocate recording directory: " +
                                         error.message());
            }
        }
        throw std::runtime_error("unable to allocate a unique observation name");
    }

    void create_logs() {
        create_log("timing_segments",
                   "segment,origin_camera_us,session_start_us,start_source_index,end_source_index");
        create_log("pps",
                   "segment,camera_us,receipt_monotonic_ns,utc_ns,uncertainty_ns,interval_us,jitter_us,quality,association_status");
        create_log("gnss",
                   "receipt_monotonic_ns,utc_ns,time_uncertainty_ns,mode,latitude_deg,longitude_deg,altitude_msl_m,time_valid,position_valid");
        create_log("system_clock",
                   "segment,source_index,camera_us,receipt_monotonic_ns,receipt_utc_ns,host_step_detected");
        create_log("bias_history",
                   "camera_us,receipt_monotonic_ns,bias_name,requested_value,readback_value,mode,reason");
        create_log("detection_configuration",
                   "segment,camera_us,first_source_index,profile_revision,configuration_file");
        create_log("diagnostics",
                   "receipt_monotonic_ns,segment,latest_camera_us,incoming_ev_s,processed_ev_s,written_ev_s,processing_lag_us,recording_lag_us,queue_fill,software_dropped_events,transport_dropped_events,transport_loss_known,recording_integrity");
    }

    void write_initial_bias_history() {
        for (const auto &[name, value] : metadata_.initial_biases) {
            append_bias_change(-1, -1, name, value, value, "initial", "session start");
        }
    }

    void append_log(const std::string &name, const std::string &row) const {
        const auto path = log_path(name);
        std::ofstream output(path, std::ios::out | std::ios::binary | std::ios::app);
        output.exceptions(std::ios::failbit | std::ios::badbit);
        output << row << '\n';
        output.flush();
        output.close();
        sync_file(path);
    }

    static void write_integer_map(std::ostream &output,
                                  const std::map<std::string, int> &values) {
        output << '{';
        bool first = true;
        for (const auto &[name, value] : values) {
            output << (first ? "" : ", ") << '\"' << escape_json(name) << "\": "
                   << value;
            first = false;
        }
        output << '}';
    }

    static void write_boolean_map(std::ostream &output,
                                  const std::map<std::string, bool> &values) {
        output << '{';
        bool first = true;
        for (const auto &[name, value] : values) {
            output << (first ? "" : ", ") << '\"' << escape_json(name) << "\": "
                   << (value ? "true" : "false");
            first = false;
        }
        output << '}';
    }

    void create_log(const std::string &name, const std::string &header) {
        const auto path = log_path(name);
        std::ofstream output(path, std::ios::out | std::ios::binary);
        output.exceptions(std::ios::failbit | std::ios::badbit);
        output << header << '\n';
        output.flush();
        output.close();
        sync_file(path);
    }

    void write_status(const std::string &state, std::int64_t end_utc_ns,
                      const std::string &reason) const {
        const auto temporary = partial_path_ / "observation.json.tmp";
        const auto status = partial_path_ / "observation.json";
        std::ofstream output(temporary, std::ios::out | std::ios::binary | std::ios::trunc);
        output.exceptions(std::ios::failbit | std::ios::badbit);
        output << std::setprecision(std::numeric_limits<double>::max_digits10)
               << "{\n"
               << "  \"schema\": \"EBC-observation-session-1\",\n"
               << "  \"state\": \"" << escape_json(state) << "\",\n"
               << "  \"name\": \"" << escape_json(name_) << "\",\n"
               << "  \"start_utc_ns\": " << start_utc_ns_ << ",\n"
               << "  \"end_utc_ns\": " << end_utc_ns << ",\n"
               << "  \"camera_serial\": \"" << escape_json(metadata_.camera_serial) << "\",\n"
               << "  \"camera_firmware\": \"" << escape_json(metadata_.camera_firmware) << "\",\n"
               << "  \"event_encoding\": \"" << escape_json(metadata_.event_encoding) << "\",\n"
               << "  \"sensor_width\": " << metadata_.sensor_width << ",\n"
               << "  \"sensor_height\": " << metadata_.sensor_height << ",\n"
               << "  \"roi\": {\"x\": " << metadata_.roi_x
               << ", \"y\": " << metadata_.roi_y
               << ", \"width\": " << metadata_.roi_width
               << ", \"height\": " << metadata_.roi_height << "},\n"
               << "  \"roi_configuration\": " << metadata_.roi_configuration_json << ",\n"
               << "  \"pid_diagnostic_log\": \"" << escape_json(metadata_.pid_diagnostic_log) << "\",\n"
               << "  \"software_version\": \"" << escape_json(metadata_.software_version) << "\",\n"
               << "  \"git_commit\": \"" << escape_json(metadata_.git_commit) << "\",\n"
               << "  \"target\": \"" << escape_json(metadata_.target) << "\",\n"
               << "  \"telescope\": \"" << escape_json(metadata_.telescope) << "\",\n"
               << "  \"filter\": \"" << escape_json(metadata_.filter) << "\",\n"
               << "  \"initial_biases\": ";
        write_integer_map(output, metadata_.initial_biases);
        output << ",\n  \"trigger_inputs\": ";
        write_boolean_map(output, metadata_.trigger_inputs);
        output << ",\n"
               << "  \"timing_quality\": \""
               << escape_json(metadata_.timing_quality) << "\",\n"
               << "  \"timing_uncertainty_ns\": " << metadata_.timing_uncertainty_ns << ",\n"
               << "  \"gnss_time_valid\": "
               << (metadata_.gnss_time_valid ? "true" : "false") << ",\n"
               << "  \"gnss_position_valid\": "
               << (metadata_.gnss_position_valid ? "true" : "false") << ",\n"
               << "  \"gnss_altitude_valid\": "
               << (metadata_.gnss_altitude_valid ? "true" : "false") << ",\n"
               << "  \"latitude_deg\": " << metadata_.latitude_deg << ",\n"
               << "  \"longitude_deg\": " << metadata_.longitude_deg << ",\n"
               << "  \"altitude_msl_m\": " << metadata_.altitude_msl_m << ",\n"
               << "  \"reason\": \"" << escape_json(reason) << "\"\n"
               << "}\n";
        output.flush();
        output.close();
        sync_file(temporary);
        std::error_code error;
        std::filesystem::rename(temporary, status, error);
        if (error) {
            throw std::runtime_error("cannot commit observation status: " + error.message());
        }
        sync_directory(partial_path_);
    }

    std::filesystem::path root_;
    std::filesystem::path partial_path_;
    std::filesystem::path final_path_;
    std::int64_t start_utc_ns_{0};
    ObservationMetadata metadata_;
    std::string name_;
    bool active_{true};
};

} // namespace ebc::recording
