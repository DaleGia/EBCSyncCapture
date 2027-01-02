#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace ebc::bias {

enum class Mode { Manual, AutoTune, Locked, AutoTrack };

inline constexpr bool requires_calibration(Mode mode) noexcept {
    return mode == Mode::AutoTune || mode == Mode::AutoTrack;
}
enum class Coupling { Linked, Independent };

struct Capability {
    std::string name;
    int recommended_min{0};
    int recommended_max{0};
    bool modifiable{false};
    // +1: increasing the register increases event rate; -1: it decreases rate.
    int rate_slope_sign{0};
    bool direction_verified{false};
};

class Hardware {
public:
    virtual ~Hardware() = default;
    virtual std::optional<Capability> capability(const std::string &name) const = 0;
    virtual std::optional<int> read(const std::string &name) = 0;
    virtual bool write(const std::string &name, int value) = 0;
};

struct RestoreResult {
    bool attempted{false};
    bool succeeded{false};
    std::map<std::string, int> requested;
    std::map<std::string, std::optional<int>> readback;
};

// Captures only the biases under automatic control. Restoration is explicit so
// failure can be logged and shown to the operator; no hardware I/O occurs in a
// destructor during stack unwinding.
class OriginalBiasSnapshot final {
public:
    OriginalBiasSnapshot(Hardware &hardware, std::string on_name,
                         std::string off_name)
        : hardware_(hardware) {
        if (on_name.empty() || off_name.empty() || on_name == off_name) {
            throw std::invalid_argument("invalid original bias snapshot names");
        }
        const auto on = hardware_.read(on_name);
        const auto off = hardware_.read(off_name);
        if (!on || !off) {
            throw std::runtime_error("could not capture original camera biases");
        }
        original_.emplace(std::move(on_name), *on);
        original_.emplace(std::move(off_name), *off);
    }

    const std::map<std::string, int> &values() const noexcept { return original_; }

    RestoreResult restore() {
        RestoreResult result;
        result.attempted = true;
        result.requested = original_;
        result.succeeded = true;
        for (const auto &item : original_) {
            if (!hardware_.write(item.first, item.second)) {
                result.succeeded = false;
            }
            result.readback[item.first] = hardware_.read(item.first);
            if (!result.readback[item.first] ||
                *result.readback[item.first] != item.second) {
                result.succeeded = false;
            }
        }
        return result;
    }

private:
    Hardware &hardware_;
    std::map<std::string, int> original_;
};

