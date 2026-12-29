#pragma once

#include "bias/live.hpp"

#include <cerrno>
#include <filesystem>
#include <istream>
#include <system_error>
#include <string_view>
#include <fcntl.h>
#include <unistd.h>
#include <nlohmann/json.hpp>

namespace ebc::bias {

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Config, on_name, off_name, coupling, total_target_eps,
    on_target_eps, off_target_eps, deadband_fraction, robust_window_s, update_interval_s,
    settling_s, stale_after_s, rate_floor_eps, kp, ki, kd, integral_limit, max_log_error,
    max_step, minimum_robust_samples, autotune_stable_updates, unreachable_updates, allow_overload_target)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Capability, name, recommended_min, recommended_max,
    modifiable, rate_slope_sign, direction_verified)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Sample, monotonic_ns, interval_s, on_events, off_events,
    connected, astronomical_transient, detection_active, pointing_motion, overload_target_active,
    overload_total_target_eps)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Operation, write, name, value, success)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Diagnostic, mode, automatic_eligible, inhibited,
    inhibition_reason, raw_on_eps, raw_off_eps, robust_on_eps, robust_off_eps,
    requested_total_target_eps, effective_total_target_eps, error_on, error_off,
    p_on, i_on, d_on, p_off, i_off, d_off, before_on, before_off, requested_on,
    requested_off, readback_on, readback_off, update_due, write_attempted, write_succeeded,
    rollback_attempted, rollback_succeeded, dt_s, unclamped_on, unclamped_off,
    limited_on, limited_off, integral_on, integral_off, saturated, output_limited,
    unreachable, within_deadband, operations)

inline nlohmann::json optional_value(const std::optional<int> &value) {
    return value ? nlohmann::json(*value) : nlohmann::json(nullptr);
}

inline nlohmann::json log_header(const Config &config, const Hardware &hardware,
                                 const std::string &serial) {
    nlohmann::json capabilities = nlohmann::json::array();
    for (const auto &name : {config.on_name, config.off_name})
        if (const auto value = hardware.capability(name)) capabilities.push_back(*value);
    const auto utc = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    return {{"schema", "EBC-PID-iterations-1"}, {"serial", serial}, {"started_utc_ns", utc},
            {"config", config}, {"capabilities", capabilities}};
}

inline nlohmann::json iteration_row(const Iteration &iteration) {
    return {{"type", "iteration"}, {"segment", iteration.segment},
        {"camera_us", iteration.camera_us}, {"mode_requested", iteration.requested_mode},
        {"configuration_revision", iteration.revision}, {"gains", iteration.gains},
        {"last_adjustment_ns", iteration.last_adjustment_ns},
        {"sample", iteration.sample}, {"decision", iteration.decision},
        {"actual_on", optional_value(iteration.actual_on)}, {"actual_off", optional_value(iteration.actual_off)}};
}

inline constexpr std::string_view csv_header =
    "kind,segment,camera_us,monotonic_ns,configuration_revision,record_json";

inline std::string csv_bias_row(const nlohmann::json &row) {
    const auto type = row.value("type", std::string("header"));
    std::string prefix = type + ",";
    if (type == "iteration") {
        prefix += row.at("segment").dump() + "," + row.at("camera_us").dump() + "," +
            row.at("sample").at("monotonic_ns").dump() + "," +
            row.at("configuration_revision").dump() + ",";
    } else {
        prefix += ",," + (!row.contains("monotonic_ns") ? std::string{} : row.at("monotonic_ns").dump()) + ",,";
    }
    prefix += '"';
    for (const auto c : row.dump()) {
        if (c == '"') prefix += '"';
        prefix += c;
    }
    return prefix + '"';
}

inline nlohmann::json parse_csv_bias_row(const std::string &line) {
    std::size_t start = 0;
    for (int column = 0; column < 5; ++column) {
        start = line.find(',', start);
        if (start == std::string::npos) throw std::invalid_argument("truncated PID CSV record");
        ++start;
    }
    if (start + 1 >= line.size() || line[start] != '"' || line.back() != '"')
        throw std::invalid_argument("invalid PID CSV payload");
    std::string decoded;
    for (std::size_t i = start + 1; i + 1 < line.size(); ++i) {
        const auto c = line[i];
        if (c == '"') {
            if (i + 2 >= line.size() || line[i + 1] != '"')
                throw std::invalid_argument("invalid PID CSV quoting");
            ++i;
        }
        decoded += c;
    }
    return nlohmann::json::parse(decoded);
}

