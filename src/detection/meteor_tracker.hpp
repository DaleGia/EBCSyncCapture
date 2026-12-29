#pragma once

#include "detection/spatiotemporal.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace ebc::detection {

struct MeteorTrackerConfig {
    double association_gate_px{8.0};
    std::int64_t maximum_gap_bins{2};
    std::size_t minimum_observations{3};
    double minimum_speed_px_per_s{20.0};
    double maximum_speed_px_per_s{200'000.0};
    double maximum_rms_residual_px{2.0};
    std::size_t fit_history{16};
    std::size_t maximum_tracks{128};
    // Limits startup ambiguity and the age of a still-unconfirmed fit.
    double bootstrap_gate_px{48.0};
    std::int64_t maximum_confirmation_bins{8};
    std::size_t maximum_candidates_per_bin{2048};
};

enum class TrackTermination : std::uint8_t {
    Active,
    Gap,
    SegmentEnd,
    ObservationEnd,
    ProfileChange,
    InputGap,
};

struct MeteorTrack {
    std::uint64_t id{0};
    std::uint64_t segment{0};
    std::int64_t first_camera_us{0};
    std::int64_t last_camera_us{0};
    double x{0.0};
    double y{0.0};
    double velocity_x_px_per_s{0.0};
    double velocity_y_px_per_s{0.0};
    double speed_px_per_s{0.0};
    double rms_residual_px{0.0};
    double score{0.0};
    std::size_t observations{0};
    std::string profile_id;
    std::uint64_t profile_revision{0};
    bool confirmed{false};
    TrackTermination termination{TrackTermination::Active};
};

struct MeteorUpdate {
    MeteorTrack track;
    std::uint64_t recording_trigger_id{0};
    std::int64_t recording_trigger_us{0};
    std::int64_t recording_start_us{0};
};

// The lower namespace is reserved for detector candidates. This namespace
// fits the signed 64-bit HDF5 window-link table and is stable for the track.
inline std::uint64_t meteor_window_contributor(std::uint64_t track_id) {
    constexpr auto base = std::uint64_t{1} << 62;
    if (track_id >= base) throw std::overflow_error("meteor contributor id overflow");
    return base + track_id;
}

struct MeteorMetrics {
    std::uint64_t input_candidates{0};
    std::uint64_t created_tracks{0};
    std::uint64_t associated_candidates{0};
    std::uint64_t confirmed_updates{0};
    std::uint64_t terminated_tracks{0};
    std::uint64_t rejected_stationary_updates{0};
};

class MeteorTracker final {
public:
    using TerminationSink = std::function<void(const MeteorTrack &)>;

    explicit MeteorTracker(MeteorTrackerConfig configuration = {},
                           TerminationSink termination_sink = {})
        : configuration_(configuration),
          termination_sink_(std::move(termination_sink)) {
        validate();
    }

