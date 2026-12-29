#pragma once

#include "bias/metavision_hardware.hpp"

#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>

namespace ebc::bias {

struct LiveCalibration {
    Config controller;
    std::map<std::string, MetavisionHardware::VerifiedDirection> directions;
    double overload_target_eps{0};

    static LiveCalibration load(const std::filesystem::path &path, const std::string &serial) {
        std::ifstream input(path);
        if (!input) throw std::runtime_error("cannot open bias calibration " + path.string());
        const auto json = nlohmann::json::parse(input);
        if (json.at("schema") != "EBC-bias-calibration-1" || json.at("serial") != serial)
            throw std::invalid_argument("bias calibration belongs to a different camera or schema");
        LiveCalibration result;
        auto &c = result.controller;
        c.settling_s = json.at("settling_s").get<double>();
        if (!std::isfinite(c.settling_s) || c.settling_s <= 0)
            throw std::invalid_argument("bias calibration must include a positive measured settling time");
        for (const auto &name : {c.on_name, c.off_name}) {
            const auto &bias = json.at("directions").at(name);
            const auto direction = bias.at("rate_slope_sign").get<int>();
            const auto evidence = bias.at("evidence").get<std::string>();
            const auto minimum = bias.at("min").get<int>();
            const auto maximum = bias.at("max").get<int>();
            if ((direction != -1 && direction != 1) || evidence.empty() || minimum >= maximum)
                throw std::invalid_argument("invalid calibrated contrast bias capability for " + name);
            result.directions.emplace(name, MetavisionHardware::VerifiedDirection{
                direction, evidence, std::make_pair(minimum, maximum)});
        }
        const auto config = json.value("controller", nlohmann::json::object());
        c.total_target_eps = config.value("target_eps", c.total_target_eps);
        c.on_target_eps = config.value("on_target_eps", c.total_target_eps / 2);
        c.off_target_eps = config.value("off_target_eps", c.total_target_eps / 2);
        c.kp = config.value("kp", c.kp);
        c.ki = config.value("ki", c.ki);
        c.kd = config.value("kd", c.kd);
        c.deadband_fraction = config.value("deadband_fraction", c.deadband_fraction);
        c.robust_window_s = config.value("robust_window_s", c.robust_window_s);
        c.update_interval_s = config.value("update_interval_s", c.update_interval_s);
        c.max_step = config.value("max_step", c.max_step);
        c.integral_limit = config.value("integral_limit", c.integral_limit);
        const auto coupling = config.value("coupling", std::string("linked"));
        if (coupling == "independent") c.coupling = Coupling::Independent;
        else if (coupling != "linked") throw std::invalid_argument("unknown bias coupling");
        if (config.contains("overload_target_eps")) {
            result.overload_target_eps = config.at("overload_target_eps").get<double>();
            if (!std::isfinite(result.overload_target_eps) || result.overload_target_eps <= 0 ||
                result.overload_target_eps > c.total_target_eps)
                throw std::invalid_argument("invalid adaptive overload event rate");
            c.allow_overload_target = true;
        }
        return result;
    }
};

} // namespace ebc::bias
