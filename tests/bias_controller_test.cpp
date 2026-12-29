#include "bias/diagnostic_log.hpp"
#include "processing/live_science.hpp"

#include <cmath>
#include <cstdint>
#include <map>
#include <optional>
#include <stdexcept>
#include <sstream>
#include <string>

using ebc::bias::Capability;
using ebc::bias::Config;
using ebc::bias::Controller;
using ebc::bias::Coupling;
using ebc::bias::Diagnostic;
using ebc::bias::Hardware;
using ebc::bias::Mode;
using ebc::bias::OriginalBiasSnapshot;
using ebc::bias::Sample;

namespace {

void require(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

class MockHardware final : public Hardware {
public:
    MockHardware(int initial = 50, int minimum = 0, int maximum = 100,
                 int on_direction = 1, int off_direction = 1) {
        capabilities["bias_diff_on"] =
            {"bias_diff_on", minimum, maximum, true, on_direction, true};
        capabilities["bias_diff_off"] =
            {"bias_diff_off", minimum, maximum, true, off_direction, true};
        values["bias_diff_on"] = initial;
        values["bias_diff_off"] = initial;
    }

    std::optional<Capability> capability(const std::string &name) const override {
        const auto found = capabilities.find(name);
        return found == capabilities.end() ? std::nullopt
                                           : std::optional<Capability>(found->second);
    }

    std::optional<int> read(const std::string &name) override {
        ++reads;
        const auto found = values.find(name);
        return fail_reads || found == values.end() ? std::nullopt
                                                    : std::optional<int>(found->second);
    }

    bool write(const std::string &name, int value) override {
        ++writes;
        if (reject_name == name) {
            return false;
        }
        values[name] = readback_mismatch_name == name ? value + 1 : value;
        return true;
    }

    std::map<std::string, Capability> capabilities;
    std::map<std::string, int> values;
    std::string reject_name;
    std::string readback_mismatch_name;
    bool fail_reads{false};
    std::size_t reads{0};
    std::size_t writes{0};
};

Config fast_config() {
    Config config;
    config.total_target_eps = 1'000'000.0;
    config.on_target_eps = 500'000.0;
    config.off_target_eps = 500'000.0;
    config.robust_window_s = 1.0;
    config.update_interval_s = 0.1;
    config.settling_s = 0.0;
    config.stale_after_s = 0.2;
    config.minimum_robust_samples = 3;
    config.max_step = 2;
    config.kp = 5.0;
    config.ki = 0.2;
    config.autotune_stable_updates = 3;
    config.unreachable_updates = 3;
    return config;
}

Sample make_sample(std::int64_t time_ns, double total_rate) {
    constexpr double interval = 0.1;
    const auto total = static_cast<std::uint64_t>(std::llround(total_rate * interval));
    return {time_ns, interval, total / 2, total - total / 2};
}

double nonlinear_rate(const MockHardware &hardware) {
    const auto on = hardware.values.at("bias_diff_on");
    const auto off = hardware.values.at("bias_diff_off");
    return 500'000.0 * std::exp(0.16 * static_cast<double>(on - 50)) +
           500'000.0 * std::exp(0.16 * static_cast<double>(off - 50));
}

Diagnostic feed(Controller &controller, MockHardware &hardware,
                std::int64_t &time_ns, std::size_t count, bool transient = false) {
    Diagnostic result;
    for (std::size_t index = 0; index < count; ++index) {
        time_ns += 100'000'000;
        auto sample = make_sample(time_ns, nonlinear_rate(hardware));
        sample.astronomical_transient = transient;
        result = controller.update(sample);
    }
    return result;
}

} // namespace

int main() {
    {
        MockHardware hardware;
        Controller controller(hardware, fast_config());
        controller.set_mode(Mode::AutoTrack);
        ebc::detection::Profile profile;
        profile.minimum_neighbours = 1;
        profile.minimum_cluster_events = 2;
        profile.minimum_unique_pixels = 2;
        ebc::processing::LiveSciencePipeline pipeline(50'000, 1 << 20, profile, 0, 0);
        auto sample = make_sample(100'000'000, 2'000'000);
        require(!pipeline.take_transient_inhibition(), "no inhibition before detection");
        pipeline.consume(std::make_shared<const ebc::acquisition::EventBlock>(
            ebc::acquisition::BlockMetadata{0, 0, 0, 0, 10'000, 100'000'000, 8, 8},
            std::vector<ebc::acquisition::Event>{{0, 0, 0, 1}, {1, 1, 0, 1},
                                                 {2, 1, 1, 1}, {10'000, 7, 7, 0}}));
        sample.astronomical_transient = pipeline.take_transient_inhibition();
        const auto diagnostic = controller.update(sample);
        require(sample.astronomical_transient && diagnostic.inhibited &&
                    diagnostic.inhibition_reason == "scientific_or_pointing_transient" &&
                    hardware.writes == 0 && !pipeline.take_transient_inhibition(),
                "a confirmed detector candidate inhibits the next bias iteration exactly once");
    }
    {
        MockHardware hardware;
        hardware.capabilities["bias_diff_on"].direction_verified = false;
        Controller controller(hardware, fast_config());
        require(!controller.automatic_eligible(),
                "unverified rate direction prevents automatic control");
        bool rejected = false;
        try {
            controller.set_mode(Mode::AutoTrack);
        } catch (const std::logic_error &) {
            rejected = true;
        }
        require(rejected && hardware.writes == 0,
                "unsafe automatic mode is rejected without hardware writes");
    }

    {
        MockHardware hardware(60);
        OriginalBiasSnapshot original(hardware, "bias_diff_on", "bias_diff_off");
        hardware.values["bias_diff_on"] = 40;
        hardware.values["bias_diff_off"] = 42;
        const auto restored = original.restore();
        require(restored.attempted && restored.succeeded &&
                    hardware.values.at("bias_diff_on") == 60 &&
                    hardware.values.at("bias_diff_off") == 60,
                "original controlled biases can be explicitly restored and verified");
    }

    {
        MockHardware hardware(60);
        Controller controller(hardware, fast_config());
        std::int64_t time_ns = 1;
        feed(controller, hardware, time_ns, 10);
        require(hardware.writes == 0, "manual mode never writes biases");
        controller.set_mode(Mode::Locked);
        feed(controller, hardware, time_ns, 10);
        require(hardware.writes == 0, "locked mode never writes biases");
    }

    {
        MockHardware hardware(50);
        Controller controller(hardware, fast_config());
        controller.set_mode(Mode::AutoTune);
        std::int64_t time_ns = 1;
        feed(controller, hardware, time_ns, 8);
        require(controller.mode() == Mode::Locked && hardware.writes == 0,
                "auto tune locks after stable in-band updates without needless writes");
    }

    {
        MockHardware hardware(60);
        Controller controller(hardware, fast_config());
        controller.set_mode(Mode::AutoTrack);
        std::int64_t time_ns = 1;
        for (std::size_t index = 0; index < 150; ++index) {
            feed(controller, hardware, time_ns, 1);
        }
        const auto rate = nonlinear_rate(hardware);
        require(rate >= 900'000.0 && rate <= 1'100'000.0,
                "nonlinear reachable plant converges within ten percent");
        require(hardware.values.at("bias_diff_on") == 50 &&
                    hardware.values.at("bias_diff_off") == 50,
                "linked controller reaches expected nonlinear operating point");

        const auto writes_before = hardware.writes;
        const auto on_before = hardware.values.at("bias_diff_on");
        auto transient = feed(controller, hardware, time_ns, 20, true);
        require(hardware.writes == writes_before &&
                    hardware.values.at("bias_diff_on") == on_before &&
                    transient.inhibited &&
                    transient.inhibition_reason == "scientific_or_pointing_transient",
                "astronomical transients neither enter background history nor drive writes");
    }

    {
        MockHardware hardware(55, 55, 60);
        Controller controller(hardware, fast_config());
        controller.set_mode(Mode::AutoTrack);
        std::int64_t time_ns = 1;
        Diagnostic diagnostic;
        for (std::size_t index = 0; index < 30; ++index) {
            diagnostic = feed(controller, hardware, time_ns, 1);
        }
        require(hardware.values.at("bias_diff_on") == 55 && diagnostic.unreachable,
                "unreachable low target saturates and is explicitly flagged");
    }

    {
        MockHardware hardware(60);
        Controller controller(hardware, fast_config());
        controller.set_mode(Mode::AutoTrack);
        hardware.reject_name = "bias_diff_off";
        std::int64_t time_ns = 1;
        const auto diagnostic = feed(controller, hardware, time_ns, 3);
        require(diagnostic.write_attempted && !diagnostic.write_succeeded &&
                    diagnostic.rollback_attempted &&
                    hardware.values.at("bias_diff_on") == 60 &&
                    hardware.values.at("bias_diff_off") == 60,
                "partial paired write failure restores the original biases");
    }

    {
        MockHardware hardware(60);
        Controller controller(hardware, fast_config());
        controller.set_mode(Mode::AutoTrack);
        hardware.readback_mismatch_name = "bias_diff_off";
        std::int64_t time_ns = 1;
        const auto diagnostic = feed(controller, hardware, time_ns, 3);
        require(diagnostic.rollback_attempted && !diagnostic.rollback_succeeded &&
                    controller.mode() == Mode::Manual,
                "unverified restoration returns the loop to Manual");
        const auto attempts = hardware.writes;
        feed(controller, hardware, time_ns, 5);
        require(hardware.writes == attempts, "failed rollback prevents autonomous retries");
    }

    {
        MockHardware hardware(50);
        auto config = fast_config();
        config.minimum_robust_samples = 1;
        Controller controller(hardware, config);
        controller.set_mode(Mode::AutoTrack);
        auto sample = make_sample(100'000'001, 0.0);
        const auto diagnostic = controller.update(sample);
        require(std::isfinite(diagnostic.error_on) && diagnostic.write_attempted,
                "zero-event samples use a bounded log floor without numerical failure");
    }

    {
        MockHardware hardware(50);
        auto config = fast_config();
        config.minimum_robust_samples = 1;
        config.allow_overload_target = true;
        Controller controller(hardware, config);
        controller.set_mode(Mode::AutoTrack);
        auto disconnected = make_sample(100'000'001, 2'000'000.0);
        disconnected.connected = false;
        const auto disconnect_diagnostic = controller.update(disconnected);
        auto overload = make_sample(200'000'001, 1'000'000.0);
        overload.overload_target_active = true;
        overload.overload_total_target_eps = 500'000.0;
        const auto overload_diagnostic = controller.update(overload);
        require(disconnect_diagnostic.inhibited && hardware.writes > 0 &&
                    overload_diagnostic.requested_total_target_eps == 1'000'000.0 &&
                    overload_diagnostic.effective_total_target_eps == 500'000.0,
                "disconnect inhibits control and overload targets remain auditable");
    }

    {
        MockHardware hardware(50);
        auto config = fast_config();
        config.minimum_robust_samples = 1;
        auto sample = make_sample(100'000'001, 1'000'000.0);
        sample.overload_target_active = true;
        sample.overload_total_target_eps = 500'000.0;
        Controller ordinary(hardware, config);
        ordinary.set_mode(Mode::AutoTrack);
        require(ordinary.update(sample).effective_total_target_eps == 1'000'000.0 &&
                    hardware.writes == 0, "automatic mode requires overload opt-in");
        config.allow_overload_target = true;
        Controller opted_in(hardware, config);
        opted_in.set_mode(Mode::Locked);
        require(opted_in.update(sample).effective_total_target_eps == 1'000'000.0 &&
                    hardware.writes == 0, "overload cannot alter locked bias settings");
        opted_in.set_mode(Mode::Manual);
        require(opted_in.update(sample).effective_total_target_eps == 1'000'000.0 &&
                    hardware.writes == 0, "overload cannot alter manual bias settings");
        opted_in.set_mode(Mode::AutoTrack);
        sample.overload_total_target_eps = 2'000'000.0;
        require(opted_in.update(sample).effective_total_target_eps == 1'000'000.0 &&
                    hardware.writes == 0, "overload cannot raise the requested event-rate target");
    }

    {
        MockHardware hardware(50, 0, 100, -1, -1);
        Controller controller(hardware, fast_config());
        controller.set_mode(Mode::AutoTrack);
        std::int64_t time_ns = 1;
        // Verify just the command translation: a high measured rate must increase
        // a register whose experimentally established slope is negative.
        Diagnostic diagnostic;
        for (std::size_t index = 0; index < 3; ++index) {
            time_ns += 100'000'000;
            diagnostic = controller.update(make_sample(time_ns, 4'000'000.0));
        }
        require(diagnostic.requested_on > diagnostic.before_on &&
                    diagnostic.requested_off > diagnostic.before_off,
                "verified negative hardware slope reverses register commands");
    }

    {
        MockHardware hardware(50);
        auto config = fast_config();
        config.coupling = Coupling::Independent;
        Controller controller(hardware, config);
        controller.set_mode(Mode::AutoTrack);
        Diagnostic diagnostic;
        for (std::size_t index = 0; index < 3; ++index) {
            Sample sample{100'000'001 + static_cast<std::int64_t>(index) * 100'000'000,
                          0.1, 80'000, 20'000};
            diagnostic = controller.update(sample);
        }
        require(diagnostic.requested_on < diagnostic.before_on &&
                    diagnostic.requested_off > diagnostic.before_off,
                "independent mode corrects ON and OFF channels in opposite directions");
    }

    {
        MockHardware hardware(50, 48, 52);
        auto config = fast_config();
        config.minimum_robust_samples = 1;
        config.allow_overload_target = true;
        Controller controller(hardware, config);
        std::stringstream log, csv;
        const auto header = ebc::bias::log_header(config, hardware, "simulated");
        log << header.dump() << '\n';
        csv << ebc::bias::csv_header << '\n' << ebc::bias::csv_bias_row(header) << '\n';
        bool saturated = false, rejected = false, inhibited = false;
        for (std::uint64_t i = 1; i <= 18; ++i) {
            if (i == 2) controller.set_mode(Mode::AutoTrack);
            if (i == 9) controller.set_gains(1.0, 0.1, 0.05);
            if (i == 16) controller.set_mode(Mode::Locked);
            if (i == 9) hardware.reject_name = config.off_name;
            if (i == 15) hardware.reject_name.clear();
            ebc::bias::Iteration iteration;
            iteration.requested_mode = controller.mode();
            iteration.revision = i < 9 ? 0 : 1;
            iteration.gains = i < 9 ? std::array<double, 3>{config.kp, config.ki, config.kd} :
                                     std::array<double, 3>{1.0, 0.1, 0.05};
            iteration.sample = make_sample(static_cast<std::int64_t>(i) * 100'000'000,
                                           i < 9 ? 8'000'000 : 1.0);
            iteration.sample.pointing_motion = i == 4;
            iteration.sample.overload_target_active = i == 5;
            iteration.sample.overload_total_target_eps = 500'000;
            iteration.decision = controller.update(iteration.sample);
            iteration.actual_on = hardware.values.at(config.on_name);
            iteration.actual_off = hardware.values.at(config.off_name);
            saturated |= iteration.decision.saturated;
            rejected |= iteration.decision.rollback_attempted;
            inhibited |= iteration.decision.inhibition_reason == "scientific_or_pointing_transient";
            const auto row = ebc::bias::iteration_row(iteration);
            log << row.dump() << '\n';
            csv << ebc::bias::csv_bias_row(row) << '\n';
        }
        require(saturated && rejected && inhibited, "diagnostic fixture exercises actual decision outcomes");
        require(ebc::bias::replay_diagnostics(log) == 18 && ebc::bias::replay_diagnostics(csv) == 18,
                "all logged iterations replay exactly, including gain revisions and failed writes");
    }

    return 0;
}