    std::vector<MeteorUpdate> update(std::uint64_t segment,
                                     std::int64_t bin_number,
                                     const std::vector<Candidate> &candidates) {
        if (bin_number < 0 || (have_bin_ && segment < segment_) ||
            (have_bin_ && segment == segment_ && bin_number <= last_bin_)) {
            throw std::invalid_argument("meteor candidate bins must increase");
        }
        if (candidates.size() > configuration_.maximum_candidates_per_bin)
            throw std::overflow_error("meteor candidate budget exceeded");
        if (have_bin_ && segment != segment_) {
            terminate_all(TrackTermination::SegmentEnd);
        }
        segment_ = segment;
        last_bin_ = bin_number;
        have_bin_ = true;

        std::int64_t batch_max_camera_us = 0;
        for (const auto &candidate : candidates) {
            if (candidate.segment != segment || candidate.bin_number != bin_number ||
                candidate.last_us < candidate.onset_us ||
                candidate.last_us < candidate.bin_begin_us ||
                candidate.last_us >= candidate.bin_end_us ||
                !std::isfinite(candidate.centroid_x) ||
                !std::isfinite(candidate.centroid_y)) {
                throw std::invalid_argument("invalid meteor candidate batch");
            }
            batch_max_camera_us = std::max(batch_max_camera_us, candidate.last_us);
        }
        if (have_camera_time_ && segment == previous_time_segment_ &&
            !candidates.empty() &&
            std::any_of(candidates.begin(), candidates.end(), [&](const auto &candidate) {
                return candidate.last_us <= previous_batch_max_camera_us_;
            })) {
            throw std::invalid_argument("meteor candidate time did not advance");
        }
        if (!candidates.empty()) {
            have_camera_time_ = true;
            previous_time_segment_ = segment;
            previous_batch_max_camera_us_ = batch_max_camera_us;
        }
        metrics_.input_candidates += candidates.size();
        terminate_stale(bin_number);

        struct Edge {
            double distance;
            std::uint64_t track_id;
            std::size_t candidate_index;
        };
        std::vector<Edge> edges;
        for (const auto &item : tracks_) {
            const auto prediction = fit_track(item.second);
            const auto gate = item.second.observations.size() == 1
                ? configuration_.bootstrap_gate_px : configuration_.association_gate_px;
            for (std::size_t index = 0; index < candidates.size(); ++index) {
                const auto dt = static_cast<double>(candidates[index].last_us - item.second.last_camera_us) / 1e6;
                const auto dx = prediction.x + dt * prediction.vx - candidates[index].centroid_x;
                const auto dy = prediction.y + dt * prediction.vy - candidates[index].centroid_y;
                const auto distance = std::hypot(dx, dy);
                if (distance > gate) continue;
                auto trial = item.second;
                add_observation(trial, bin_number, candidates[index]);
                const auto trial_fit = fit_track(trial);
                const auto trial_speed = std::hypot(trial_fit.vx, trial_fit.vy);
                if (trial_speed <= configuration_.maximum_speed_px_per_s &&
                    trial_fit.rms <= configuration_.maximum_rms_residual_px) {
                    edges.push_back({distance, item.first, index});
                }
            }
        }
        std::sort(edges.begin(), edges.end(), [](const auto &left, const auto &right) {
            return std::tie(left.distance, left.track_id, left.candidate_index) <
                   std::tie(right.distance, right.track_id, right.candidate_index);
        });

        std::map<std::uint64_t, std::int64_t> assigned_tracks;
        std::vector<bool> assigned_candidates(candidates.size(), false);
        for (const auto &edge : edges) {
            if (assigned_tracks.count(edge.track_id) ||
                assigned_candidates[edge.candidate_index]) {
                continue;
            }
            auto &track = tracks_.at(edge.track_id);
            assigned_tracks.emplace(edge.track_id, track.last_camera_us);
            add_observation(track, bin_number, candidates[edge.candidate_index]);
            assigned_candidates[edge.candidate_index] = true;
            ++metrics_.associated_candidates;
        }

        for (std::size_t index = 0; index < candidates.size(); ++index) {
            if (assigned_candidates[index]) continue;
            if (tracks_.size() >= configuration_.maximum_tracks) {
                throw std::overflow_error("meteor track budget exceeded");
            }
            TrackState track;
            if (next_track_id_ == std::numeric_limits<std::uint64_t>::max()) {
                throw std::overflow_error("meteor track id overflow");
            }
            track.id = next_track_id_++;
            track.segment = segment;
            add_observation(track, bin_number, candidates[index]);
            tracks_.emplace(track.id, std::move(track));
            ++metrics_.created_tracks;
        }

        std::vector<MeteorUpdate> updates;
        for (const auto &assignment : assigned_tracks) {
            auto &track = tracks_.at(assignment.first);
            const auto fit = fit_track(track);
            const auto speed = std::hypot(fit.vx, fit.vy);
            const bool confirmed = track.observations.size() >=
                                       configuration_.minimum_observations &&
                                   speed >= configuration_.minimum_speed_px_per_s &&
                                   speed <= configuration_.maximum_speed_px_per_s &&
                                   fit.rms <= configuration_.maximum_rms_residual_px;
            if (!confirmed && !track.ever_confirmed) {
                if (track.observations.size() >= configuration_.minimum_observations &&
                    speed < configuration_.minimum_speed_px_per_s) {
                    ++metrics_.rejected_stationary_updates;
                }
                continue;
            }
            const bool first_confirmation = !track.ever_confirmed;
            track.ever_confirmed = true;
            if (next_recording_trigger_id_ ==
                std::numeric_limits<std::uint64_t>::max()) {
                throw std::overflow_error("meteor recording trigger id overflow");
            }
            MeteorUpdate update;
            update.track = snapshot(track, fit, TrackTermination::Active);
            update.recording_trigger_id = next_recording_trigger_id_++;
            update.recording_trigger_us = track.observations.back().camera_us;
            update.recording_start_us = first_confirmation ? track.first_camera_us : assignment.second;
            updates.push_back(std::move(update));
            ++metrics_.confirmed_updates;
        }
        std::sort(updates.begin(), updates.end(), [](const auto &left, const auto &right) {
            return left.track.id < right.track.id;
        });
        return updates;
    }

