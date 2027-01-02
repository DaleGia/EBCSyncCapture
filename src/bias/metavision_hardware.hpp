#pragma once

#include "bias/controller.hpp"

#include <metavision/hal/facilities/i_ll_biases.h>

#include <algorithm>
#include <map>
#include <optional>
#include <string>
#include <utility>

namespace ebc::bias {

// This adapter deliberately does not infer bias direction from a sensor name or
// description. Directions must come from a completed physical characterization.
class MetavisionHardware final : public Hardware {
public:
    struct VerifiedDirection {
        int rate_slope_sign{0};
        std::string evidence;
        std::optional<std::pair<int, int>> calibrated_range;
    };

    explicit MetavisionHardware(
        Metavision::I_LL_Biases &biases,
        std::map<std::string, VerifiedDirection> verified_directions = {})
        : biases_(&biases), verified_directions_(std::move(verified_directions)) {}

    // Call while holding the controller's camera-bias mutex.
    void attach(Metavision::I_LL_Biases *biases) noexcept { biases_ = biases; }

    std::optional<Capability> capability(const std::string &name) const override {
        try {
            Metavision::LL_Bias_Info info;
            if (!biases_ || !biases_->get_bias_info(name, info)) {
                return std::nullopt;
            }
            auto range = info.get_bias_recommended_range();
            const auto direction = verified_directions_.find(name);
            const bool verified =
                direction != verified_directions_.end() &&
                !direction->second.evidence.empty() &&
                (direction->second.rate_slope_sign == -1 ||
                 direction->second.rate_slope_sign == 1);
            if (verified && direction->second.calibrated_range) {
                range.first = std::max(range.first, direction->second.calibrated_range->first);
                range.second = std::min(range.second, direction->second.calibrated_range->second);
            }
            return Capability{name, range.first, range.second, info.is_modifiable(),
                              verified ? direction->second.rate_slope_sign : 0,
                              verified};
        } catch (...) {
            return std::nullopt;
        }
    }

    std::optional<int> read(const std::string &name) override {
        try {
            Metavision::LL_Bias_Info info;
            if (!biases_ || !biases_->get_bias_info(name, info)) {
                return std::nullopt;
            }
            return biases_->get(name);
        } catch (...) {
            return std::nullopt;
        }
    }

    bool write(const std::string &name, int value) override {
        try {
            return biases_ && biases_->set(name, value);
        } catch (...) {
            return false;
        }
    }

    const std::map<std::string, VerifiedDirection> &verified_directions() const noexcept {
        return verified_directions_;
    }

private:
    Metavision::I_LL_Biases *biases_;
    std::map<std::string, VerifiedDirection> verified_directions_;
};

} // namespace ebc::bias