struct Config {
    std::string on_name{"bias_diff_on"};
    std::string off_name{"bias_diff_off"};
    Coupling coupling{Coupling::Linked};
    double total_target_eps{1'000'000.0};
    double on_target_eps{500'000.0};
    double off_target_eps{500'000.0};
    double deadband_fraction{0.10};
    double robust_window_s{5.0};
    double update_interval_s{1.0};
    double settling_s{0.25};
    double stale_after_s{0.5};
    double rate_floor_eps{1.0};
    double kp{1.0};
    double ki{0.1};
    double kd{0.0};
    double integral_limit{8.0};
    double max_log_error{4.0};
    int max_step{2};
    std::size_t minimum_robust_samples{3};
    std::size_t autotune_stable_updates{5};
    std::size_t unreachable_updates{8};
    bool allow_overload_target{false};
};

struct Sample {
    std::int64_t monotonic_ns{0};
    double interval_s{0.0};
    std::uint64_t on_events{0};
    std::uint64_t off_events{0};
    bool connected{true};
    bool astronomical_transient{false};
    bool detection_active{false};
    bool pointing_motion{false};
    bool overload_target_active{false};
    double overload_total_target_eps{0.0};
};

struct Operation {
    bool write;
    std::string name;
    int value;
    bool success;
};

struct Diagnostic {
    Mode mode{Mode::Manual};
    bool automatic_eligible{false};
    bool inhibited{false};
    std::string inhibition_reason;
    double raw_on_eps{0.0};
    double raw_off_eps{0.0};
    double robust_on_eps{0.0};
    double robust_off_eps{0.0};
    double requested_total_target_eps{0.0};
    double effective_total_target_eps{0.0};
    double error_on{0.0};
    double error_off{0.0};
    double p_on{0.0};
    double i_on{0.0};
    double d_on{0.0};
    double p_off{0.0};
    double i_off{0.0};
    double d_off{0.0};
    int before_on{0};
    int before_off{0};
    int requested_on{0};
    int requested_off{0};
    int readback_on{0};
    int readback_off{0};
    bool update_due{false};
    bool write_attempted{false};
    bool write_succeeded{false};
    bool rollback_attempted{false};
    bool rollback_succeeded{false};
    double dt_s{0.0};
    double unclamped_on{0.0};
    double unclamped_off{0.0};
    double limited_on{0.0};
    double limited_off{0.0};
    double integral_on{0.0};
    double integral_off{0.0};
    bool saturated{false};
    bool output_limited{false};
    bool unreachable{false};
    bool within_deadband{false};
    std::vector<Operation> operations;
};

class Controller final {
public:
    Controller(Hardware &hardware, Config config = {})
        : hardware_(hardware), config_(std::move(config)) {
        validate_config();
        refresh_capabilities();
    }

    Mode mode() const noexcept { return mode_; }
    bool automatic_eligible() const noexcept { return eligible_; }

    void refresh_capabilities() {
        on_capability_ = hardware_.capability(config_.on_name);
        off_capability_ = hardware_.capability(config_.off_name);
        eligible_ = valid_capability(on_capability_) && valid_capability(off_capability_);
    }

    void set_mode(Mode mode) {
        if (requires_calibration(mode) && !eligible_) {
            throw std::logic_error("automatic bias mode requires verified limits and rate direction");
        }
        mode_ = mode;
        reset_control_state();
    }

    void set_gains(double kp, double ki, double kd) {
        if (!(std::isfinite(kp) && std::isfinite(ki) && std::isfinite(kd)) ||
            kp < 0 || ki < 0 || kd < 0 || kp > 100 || ki > 100 || kd > 100)
            throw std::invalid_argument("PID gains must be in 0..100");
        config_.kp = kp;
        config_.ki = ki;
        config_.kd = kd;
        reset_pid_states();
    }

    Diagnostic update(const Sample &sample) {
        Diagnostic output;
        output.mode = mode_;
        output.automatic_eligible = eligible_;
        output.requested_total_target_eps = config_.total_target_eps;
        output.effective_total_target_eps = config_.total_target_eps;
        const bool adapt_to_overload = config_.allow_overload_target &&
            mode_ == Mode::AutoTrack && sample.overload_target_active;
        if (adapt_to_overload &&
            (!std::isfinite(sample.overload_total_target_eps) ||
             sample.overload_total_target_eps <= 0.0)) {
            inhibit(output, "invalid_overload_target");
            return output;
        }

        if (adapt_to_overload) output.effective_total_target_eps =
            std::min(config_.total_target_eps, sample.overload_total_target_eps);

        if (sample.monotonic_ns <= 0 || !std::isfinite(sample.interval_s) ||
            sample.interval_s <= 0.0 || sample.interval_s > config_.stale_after_s) {
            inhibit(output, "invalid_or_stale_sample");
            return output;
        }
        if (have_sample_time_ && sample.monotonic_ns <= last_sample_ns_) {
            inhibit(output, "non_monotonic_sample");
            return output;
        }
        have_sample_time_ = true;
        last_sample_ns_ = sample.monotonic_ns;
        output.raw_on_eps = static_cast<double>(sample.on_events) / sample.interval_s;
        output.raw_off_eps = static_cast<double>(sample.off_events) / sample.interval_s;

        if (!sample.connected) {
            inhibit(output, "camera_disconnected");
            clear_history();
            return output;
        }
        if (sample.astronomical_transient || sample.detection_active ||
            sample.pointing_motion) {
            inhibit(output, "scientific_or_pointing_transient");
            return output;
        }
        if (sample.monotonic_ns < settling_until_ns_) {
            inhibit(output, "bias_settling");
            return output;
        }

        history_.push_back({sample.monotonic_ns, output.raw_on_eps, output.raw_off_eps});
        const auto window_ns = seconds_to_ns(config_.robust_window_s);
        while (!history_.empty() &&
               history_.front().time_ns < sample.monotonic_ns - window_ns) {
            history_.pop_front();
        }
        output.robust_on_eps = median(true);
        output.robust_off_eps = median(false);

        if (mode_ == Mode::Manual || mode_ == Mode::Locked) {
            inhibit(output, mode_ == Mode::Manual ? "manual_mode" : "locked_mode");
            return output;
        }
        if (history_.size() < config_.minimum_robust_samples) {
            inhibit(output, "insufficient_robust_history");
            return output;
        }
        if (last_update_ns_ != 0 &&
            sample.monotonic_ns - last_update_ns_ < seconds_to_ns(config_.update_interval_s)) {
            inhibit(output, "update_interval");
            return output;
        }
        output.update_due = true;
        output.operations.reserve(12);
        const double dt = last_update_ns_ == 0
                              ? config_.update_interval_s
                              : static_cast<double>(sample.monotonic_ns - last_update_ns_) / 1e9;
        output.dt_s = dt;
        last_update_ns_ = sample.monotonic_ns;

        const auto before_on = read_bias(config_.on_name, output);
        const auto before_off = read_bias(config_.off_name, output);
        if (!before_on || !before_off) {
            inhibit(output, "bias_read_failed");
            return output;
        }
        output.before_on = output.requested_on = output.readback_on = *before_on;
        output.before_off = output.requested_off = output.readback_off = *before_off;

        if (config_.coupling == Coupling::Linked) {
            const auto measured = output.robust_on_eps + output.robust_off_eps;
            const auto error = log_error(measured, output.effective_total_target_eps);
            output.error_on = output.error_off = error;
            output.within_deadband = in_deadband(measured, output.effective_total_target_eps);
            const auto terms = calculate(pid_linked_, output.within_deadband ? 0.0 : error, dt);
            output.p_on = output.p_off = terms.p;
            output.i_on = output.i_off = terms.i;
            output.d_on = output.d_off = terms.d;
            output.unclamped_on = output.unclamped_off = terms.p + terms.i + terms.d;
            output.limited_on = output.limited_off = terms.output;
            output.integral_on = output.integral_off = pid_linked_.integral;
            output.output_limited |= terms.output != output.unclamped_on;
            if (!output.within_deadband) {
                output.requested_on = requested_value(*before_on, *on_capability_, terms.output,
                                                      output.saturated);
                output.requested_off = requested_value(*before_off, *off_capability_, terms.output,
                                                       output.saturated);
            }
        } else {
            const auto scale = output.effective_total_target_eps / config_.total_target_eps;
            const auto on_target = config_.on_target_eps * scale;
            const auto off_target = config_.off_target_eps * scale;
            output.error_on = log_error(output.robust_on_eps, on_target);
            output.error_off = log_error(output.robust_off_eps, off_target);
            const bool on_ok = in_deadband(output.robust_on_eps, on_target);
            const bool off_ok = in_deadband(output.robust_off_eps, off_target);
            const auto on_terms = calculate(pid_on_, on_ok ? 0.0 : output.error_on, dt);
            const auto off_terms = calculate(pid_off_, off_ok ? 0.0 : output.error_off, dt);
            output.p_on = on_terms.p;
            output.i_on = on_terms.i;
            output.d_on = on_terms.d;
            output.p_off = off_terms.p;
            output.i_off = off_terms.i;
            output.d_off = off_terms.d;
            output.unclamped_on = on_terms.p + on_terms.i + on_terms.d;
            output.unclamped_off = off_terms.p + off_terms.i + off_terms.d;
            output.limited_on = on_terms.output;
            output.limited_off = off_terms.output;
            output.integral_on = pid_on_.integral;
            output.integral_off = pid_off_.integral;
            output.output_limited |= on_terms.output != output.unclamped_on ||
                                off_terms.output != output.unclamped_off;
            output.within_deadband = on_ok && off_ok;
            if (!on_ok) {
                output.requested_on = requested_value(*before_on, *on_capability_,
                                                      on_terms.output, output.saturated);
            }
            if (!off_ok) {
                output.requested_off = requested_value(*before_off, *off_capability_,
                                                       off_terms.output, output.saturated);
            }
        }

        if (output.within_deadband) {
            ++stable_updates_;
            saturation_updates_ = 0;
            maybe_lock_after_tune(output);
            return output;
        }
        stable_updates_ = 0;
        if (output.saturated) {
            ++saturation_updates_;
        } else {
            saturation_updates_ = 0;
        }
        output.unreachable = saturation_updates_ >= config_.unreachable_updates;

        if (output.saturated) {
            rollback_integrators();
        }

        if (output.requested_on == *before_on && output.requested_off == *before_off) {
            return output;
        }
        output.write_attempted = true;
        if (!write_and_verify(config_.on_name, output.requested_on, output.readback_on, output)) {
            output.rollback_attempted = true;
            restore_pair(*before_on, *before_off, output);
            inhibit(output, output.rollback_succeeded ?
                "on_bias_write_or_readback_failed_rolled_back" : "on_bias_rollback_failed");
            clear_history();
            reset_pid_states();
            if (!output.rollback_succeeded) mode_ = output.mode = Mode::Manual;
            return output;
        }
        if (!write_and_verify(config_.off_name, output.requested_off, output.readback_off, output)) {
            output.rollback_attempted = true;
            restore_pair(*before_on, *before_off, output);
            inhibit(output, output.rollback_succeeded ?
                "off_bias_write_or_readback_failed_rolled_back" : "off_bias_rollback_failed");
            clear_history();
            reset_pid_states();
            if (!output.rollback_succeeded) mode_ = output.mode = Mode::Manual;
            return output;
        }
        output.write_succeeded = true;
        settling_until_ns_ = sample.monotonic_ns + seconds_to_ns(config_.settling_s);
        clear_history();
        return output;
    }

private:
    struct History {
        std::int64_t time_ns;
        double on;
        double off;
    };
    struct PidState {
        double integral{0.0};
        double integral_before_update{0.0};
        double previous_error{0.0};
        bool have_previous{false};
    };
    struct Terms {
        double p;
        double i;
        double d;
        double output;
    };

    void validate_config() const {
        if (config_.on_name.empty() || config_.off_name.empty() ||
            config_.on_name == config_.off_name ||
            !std::isfinite(config_.total_target_eps) ||
            !std::isfinite(config_.on_target_eps) ||
            !std::isfinite(config_.off_target_eps) ||
            !std::isfinite(config_.deadband_fraction) ||
            !std::isfinite(config_.robust_window_s) ||
            !std::isfinite(config_.update_interval_s) ||
            !std::isfinite(config_.settling_s) ||
            !std::isfinite(config_.stale_after_s) ||
            !std::isfinite(config_.rate_floor_eps) ||
            !std::isfinite(config_.kp) || !std::isfinite(config_.ki) ||
            !std::isfinite(config_.kd) || !std::isfinite(config_.integral_limit) ||
            !std::isfinite(config_.max_log_error) ||
            config_.total_target_eps <= 0.0 || config_.on_target_eps <= 0.0 ||
            config_.off_target_eps <= 0.0 || config_.deadband_fraction < 0.0 ||
            config_.deadband_fraction >= 1.0 || config_.robust_window_s <= 0.0 ||
            config_.update_interval_s <= 0.0 || config_.settling_s < 0.0 ||
            config_.stale_after_s <= 0.0 || config_.rate_floor_eps <= 0.0 ||
            config_.robust_window_s > 1800 || config_.update_interval_s > 1800 ||
            config_.settling_s > 1800 || config_.stale_after_s > 1800 ||
            config_.kp < 0.0 || config_.ki < 0.0 || config_.kd < 0.0 ||
            config_.kp > 100 || config_.ki > 100 || config_.kd > 100 ||
            config_.integral_limit < 0.0 || config_.max_log_error <= 0.0 ||
            config_.max_step <= 0 || config_.minimum_robust_samples == 0 ||
            config_.autotune_stable_updates == 0 || config_.unreachable_updates == 0) {
            throw std::invalid_argument("invalid automatic bias controller configuration");
        }
    }

    static bool valid_capability(const std::optional<Capability> &capability) {
        return capability && capability->modifiable && capability->direction_verified &&
               (capability->rate_slope_sign == -1 || capability->rate_slope_sign == 1) &&
               capability->recommended_min <= capability->recommended_max;
    }

    static std::int64_t seconds_to_ns(double seconds) {
        return static_cast<std::int64_t>(std::llround(seconds * 1e9));
    }

    void inhibit(Diagnostic &output, const char *reason) const {
        output.inhibited = true;
        output.inhibition_reason = reason;
    }

    void clear_history() { history_.clear(); }

    double median(bool on) const {
        std::deque<double> values;
        for (const auto &sample : history_) {
            values.push_back(on ? sample.on : sample.off);
        }
        std::sort(values.begin(), values.end());
        const auto middle = values.size() / 2;
        return values.size() % 2 == 0 ? (values[middle - 1] + values[middle]) / 2.0
                                      : values[middle];
    }

    double log_error(double measured, double target) const {
        const auto safe_measured = std::max(measured, config_.rate_floor_eps);
        const auto safe_target = std::max(target, config_.rate_floor_eps);
        return std::clamp(std::log(safe_measured / safe_target),
                          -config_.max_log_error, config_.max_log_error);
    }

    bool in_deadband(double measured, double target) const {
        return measured >= target * (1.0 - config_.deadband_fraction) &&
               measured <= target * (1.0 + config_.deadband_fraction);
    }

    Terms calculate(PidState &state, double error, double dt) {
        state.integral_before_update = state.integral;
        const auto p = config_.kp * error;
        const auto proposed_integral = std::clamp(state.integral + error * dt,
                                                  -config_.integral_limit,
                                                  config_.integral_limit);
        const auto i = config_.ki * proposed_integral;
        const auto derivative = state.have_previous ? (error - state.previous_error) / dt : 0.0;
        const auto d = config_.kd * derivative;
        const auto raw = -(p + i + d);
        const auto limited = std::clamp(raw, -static_cast<double>(config_.max_step),
                                       static_cast<double>(config_.max_step));
        // Conditional integration: do not wind further into a controller-output limit.
        if (raw == limited || (raw > limited && error > 0.0) ||
            (raw < limited && error < 0.0)) {
            state.integral = proposed_integral;
        }
        state.previous_error = error;
        state.have_previous = true;
        return {p, config_.ki * state.integral, d, limited};
    }

    int requested_value(int current, const Capability &capability, double rate_correction,
                        bool &saturated) const {
        auto delta = static_cast<int>(std::llround(rate_correction * capability.rate_slope_sign));
        if (delta == 0 && rate_correction != 0.0) {
            delta = rate_correction * capability.rate_slope_sign > 0.0 ? 1 : -1;
        }
        const auto unbounded = static_cast<long long>(current) + delta;
        const auto bounded = std::clamp(unbounded,
                                        static_cast<long long>(capability.recommended_min),
                                        static_cast<long long>(capability.recommended_max));
        saturated = saturated || bounded != unbounded ||
                    (bounded == current && delta != 0);
        return static_cast<int>(bounded);
    }

    std::optional<int> read_bias(const std::string &name, Diagnostic &output) {
        const auto value = hardware_.read(name);
        output.operations.push_back({false, name, value.value_or(0), value.has_value()});
        return value;
    }

    bool write_bias(const std::string &name, int value, Diagnostic &output) {
        const auto success = hardware_.write(name, value);
        output.operations.push_back({true, name, value, success});
        return success;
    }

    bool write_and_verify(const std::string &name, int requested, int &readback, Diagnostic &output) {
        if (!write_bias(name, requested, output)) {
            return false;
        }
        const auto value = read_bias(name, output);
        if (!value) {
            return false;
        }
        readback = *value;
        return *value == requested;
    }

    void restore_pair(int on, int off, Diagnostic &output) {
        (void)write_bias(config_.on_name, on, output);
        (void)write_bias(config_.off_name, off, output);
        const auto read_on = read_bias(config_.on_name, output);
        const auto read_off = read_bias(config_.off_name, output);
        output.rollback_succeeded = read_on == on && read_off == off;
        output.readback_on = read_on.value_or(output.readback_on);
        output.readback_off = read_off.value_or(output.readback_off);
    }

    void rollback_integrators() {
        pid_linked_.integral = pid_linked_.integral_before_update;
        pid_on_.integral = pid_on_.integral_before_update;
        pid_off_.integral = pid_off_.integral_before_update;
    }

    void reset_pid_states() {
        pid_linked_ = {};
        pid_on_ = {};
        pid_off_ = {};
    }

    void maybe_lock_after_tune(Diagnostic &output) {
        if (mode_ == Mode::AutoTune && stable_updates_ >= config_.autotune_stable_updates) {
            mode_ = Mode::Locked;
            output.mode = mode_;
            output.inhibition_reason = "autotune_complete_locked";
        }
    }

    void reset_control_state() {
        clear_history();
        reset_pid_states();
        last_update_ns_ = 0;
        settling_until_ns_ = 0;
        stable_updates_ = 0;
        saturation_updates_ = 0;
        have_sample_time_ = false;
        last_sample_ns_ = 0;
    }

    Hardware &hardware_;
    Config config_;
    Mode mode_{Mode::Manual};
    std::optional<Capability> on_capability_;
    std::optional<Capability> off_capability_;
    bool eligible_{false};
    std::deque<History> history_;
    PidState pid_linked_;
    PidState pid_on_;
    PidState pid_off_;
    std::int64_t last_sample_ns_{0};
    std::int64_t last_update_ns_{0};
    std::int64_t settling_until_ns_{0};
    std::size_t stable_updates_{0};
    std::size_t saturation_updates_{0};
    bool have_sample_time_{false};
};

} // namespace ebc::bias