    void flush(TrackTermination reason = TrackTermination::ObservationEnd) {
        terminate_all(reason);
        have_bin_ = false;
        have_camera_time_ = false;
    }

    std::size_t active_track_count() const noexcept { return tracks_.size(); }
    const MeteorMetrics &metrics() const noexcept { return metrics_; }

private:
    struct Observation {
        std::int64_t bin{0};
        std::int64_t camera_us{0};
        double x{0.0};
        double y{0.0};
        std::string profile_id;
        std::uint64_t profile_revision{0};
    };

    struct TrackState {
        std::uint64_t id{0};
        std::uint64_t segment{0};
        std::vector<Observation> observations;
        std::int64_t first_camera_us{0};
        std::int64_t first_bin{0};
        std::int64_t last_bin{0};
        std::int64_t last_camera_us{0};
        std::size_t total_observations{0};
        bool ever_confirmed{false};
    };

    struct Fit {
        double x{0.0};
        double y{0.0};
        double vx{0.0};
        double vy{0.0};
        double rms{0.0};
    };

    void validate() const {
        if (!std::isfinite(configuration_.association_gate_px) ||
            configuration_.association_gate_px <= 0.0 ||
            configuration_.maximum_gap_bins < 0 ||
            configuration_.minimum_observations < 2 ||
            !std::isfinite(configuration_.minimum_speed_px_per_s) ||
            configuration_.minimum_speed_px_per_s < 0.0 ||
            !std::isfinite(configuration_.maximum_speed_px_per_s) ||
            configuration_.maximum_speed_px_per_s <=
                configuration_.minimum_speed_px_per_s ||
            !std::isfinite(configuration_.maximum_rms_residual_px) ||
            configuration_.maximum_rms_residual_px < 0.0 ||
            configuration_.fit_history < configuration_.minimum_observations ||
            configuration_.maximum_tracks < 1 || configuration_.maximum_candidates_per_bin < 1 ||
            configuration_.maximum_confirmation_bins < 1 ||
            !std::isfinite(configuration_.bootstrap_gate_px) || configuration_.bootstrap_gate_px <= 0) {
            throw std::invalid_argument("invalid meteor tracker configuration");
        }
    }