class DiagnosticLog final {
public:
    DiagnosticLog(const std::filesystem::path &path, const nlohmann::json &header)
        : path_(std::filesystem::absolute(path)), csv_(path_.extension() == ".csv") {
        descriptor_ = ::open(path_.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (descriptor_ < 0) throw std::system_error(errno, std::generic_category(), "creating PID log");
        try {
            if (csv_) write_all(std::string(csv_header) + "\n");
            append(header);
        } catch (...) {
            ::close(descriptor_);
            throw;
        }
    }

    DiagnosticLog(const DiagnosticLog &) = delete;
    DiagnosticLog &operator=(const DiagnosticLog &) = delete;
    ~DiagnosticLog() { if (descriptor_ >= 0) ::close(descriptor_); }

    const std::filesystem::path &path() const noexcept { return path_; }

    void append(const nlohmann::json &row) {
        write_all((csv_ ? csv_bias_row(row) : row.dump()) + "\n");
    }

    void sync() const {
        if (::fsync(descriptor_) != 0)
            throw std::system_error(errno, std::generic_category(), "syncing PID diagnostics");
    }

private:
    void write_all(const std::string &line) const {
        std::size_t offset = 0;
        while (offset < line.size()) {
            const auto written = ::write(descriptor_, line.data() + offset, line.size() - offset);
            if (written < 0 && errno == EINTR) continue;
            if (written <= 0) throw std::system_error(written < 0 ? errno : EIO,
                std::generic_category(), "writing PID diagnostics");
            offset += static_cast<std::size_t>(written);
        }
    }

    std::filesystem::path path_;
    bool csv_;
    int descriptor_{-1};
};

class RecordedHardware final : public Hardware {
public:
    explicit RecordedHardware(const std::vector<Capability> &capabilities) {
        for (const auto &value : capabilities) capabilities_.emplace(value.name, value);
    }

    std::optional<Capability> capability(const std::string &name) const override {
        const auto at = capabilities_.find(name);
        if (at == capabilities_.end()) return std::nullopt;
        return at->second;
    }

    void begin(std::vector<Operation> operations) {
        trace_ = std::move(operations);
        index_ = 0;
    }
    bool complete() const { return index_ == trace_.size(); }

    std::optional<int> read(const std::string &name) override {
        const auto &operation = next(false, name);
        if (!operation.success) return std::nullopt;
        return operation.value;
    }

    bool write(const std::string &name, int requested) override {
        const auto &operation = next(true, name);
        if (operation.value != requested)
            throw std::runtime_error("recorded write value differs from computed decision");
        return operation.success;
    }

private:
    const Operation &next(bool writing, const std::string &name) {
        if (index_ >= trace_.size() || trace_[index_].write != writing ||
            trace_[index_].name != name)
            throw std::runtime_error("replayed hardware operation diverges from recording");
        return trace_[index_++];
    }

    std::map<std::string, Capability> capabilities_;
    std::vector<Operation> trace_;
    std::size_t index_{0};
};

inline std::size_t replay_diagnostics(std::istream &input) {
    std::string line;
    if (!std::getline(input, line)) throw std::invalid_argument("empty PID log");
    const bool csv = line == csv_header;
    if (csv && !std::getline(input, line)) throw std::invalid_argument("missing PID CSV header record");
    const auto parse = [&](const auto &record) {
        return csv ? parse_csv_bias_row(record) : nlohmann::json::parse(record);
    };
    const auto header = parse(line);
    if (header.at("schema") != "EBC-PID-iterations-1")
        throw std::invalid_argument("unsupported PID log version");
    const auto config = header.at("config").get<Config>();
    RecordedHardware hardware(header.at("capabilities").get<std::vector<Capability>>());
    Controller controller(hardware, config);
    std::uint64_t revision = 0;
    std::size_t count = 0;
    while (std::getline(input, line)) {
        const auto row = parse(line);
        if (row.at("type") == "restore") continue;
        if (row.at("type") != "iteration")
            throw std::runtime_error("unknown PID diagnostic record");
        const auto next_revision = row.at("configuration_revision").get<std::uint64_t>();
        if (next_revision != revision) {
            const auto gains = row.at("gains").get<std::array<double, 3>>();
            controller.set_gains(gains[0], gains[1], gains[2]);
            revision = next_revision;
        }
        const auto mode = row.at("mode_requested").get<Mode>();
        if (mode != controller.mode()) controller.set_mode(mode);
        const auto &expected = row.at("decision");
        hardware.begin(expected.at("operations").get<std::vector<Operation>>());
        const auto decision = controller.update(row.at("sample").get<Sample>());
        const nlohmann::json actual = decision;
        if (!hardware.complete() || expected != actual)
            throw std::runtime_error("PID decision mismatch at iteration " + std::to_string(count));
        if ((decision.write_succeeded || decision.rollback_succeeded) &&
            (row.at("actual_on") != decision.readback_on || row.at("actual_off") != decision.readback_off))
            throw std::runtime_error("PID readback mismatch at iteration " + std::to_string(count));
        ++count;
    }
    return count;
}

} // namespace ebc::bias
