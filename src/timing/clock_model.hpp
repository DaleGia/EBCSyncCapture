#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

namespace ebc::timing {

constexpr std::int64_t kUsPerSecond = 1'000'000;
constexpr std::int64_t kNsPerSecond = 1'000'000'000;

enum class Quality { NoSignal, Acquiring, Locked, Holdover, Invalid };

inline std::string_view to_string(Quality quality) {
    switch (quality) {
    case Quality::NoSignal:
        return "NO_SIGNAL";
    case Quality::Acquiring:
        return "ACQUIRING";
    case Quality::Locked:
        return "LOCKED";
    case Quality::Holdover:
        return "HOLDOVER";
    case Quality::Invalid:
        return "INVALID";
    }
    return "INVALID";
}

struct Estimate {
    std::optional<std::int64_t> utc_ns;
    std::optional<std::int64_t> uncertainty_ns;
    Quality quality{Quality::NoSignal};
};

struct EdgeObservation {
    bool accepted{false};
    bool duplicate{false};
    std::optional<std::int64_t> interval_us;
    std::optional<std::int64_t> jitter_us;
    std::uint64_t missed_pulses{0};
};

struct Anchor {
    std::uint64_t segment{0};
    std::int64_t camera_us{0};
    std::int64_t utc_ns{0};
    std::int64_t uncertainty_ns{0};
};

class PpsClockModel {
public:
    struct Config {
        std::int64_t interval_tolerance_us{1'000};
        std::int64_t holdover_us{10 * kUsPerSecond};
        std::int64_t lock_age_us{1'100'000};
        std::int64_t uncertainty_floor_ns{1'000};
        double assumed_drift_ppm{5.0};
        std::int64_t residual_rejection_ns{50'000};
        std::size_t fit_window{16};
    };

    PpsClockModel() : PpsClockModel(Config{}) {}

    explicit PpsClockModel(Config config) : config_(config) {
        if (config_.interval_tolerance_us < 0 || config_.interval_tolerance_us > kUsPerSecond / 4 || config_.holdover_us <= 0 ||
            config_.lock_age_us <= 0 || config_.lock_age_us > config_.holdover_us ||
            config_.uncertainty_floor_ns < 0 || !std::isfinite(config_.assumed_drift_ppm) ||
            config_.assumed_drift_ppm < 0 || config_.residual_rejection_ns < 0 || config_.fit_window < 2) {
            throw std::invalid_argument("invalid PPS clock configuration");
        }
    }

    void start_segment(std::uint64_t segment) {
        segment_ = segment;
        last_edge_us_.reset();
        anchors_.clear();
        quality_ = Quality::NoSignal;
    }

    EdgeObservation observe_rising_edge(std::int64_t camera_us) {
        if (camera_us < 0) {
            return {};
        }
        if (last_edge_us_) {
            if (camera_us < *last_edge_us_) return {};
            const auto delta = camera_us - *last_edge_us_;
            if (delta < kUsPerSecond / 2)
                return {false, true, std::nullopt, std::nullopt, 0};
        }

        EdgeObservation result;
        result.accepted = true;
        if (last_edge_us_) {
            const auto interval = camera_us - *last_edge_us_;
            const auto remainder = interval % kUsPerSecond;
            const bool round_up = remainder >= kUsPerSecond / 2;
            const auto periods = interval / kUsPerSecond + round_up;
            result.interval_us = interval;
            result.jitter_us = remainder - (round_up ? kUsPerSecond : 0);
            result.missed_pulses = static_cast<std::uint64_t>(periods - 1);
            missed_edges_ += result.missed_pulses;
        }
        last_edge_us_ = camera_us;
        if (quality_ == Quality::NoSignal) {
            quality_ = Quality::Acquiring;
        }
        return result;
    }

    bool add_anchor(std::int64_t camera_us, std::int64_t utc_ns, std::int64_t uncertainty_ns = 0) {
        if (camera_us < 0 || utc_ns < 0 || uncertainty_ns < 0) {
            ++rejected_anchors_;
            return false;
        }
        if (!anchors_.empty()) {
            const auto &previous = anchors_.back();
            if (camera_us == previous.camera_us && utc_ns == previous.utc_ns) {
                ++duplicate_anchors_;
                return false;
            }
            if (camera_us <= previous.camera_us || utc_ns <= previous.utc_ns) {
                ++rejected_anchors_;
                return false;
            }
            const auto delta_utc = utc_ns - previous.utc_ns;
            if (delta_utc % kNsPerSecond != 0) {
                ++rejected_anchors_;
                return false;
            }
            const auto seconds = delta_utc / kNsPerSecond;
            const auto delta_camera = camera_us - previous.camera_us;
            if (seconds <= 0 ||
                std::abs(delta_camera - seconds * kUsPerSecond) >
                    config_.interval_tolerance_us * seconds) {
                ++rejected_anchors_;
                return false;
            }
            if (anchors_.size() >= 4) {
                const auto prediction = estimate_unbounded(camera_us);
                if (prediction.utc_ns &&
                    static_cast<long double>(std::abs(*prediction.utc_ns - utc_ns)) >
                        std::max<long double>(config_.residual_rejection_ns,
                            8.0L * prediction.uncertainty_ns.value_or(0))) {
                    ++rejected_anchors_;
                    return false;
                }
            }
            if (seconds > 1) {
                missed_associations_ += static_cast<std::uint64_t>(seconds - 1);
            }
        }
        if (anchors_.size() == std::max<std::size_t>(4, config_.fit_window))
            anchors_.erase(anchors_.begin());
        anchors_.push_back({segment_, camera_us, utc_ns, uncertainty_ns});
        quality_ = anchors_.size() >= 3 ? Quality::Locked : Quality::Acquiring;
        return true;
    }

    Estimate estimate(std::int64_t camera_us) const {
        if (camera_us < 0) return {std::nullopt, std::nullopt, Quality::Invalid};
        if (anchors_.empty()) {
            return {std::nullopt, std::nullopt, quality_};
        }
        if (anchors_.size() < 3) {
            return {std::nullopt, std::nullopt, Quality::Acquiring};
        }
        const auto age = camera_us - anchors_.back().camera_us;
        if (age < 0 || age > config_.holdover_us) {
            return {std::nullopt, std::nullopt, Quality::Invalid};
        }
        auto result = estimate_unbounded(camera_us);
        if (result.utc_ns) result.quality = age <= config_.lock_age_us ? Quality::Locked : Quality::Holdover;
        return result;
    }

    const std::vector<Anchor> &anchors() const { return anchors_; }
    std::uint64_t missed_edges() const { return missed_edges_; }
    std::uint64_t missed_associations() const { return missed_associations_; }
    std::uint64_t duplicate_anchors() const { return duplicate_anchors_; }
    std::uint64_t rejected_anchors() const { return rejected_anchors_; }
    Quality quality() const { return quality_; }

private:
    static double median(std::vector<double> values) {
        if (values.empty()) {
            return 0.0;
        }
        const auto middle = values.begin() + static_cast<std::ptrdiff_t>(values.size() / 2);
        std::nth_element(values.begin(), middle, values.end());
        double value = *middle;
        if (values.size() % 2 == 0) {
            const auto lower = std::max_element(values.begin(), middle);
            value = (*lower + value) / 2.0;
        }
        return value;
    }

    Estimate estimate_unbounded(std::int64_t camera_us) const {
        const auto begin = anchors_.size() > config_.fit_window ? anchors_.size() - config_.fit_window : 0;
        std::vector<double> slopes;
        for (std::size_t i = begin; i < anchors_.size(); ++i) {
            for (std::size_t j = begin; j < i; ++j) {
                slopes.push_back(static_cast<double>(anchors_[i].utc_ns - anchors_[j].utc_ns) /
                                 static_cast<double>(anchors_[i].camera_us - anchors_[j].camera_us));
            }
        }
        const double rate = slopes.empty() ? 1'000.0 : median(std::move(slopes));
        const auto &reference = anchors_.back();
        std::vector<double> residuals;
        residuals.reserve(anchors_.size() - begin);
        for (std::size_t i = begin; i < anchors_.size(); ++i) {
            residuals.push_back(static_cast<double>(anchors_[i].utc_ns - reference.utc_ns) -
                                rate * static_cast<double>(anchors_[i].camera_us - reference.camera_us));
        }
        const double bias = median(residuals);
        std::vector<double> deviations;
        deviations.reserve(residuals.size());
        for (const double residual : residuals) {
            deviations.push_back(std::abs(residual - bias));
        }
        const double robust_error = 1.4826 * median(std::move(deviations));
        std::int64_t anchor_error = config_.uncertainty_floor_ns;
        for (std::size_t i = begin; i < anchors_.size(); ++i) {
            anchor_error = std::max(anchor_error, anchors_[i].uncertainty_ns);
        }
        const auto age_us = std::abs(camera_us - reference.camera_us);
        const double drift_error = static_cast<double>(age_us) * config_.assumed_drift_ppm / 1'000.0;
        const long double estimate = static_cast<long double>(reference.utc_ns) + bias +
                                     rate * static_cast<long double>(camera_us - reference.camera_us);
        if (estimate < 0 || estimate > std::numeric_limits<std::int64_t>::max()) {
            return {std::nullopt, std::nullopt, Quality::Invalid};
        }
        const auto total_error = anchor_error + std::ceil(static_cast<long double>(robust_error) + drift_error);
        if (!std::isfinite(total_error) || total_error > std::numeric_limits<std::int64_t>::max())
            return {std::nullopt, std::nullopt, Quality::Invalid};
        return {static_cast<std::int64_t>(std::llround(estimate)),
                static_cast<std::int64_t>(total_error), quality_};
    }

    Config config_;
    std::uint64_t segment_{0};
    std::optional<std::int64_t> last_edge_us_;
    std::vector<Anchor> anchors_;
    Quality quality_{Quality::NoSignal};
    std::uint64_t missed_edges_{0};
    std::uint64_t missed_associations_{0};
    std::uint64_t duplicate_anchors_{0};
    std::uint64_t rejected_anchors_{0};
};

enum class AssociationStatus {
    Matched,
    NoCandidate,
    Ambiguous,
    DuplicateEpoch,
    InvalidMessage,
    ClockRejected
};

struct PpsEpochMessage {
    std::int64_t utc_seconds{0};
    std::int64_t utc_nanoseconds{0};
    std::int64_t receipt_monotonic_ns{0};
    std::int64_t uncertainty_ns{0};
    bool valid{false};
    // Independent observation of the pulse in the host monotonic domain.
    // Message arrival time cannot identify a pulse delayed into the next second.
    std::int64_t pulse_monotonic_ns{-1};
};

struct AssociationResult {
    AssociationStatus status{AssociationStatus::InvalidMessage};
    std::optional<Anchor> anchor;
};

class PpsAssociator {
public:
    struct Config {
        std::int64_t minimum_message_latency_ns{0};
        std::int64_t maximum_message_latency_ns{900'000'000};
        std::size_t edge_capacity{8};
        std::int64_t maximum_pulse_reference_error_ns{100'000'000};
    };

    PpsAssociator() : PpsAssociator(Config{}) {}
    explicit PpsAssociator(Config config) : config_(config) {
        if (config_.minimum_message_latency_ns < 0 ||
            config_.maximum_message_latency_ns < config_.minimum_message_latency_ns ||
            config_.edge_capacity == 0 || config_.maximum_pulse_reference_error_ns < 0 ||
            config_.maximum_pulse_reference_error_ns >= kNsPerSecond / 2) {
            throw std::invalid_argument("invalid PPS association configuration");
        }
    }

    void start_segment(std::uint64_t segment) {
        segment_ = segment;
        edges_.clear();
        last_epoch_ns_.reset();
    }

    bool observe_rising_edge(std::int64_t camera_us, std::int64_t monotonic_ns) {
        if (camera_us < 0 || monotonic_ns < 0 ||
            (!edges_.empty() &&
             (camera_us <= edges_.back().camera_us || monotonic_ns < edges_.back().monotonic_ns))) {
            return false;
        }
        edges_.push_back({camera_us, monotonic_ns, false});
        while (edges_.size() > config_.edge_capacity) {
            edges_.pop_front();
        }
        return true;
    }

    AssociationResult associate(const PpsEpochMessage &message) {
        return associate(message, [](const Anchor &) { return true; });
    }

    template <typename AnchorValidator>
    AssociationResult associate(const PpsEpochMessage &message, AnchorValidator accept_anchor) {
        if (!message.valid || message.utc_seconds < 0 || message.utc_nanoseconds < 0 ||
            message.utc_nanoseconds >= kNsPerSecond || message.receipt_monotonic_ns < 0 ||
            message.uncertainty_ns < 0 || message.pulse_monotonic_ns < 0 ||
            message.pulse_monotonic_ns > message.receipt_monotonic_ns ||
            message.utc_seconds >
                (std::numeric_limits<std::int64_t>::max() - message.utc_nanoseconds) / kNsPerSecond) {
            return {AssociationStatus::InvalidMessage, std::nullopt};
        }
        const auto epoch_ns = message.utc_seconds * kNsPerSecond + message.utc_nanoseconds;
        if (last_epoch_ns_ && epoch_ns <= *last_epoch_ns_) {
            return {AssociationStatus::DuplicateEpoch, std::nullopt};
        }
        std::vector<std::size_t> candidates;
        for (std::size_t i = 0; i < edges_.size(); ++i) {
            if (edges_[i].matched) {
                continue;
            }
            const auto latency = message.receipt_monotonic_ns - edges_[i].monotonic_ns;
            const auto reference_error = std::abs(message.pulse_monotonic_ns - edges_[i].monotonic_ns);
            if (latency >= config_.minimum_message_latency_ns &&
                latency <= config_.maximum_message_latency_ns &&
                reference_error <= config_.maximum_pulse_reference_error_ns) {
                candidates.push_back(i);
            }
        }
        if (candidates.empty()) {
            return {AssociationStatus::NoCandidate, std::nullopt};
        }
        if (candidates.size() != 1) {
            return {AssociationStatus::Ambiguous, std::nullopt};
        }
        auto &edge = edges_[candidates.front()];
        const Anchor anchor{segment_, edge.camera_us, epoch_ns, message.uncertainty_ns};
        if (!accept_anchor(anchor)) return {AssociationStatus::ClockRejected, std::nullopt};
        edge.matched = true;
        last_epoch_ns_ = epoch_ns;
        return {AssociationStatus::Matched, anchor};
    }

private:
    struct PendingEdge {
        std::int64_t camera_us;
        std::int64_t monotonic_ns;
        bool matched;
    };
    Config config_;
    std::uint64_t segment_{0};
    std::deque<PendingEdge> edges_;
    std::optional<std::int64_t> last_epoch_ns_;
};

struct TimingSegment {
    std::uint64_t id{0};
    std::int64_t camera_origin_us{0};
    std::int64_t session_origin_us{0};
    std::int64_t first_monotonic_ns{0};
};

struct ReceiptAnchor {
    std::uint64_t segment{0};
    std::uint64_t first_event_index{0};
    std::uint64_t count{0};
    std::int64_t last_camera_us{0};
    std::int64_t receipt_monotonic_ns{0};
    std::int64_t receipt_system_utc_ns{0};
};

struct BlockTiming {
    std::uint64_t segment{0};
    bool new_segment{false};
    bool host_clock_step{false};
    std::int64_t first_session_us{0};
    std::int64_t last_session_us{0};
};

// Both input deltas come from pairs of nonnegative int64 clock readings.
// Compare without subtracting a positive monotonic delta from a negative
// UTC delta, which could overflow across a backward system adjustment.
inline bool host_receipt_step(std::int64_t monotonic_delta, std::int64_t utc_delta,
                              std::int64_t threshold_ns = 1'000'000) {
    if (utc_delta < 0) {
        const auto backwards = -utc_delta;
        return backwards > threshold_ns || monotonic_delta > threshold_ns - backwards;
    }
    return std::abs(utc_delta - monotonic_delta) > threshold_ns;
}

class SessionTimeline {
public:
    explicit SessionTimeline(std::int64_t host_step_threshold_ns = 1'000'000,
                             bool retain_observations = true)
        : host_step_threshold_ns_(host_step_threshold_ns), retain_observations_(retain_observations) {
        if (host_step_threshold_ns_ < 0) {
            throw std::invalid_argument("negative host step threshold");
        }
    }

    BlockTiming observe_block(std::uint64_t first_event_index, std::uint64_t count,
                              std::int64_t first_camera_us, std::int64_t last_camera_us,
                              std::int64_t receipt_monotonic_ns, std::int64_t receipt_system_utc_ns,
                              bool explicit_reset = false) {
        if (count == 0 || first_camera_us < 0 || last_camera_us < first_camera_us ||
            receipt_monotonic_ns < 0 || receipt_system_utc_ns < -1 ||
            (previous_receipt_monotonic_ns_ && receipt_monotonic_ns < *previous_receipt_monotonic_ns_)) {
            throw std::invalid_argument("invalid block timing");
        }

        bool host_step = false;
        if (previous_receipt_monotonic_ns_ && previous_receipt_system_utc_ns_ && receipt_system_utc_ns >= 0) {
            host_step = host_receipt_step(receipt_monotonic_ns - *previous_receipt_monotonic_ns_,
                receipt_system_utc_ns - *previous_receipt_system_utc_ns_, host_step_threshold_ns_);
            if (host_step && retain_observations_) {
                host_steps_.push_back(receipt_monotonic_ns);
            }
        }

        const bool reset = explicit_reset || segments_.empty() ||
                           (previous_last_camera_us_ && first_camera_us < *previous_last_camera_us_);
        if (reset) {
            std::int64_t session_origin = 0;
            if (!segments_.empty()) {
                const auto monotonic_gap = std::max<std::int64_t>(
                    0, (receipt_monotonic_ns - *previous_receipt_monotonic_ns_) / 1'000);
                session_origin = previous_last_session_us_ + monotonic_gap;
            }
            segments_.push_back({static_cast<std::uint64_t>(segments_.size()), first_camera_us,
                                 session_origin, receipt_monotonic_ns});
        }

        const auto &segment = segments_.back();
        const auto first_session = segment.session_origin_us + first_camera_us - segment.camera_origin_us;
        const auto last_session  = segment.session_origin_us + last_camera_us - segment.camera_origin_us;
        if (previous_last_session_us_ >= 0 && first_session < previous_last_session_us_) {
            throw std::logic_error("session timeline reversal");
        }

        if (retain_observations_) {
            receipts_.push_back({segment.id, first_event_index, count, last_camera_us,
                                 receipt_monotonic_ns, receipt_system_utc_ns});
        }
        previous_last_camera_us_ = last_camera_us;
        previous_last_session_us_ = last_session;
        previous_receipt_monotonic_ns_ = receipt_monotonic_ns;
        previous_receipt_system_utc_ns_ = receipt_system_utc_ns >= 0
            ? std::optional<std::int64_t>(receipt_system_utc_ns) : std::nullopt;
        return {segment.id, reset, host_step, first_session, last_session};
    }

    std::int64_t session_time_us(std::uint64_t segment_id, std::int64_t camera_us) const {
        if (segment_id >= segments_.size()) {
            throw std::out_of_range("unknown timing segment");
        }
        const auto &segment = segments_[segment_id];
        if (camera_us < segment.camera_origin_us) {
            throw std::invalid_argument("camera timestamp predates segment");
        }
        return segment.session_origin_us + camera_us - segment.camera_origin_us;
    }

    std::optional<std::int64_t> estimate_host_utc_ns(const ReceiptAnchor &receipt,
                                                      std::int64_t camera_us) const {
        if (camera_us < 0 || camera_us > receipt.last_camera_us || receipt.receipt_system_utc_ns < 0) {
            return std::nullopt;
        }
        const long double value = static_cast<long double>(receipt.receipt_system_utc_ns) +
                                  static_cast<long double>(camera_us - receipt.last_camera_us) * 1'000.0L;
        if (value < 0 || value > std::numeric_limits<std::int64_t>::max()) {
            return std::nullopt;
        }
        return static_cast<std::int64_t>(value);
    }

    const std::vector<TimingSegment> &segments() const { return segments_; }
    const std::vector<ReceiptAnchor> &receipts() const { return receipts_; }
    const std::vector<std::int64_t> &host_steps() const { return host_steps_; }

private:
    std::int64_t host_step_threshold_ns_;
    bool retain_observations_;
    std::vector<TimingSegment> segments_;
    std::vector<ReceiptAnchor> receipts_;
    std::vector<std::int64_t> host_steps_;
    std::optional<std::int64_t> previous_last_camera_us_;
    std::int64_t previous_last_session_us_{-1};
    std::optional<std::int64_t> previous_receipt_monotonic_ns_;
    std::optional<std::int64_t> previous_receipt_system_utc_ns_;
};

inline std::int64_t utc_ns(std::int64_t seconds, std::int64_t nanoseconds) {
    if (seconds < 0 || nanoseconds < 0 || nanoseconds >= kNsPerSecond ||
        seconds > (std::numeric_limits<std::int64_t>::max() - nanoseconds) / kNsPerSecond) {
        throw std::invalid_argument("invalid UTC seconds/nanoseconds");
    }
    return seconds * kNsPerSecond + nanoseconds;
}

} // namespace ebc::timing
