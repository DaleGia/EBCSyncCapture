#pragma once

#include "profiles/detection_profile.hpp"
#include "processing/live_science.hpp"
#include "recording/profile_revision.hpp"

#include <atomic>
#include <mutex>

namespace ebc::profiles {

inline std::optional<detection::LunarConfirmationConfig>
lunar_confirmation(const DetectionProfile &profile) {
    if (profile.kind != ObservationKind::LunarNight && profile.kind != ObservationKind::LunarDay)
        return std::nullopt;
    detection::LunarConfirmationConfig result;
    result.integration_windows_us = profile.integration_windows_us;
    result.minimum_on_events = profile.detector.minimum_cluster_events;
    result.minimum_unique_on_pixels = profile.detector.minimum_unique_pixels;
    result.require_off_support = profile.kind == ObservationKind::LunarNight;
    result.seed_delay_us = profile.detector.bin_us;
    return result;
}

// UI and replay submit fully validated profiles. Only the processing worker
// assigns revisions and advances the active settings at detector boundaries.
class LiveProfiles final {
public:
    LiveProfiles(DetectionProfile initial, std::uint16_t width,
                 std::uint16_t height, std::int64_t history)
        : width_(width), height_(height), history_(history), initial_(std::move(initial)) {
        initial_.detector.revision = 1;
        stage(initial_);
    }

    const DetectionProfile &initial() const { return initial_; }

    std::optional<DetectionProfile> active() const {
        std::lock_guard<std::mutex> guard(mutex_);
        return manager_.active();
    }

    void stage(DetectionProfile profile) {
        std::lock_guard<std::mutex> guard(mutex_);
        manager_.stage(std::move(profile), width_, height_, history_);
        has_pending_.store(true, std::memory_order_release);
    }

    std::optional<processing::LiveSciencePipeline::Settings> apply_at(
        std::uint64_t segment, std::int64_t boundary_us, std::uint64_t source,
        std::int64_t first_event_us, std::int64_t serialized_end_us,
        const std::function<void(recording::ProfileRevision)> &record) {
        if (!has_pending_.load(std::memory_order_acquire)) return std::nullopt;
        std::lock_guard<std::mutex> guard(mutex_);
        // A grid beginning in the future remains pending until there are
        // events on it. Use the boundary timestamp as the ordered key since
        // bin numbers can decrease when a profile changes bin width.
        if (!manager_.pending() || first_event_us < manager_.pending()->detector.bin_origin_us)
            return std::nullopt;
        const auto &pending = *manager_.pending();
        const auto origin = pending.detector.bin_origin_us;
        const auto width = pending.detector.bin_us;
        const auto trigger_bin = (first_event_us - origin) / width;
        const auto pre_bins = pending.pre_trigger_us == 0 ? 0 : 1 + (pending.pre_trigger_us - 1) / width;
        const auto earliest = origin + std::max<std::int64_t>(0, trigger_bin - pre_bins) * width;
        // A longer pre-trigger window can otherwise require writing an
        // earlier, previously unrecorded interval after published events.
        if (earliest < serialized_end_us) return std::nullopt;
        auto activation = manager_.activate_at(segment, boundary_us);
        has_pending_.store(false, std::memory_order_release);
        record({segment, boundary_us, source, activation->current.detector.revision,
                std::move(activation->resolved_json)});
        const auto &profile = activation->current;
        return processing::LiveSciencePipeline::Settings{profile.detector,
            profile.pre_trigger_us, profile.post_trigger_us, profile.kind == ObservationKind::Meteor,
            lunar_confirmation(profile)};
    }

    std::string status() const {
        std::lock_guard<std::mutex> guard(mutex_);
        const auto &profile = manager_.active();
        const std::string active = profile ? profile->name + " (r" +
            std::to_string(profile->detector.revision) + ")" : "Waiting for events";
        return manager_.pending() ? active + " | Pending: " + manager_.pending()->name : active;
    }

private:
    const std::uint16_t width_, height_;
    const std::int64_t history_;
    DetectionProfile initial_;
    mutable std::mutex mutex_;
    AtomicProfile manager_;
    std::atomic<bool> has_pending_{false};
};

} // namespace ebc::profiles
