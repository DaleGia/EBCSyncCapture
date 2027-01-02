#pragma once

#include "performance/monitor.hpp"

namespace ebc::performance {

enum class OverloadPolicy { Preserve, Realtime };

struct Actions {
    bool shed_preview{false};
    bool skip_detection{false};
    bool continuous_fallback{false};
    bool request_bias_target{false};
};

class BacklogHysteresis {
public:
    bool update(bool critical, std::size_t recovery_samples) noexcept {
        if (critical) {
            active_ = true;
            recovery_ = 0;
        } else if (active_ && ++recovery_ >= recovery_samples) {
            active_ = false;
            recovery_ = 0;
        }
        return active_;
    }

private:
    bool active_{false};
    std::size_t recovery_{0};
};

inline Actions choose_actions(OverloadPolicy policy, const Snapshot &status,
                              bool science_critical, bool continuous_feasible,
                              bool preview_already_shed) {
    Actions action;
    action.shed_preview = status.warning >= WarningLevel::Advisory;
    if (!science_critical || !preview_already_shed || status.stream_stalled ||
        status.recording_integrity == RecordingIntegrity::Failed)
        return action;
    action.request_bias_target = true;
    if (policy == OverloadPolicy::Realtime)
        action.skip_detection = true;
    else if (continuous_feasible)
        action.continuous_fallback = true;
    return action;
}

struct DetectionGap {
    std::uint64_t segment;
    std::int64_t begin_us;
    std::int64_t end_us;
    std::uint64_t first_source;
    std::uint64_t end_source;
    std::uint64_t bins;
};

} // namespace ebc::performance