    static Fit fit_track(const TrackState &track) {
        const auto count = track.observations.size();
        if (count == 0) throw std::logic_error("cannot fit empty meteor track");
        long double mean_t = 0.0;
        long double mean_x = 0.0;
        long double mean_y = 0.0;
        for (const auto &observation : track.observations) {
            mean_t += observation.camera_us / 1e6L;
            mean_x += observation.x;
            mean_y += observation.y;
        }
        mean_t /= count;
        mean_x /= count;
        mean_y /= count;
        long double denominator = 0.0;
        long double numerator_x = 0.0;
        long double numerator_y = 0.0;
        for (const auto &observation : track.observations) {
            const auto dt = observation.camera_us / 1e6L - mean_t;
            denominator += dt * dt;
            numerator_x += dt * (observation.x - mean_x);
            numerator_y += dt * (observation.y - mean_y);
        }
        const auto vx = denominator > 0.0 ? numerator_x / denominator : 0.0;
        const auto vy = denominator > 0.0 ? numerator_y / denominator : 0.0;
        const auto last_t = track.observations.back().camera_us / 1e6L;
        const auto x = mean_x + (last_t - mean_t) * vx;
        const auto y = mean_y + (last_t - mean_t) * vy;
        long double squared = 0.0;
        for (const auto &observation : track.observations) {
            const auto dt = observation.camera_us / 1e6L - mean_t;
            const auto dx = observation.x - (mean_x + dt * vx);
            const auto dy = observation.y - (mean_y + dt * vy);
            squared += dx * dx + dy * dy;
        }
        return {static_cast<double>(x), static_cast<double>(y),
                static_cast<double>(vx), static_cast<double>(vy),
                std::sqrt(static_cast<double>(squared / count))};
    }

    void add_observation(TrackState &track, std::int64_t bin,
                         const Candidate &candidate) const {
        track.last_bin = bin;
        track.last_camera_us = candidate.last_us;
        if (track.total_observations == 0) {
            track.first_camera_us = candidate.last_us;
            track.first_bin = bin;
        }
        ++track.total_observations;
        track.observations.push_back({bin, candidate.last_us,
                                      candidate.centroid_x, candidate.centroid_y,
                                      candidate.profile_id,
                                      candidate.profile_revision});
        if (track.observations.size() > configuration_.fit_history) {
            track.observations.erase(track.observations.begin());
        }
    }

    MeteorTrack snapshot(const TrackState &track, const Fit &fit,
                         TrackTermination termination) const {
        MeteorTrack result;
        result.id = track.id;
        result.segment = track.segment;
        result.first_camera_us = track.first_camera_us;
        result.last_camera_us = track.observations.back().camera_us;
        result.x = fit.x;
        result.y = fit.y;
        result.velocity_x_px_per_s = fit.vx;
        result.velocity_y_px_per_s = fit.vy;
        result.speed_px_per_s = std::hypot(fit.vx, fit.vy);
        result.rms_residual_px = fit.rms;
        result.observations = track.total_observations;
        result.profile_id = track.observations.back().profile_id;
        result.profile_revision = track.observations.back().profile_revision;
        result.confirmed = track.ever_confirmed;
        result.termination = termination;
        result.score = static_cast<double>(result.observations) /
                       (1.0 + result.rms_residual_px);
        return result;
    }

    void terminate_stale(std::int64_t bin) {
        for (auto iterator = tracks_.begin(); iterator != tracks_.end();) {
            if (bin - iterator->second.last_bin >
                configuration_.maximum_gap_bins + 1 ||
                (!iterator->second.ever_confirmed &&
                 bin - iterator->second.first_bin >= configuration_.maximum_confirmation_bins)) {
                emit_termination(iterator->second, TrackTermination::Gap);
                iterator = tracks_.erase(iterator);
            } else {
                ++iterator;
            }
        }
    }

    void terminate_all(TrackTermination reason) {
        for (const auto &item : tracks_) emit_termination(item.second, reason);
        tracks_.clear();
    }

    void emit_termination(const TrackState &track, TrackTermination reason) {
        const auto fit = fit_track(track);
        auto result = snapshot(track, fit, reason);
        if (track.ever_confirmed) result.confirmed = true;
        ++metrics_.terminated_tracks;
        if (termination_sink_) termination_sink_(result);
    }

    MeteorTrackerConfig configuration_;
    TerminationSink termination_sink_;
    std::map<std::uint64_t, TrackState> tracks_;
    MeteorMetrics metrics_;
    std::uint64_t next_track_id_{1};
    std::uint64_t next_recording_trigger_id_{std::uint64_t{1} << 63};
    std::uint64_t segment_{0};
    std::int64_t last_bin_{0};
    bool have_bin_{false};
    std::uint64_t previous_time_segment_{0};
    std::int64_t previous_batch_max_camera_us_{0};
    bool have_camera_time_{false};
};

} // namespace ebc::detection
