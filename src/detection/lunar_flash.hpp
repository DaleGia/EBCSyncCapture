#pragma once

#include "detection/spatiotemporal.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <functional>
#include <limits>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace ebc::detection {

struct LunarConfirmationConfig {
    std::vector<std::int64_t> integration_windows_us{500, 2'000, 10'000, 20'000};
    std::int32_t radius_px{5};
    std::size_t minimum_on_events{6};
    std::size_t minimum_unique_on_pixels{3};
    std::int64_t off_support_us{40'000};
    std::size_t minimum_off_events{1};
    bool require_off_support{true};
    std::int64_t duplicate_time_us{20'000};
    std::size_t maximum_history_events{2'000'000};
    std::size_t maximum_pending_candidates{1'024};
};

struct LunarFlash {
    std::uint64_t id{0};
    std::uint64_t segment{0};
    std::int64_t initial_trigger_us{0};
    std::int64_t confirmation_us{0};
    std::int64_t onset_us{0};
    std::int64_t last_us{0};
    std::uint64_t first_source_index{0};
    double centroid_x{0.0};
    double centroid_y{0.0};
    std::size_t on_events{0};
    std::size_t off_events{0};
    std::size_t unique_pixels{0};
    std::size_t unique_on_pixels{0};
    std::int64_t integration_window_us{0};
    std::vector<std::size_t> on_counts_by_window;
    double score{0.0};
    std::string profile_id;
    std::uint64_t profile_revision{0};
    bool confirmed{false};
    bool coverage_truncated{false};
};

struct LunarMetrics {
    std::uint64_t seeds{0};
    std::uint64_t accepted_seeds{0};
    std::uint64_t rejected_seeds{0};
    std::uint64_t merged_seeds{0};
    std::uint64_t confirmed{0};
    std::uint64_t unconfirmed{0};
    std::uint64_t input_gaps{0};
};

// Retrospectively evaluates spatial detector seeds against the original event
// stream and waits for later OFF support. It is a confirmation layer only: the
// initial seed timestamp remains the recording trigger and latency reference.
class LunarFlashConfirmer final {
public:
    using Sink = std::function<void(const LunarFlash &)>;

    explicit LunarFlashConfirmer(LunarConfirmationConfig configuration,
                                 Sink sink = {})
        : configuration_(std::move(configuration)), sink_(std::move(sink)) {
        validate();
    }

    void consume(const acquisition::EventBlockRef &block) {
        if (!block) {
            throw std::invalid_argument("null lunar-confirmation event block");
        }
        const auto &metadata = block->metadata();
        if (have_block_) {
            if (metadata.segment < segment_ ||
                (metadata.segment == segment_ &&
                 (metadata.sequence <= previous_sequence_ ||
                  metadata.first_event_index < previous_source_end_))) {
                throw std::invalid_argument("out-of-order lunar-confirmation block");
            }
            if (metadata.segment != segment_) {
                finalize_segment(exclusive_end(previous_coverage_end_), true);
                history_.clear();
                if (metadata.first_event_index != previous_source_end_) {
                    ++metrics_.input_gaps;
                    last_gap_end_us_ = metadata.software_coverage_begin_us;
                } else {
                    last_gap_end_us_.reset();
                }
            } else if (metadata.sequence != previous_sequence_ + 1 ||
                       metadata.first_event_index != previous_source_end_ ||
                       metadata.software_coverage_begin_us >
                           exclusive_end(previous_coverage_end_)) {
                ++metrics_.input_gaps;
                last_gap_end_us_ = metadata.software_coverage_begin_us;
                for (auto &pending : pending_) pending.coverage_truncated = true;
            }
        }
        if (!have_block_ || metadata.segment != segment_) {
            segment_ = metadata.segment;
            segment_coverage_begin_ = metadata.software_coverage_begin_us;
        }
        have_block_ = true;
        previous_sequence_ = metadata.sequence;
        previous_source_end_ = block->end_event_index();
        previous_coverage_end_ = metadata.software_coverage_end_us;

        for (std::size_t index = 0; index < block->events().size(); ++index) {
            const auto &event = block->events()[index];
            history_.push_back({event, metadata.first_event_index + index});
            if (history_.size() > configuration_.maximum_history_events) {
                throw std::overflow_error("lunar confirmation history budget exceeded");
            }
        }
        finalize_ready(exclusive_end(metadata.software_coverage_end_us));
        prune_history(exclusive_end(metadata.software_coverage_end_us));
    }

    std::optional<std::uint64_t> seed(const Candidate &candidate) {
        ++metrics_.seeds;
        if (!have_block_ || candidate.segment != segment_ ||
            candidate.last_us > previous_coverage_end_ || candidate.onset_us < 0 ||
            !std::isfinite(candidate.centroid_x) ||
            !std::isfinite(candidate.centroid_y)) {
            ++metrics_.rejected_seeds;
            return std::nullopt;
        }

        for (auto &pending : pending_) {
            const auto dx = pending.seed_x - candidate.centroid_x;
            const auto dy = pending.seed_y - candidate.centroid_y;
            const auto time_distance = pending.trigger_us >= candidate.last_us
                                           ? pending.trigger_us - candidate.last_us
                                           : candidate.last_us - pending.trigger_us;
            if (pending.segment == candidate.segment &&
                time_distance <=
                    configuration_.duplicate_time_us &&
                dx * dx + dy * dy <=
                    configuration_.radius_px * configuration_.radius_px) {
                pending.deadline_us_exclusive = std::max(
                    pending.deadline_us_exclusive,
                    checked_add(candidate.last_us,
                                checked_add(configuration_.off_support_us, 1)));
                pending.coverage_truncated =
                    pending.coverage_truncated || candidate.segment_edge_truncated;
                ++metrics_.merged_seeds;
                finalize_ready(exclusive_end(previous_coverage_end_));
                return pending.id;
            }
        }

        Pending pending;
        if (next_id_ == std::numeric_limits<std::uint64_t>::max()) {
            throw std::overflow_error("lunar candidate id overflow");
        }
        pending.id = next_id_++;
        pending.segment = candidate.segment;
        pending.trigger_us = candidate.last_us;
        pending.seed_x = candidate.centroid_x;
        pending.seed_y = candidate.centroid_y;
        pending.profile_id = candidate.profile_id;
        pending.profile_revision = candidate.profile_revision;
        pending.coverage_truncated = candidate.segment_edge_truncated;
        pending.deadline_us_exclusive = checked_add(
            pending.trigger_us, checked_add(configuration_.off_support_us, 1));

        const auto counts = window_counts(pending);
        pending.on_counts_by_window = counts.counts;
        pending.selected_window = counts.selected_window;
        pending.window_begin_us = counts.window_begin_us;
        pending.coverage_truncated = pending.coverage_truncated ||
                                     counts.window_begin_us < segment_coverage_begin_ ||
                                     (last_gap_end_us_ &&
                                      counts.window_begin_us <= *last_gap_end_us_);
        if (pending.selected_window == 0) {
            ++metrics_.rejected_seeds;
            return std::nullopt;
        }
        if (pending_.size() >= configuration_.maximum_pending_candidates) {
            throw std::overflow_error("lunar pending-candidate budget exceeded");
        }
        const auto id = pending.id;
        pending_.push_back(std::move(pending));
        ++metrics_.accepted_seeds;
        finalize_ready(exclusive_end(previous_coverage_end_));
        return id;
    }

    void flush(bool coverage_truncated = true) {
        if (have_block_) {
            finalize_segment(exclusive_end(previous_coverage_end_), coverage_truncated);
        }
    }

    bool detection_active() const noexcept { return !pending_.empty(); }
    const LunarMetrics &metrics() const noexcept { return metrics_; }

private:
    struct HistoricalEvent {
        acquisition::Event event;
        std::uint64_t source_index;
    };

    struct Pending {
        std::uint64_t id{0};
        std::uint64_t segment{0};
        std::int64_t trigger_us{0};
        std::int64_t deadline_us_exclusive{0};
        std::int64_t window_begin_us{0};
        std::int64_t selected_window{0};
        double seed_x{0.0};
        double seed_y{0.0};
        std::vector<std::size_t> on_counts_by_window;
        std::string profile_id;
        std::uint64_t profile_revision{0};
        bool coverage_truncated{false};
    };

    struct WindowCounts {
        std::vector<std::size_t> counts;
        std::int64_t selected_window{0};
        std::int64_t window_begin_us{0};
    };

    void validate() {
        if (configuration_.integration_windows_us.empty() ||
            !std::is_sorted(configuration_.integration_windows_us.begin(),
                            configuration_.integration_windows_us.end()) ||
            std::adjacent_find(configuration_.integration_windows_us.begin(),
                               configuration_.integration_windows_us.end()) !=
                configuration_.integration_windows_us.end() ||
            configuration_.integration_windows_us.front() <= 0 ||
            configuration_.radius_px < 1 || configuration_.radius_px > 64 ||
            configuration_.minimum_on_events < 1 ||
            configuration_.minimum_unique_on_pixels < 1 ||
            configuration_.off_support_us < 0 ||
            configuration_.off_support_us > 60'000'000 ||
            configuration_.duplicate_time_us < 0 ||
            configuration_.duplicate_time_us > 60'000'000 ||
            configuration_.integration_windows_us.back() > 60'000'000 ||
            configuration_.maximum_history_events < 1 ||
            configuration_.maximum_pending_candidates < 1) {
            throw std::invalid_argument("invalid lunar confirmation configuration");
        }
    }

    static std::int64_t checked_add(std::int64_t left, std::int64_t right) {
        if (right < 0 || left > std::numeric_limits<std::int64_t>::max() - right) {
            throw std::overflow_error("lunar confirmation timestamp overflow");
        }
        return left + right;
    }

    static std::int64_t exclusive_end(std::int64_t inclusive) {
        return checked_add(inclusive, 1);
    }

    bool spatial_match(const HistoricalEvent &item, double x, double y) const {
        const auto dx = static_cast<double>(item.event.x) - x;
        const auto dy = static_cast<double>(item.event.y) - y;
        return dx * dx + dy * dy <=
               configuration_.radius_px * configuration_.radius_px;
    }

    WindowCounts window_counts(const Pending &pending) const {
        WindowCounts result;
        for (const auto window : configuration_.integration_windows_us) {
            const auto begin = std::max<std::int64_t>(0, pending.trigger_us - window + 1);
            std::size_t count = 0;
            std::set<std::pair<std::uint16_t, std::uint16_t>> pixels;
            for (const auto &item : history_) {
                if (item.event.camera_us >= begin &&
                    item.event.camera_us <= pending.trigger_us &&
                    item.event.polarity == 1 &&
                    spatial_match(item, pending.seed_x, pending.seed_y)) {
                    ++count;
                    pixels.emplace(item.event.x, item.event.y);
                }
            }
            result.counts.push_back(count);
            if (result.selected_window == 0 &&
                count >= configuration_.minimum_on_events &&
                pixels.size() >= configuration_.minimum_unique_on_pixels) {
                result.selected_window = window;
                result.window_begin_us = begin;
            }
        }
        return result;
    }

    void finalize_ready(std::int64_t coverage_end_exclusive) {
        for (auto iterator = pending_.begin(); iterator != pending_.end();) {
            if (iterator->deadline_us_exclusive <= coverage_end_exclusive) {
                emit(*iterator, coverage_end_exclusive, false);
                iterator = pending_.erase(iterator);
            } else {
                ++iterator;
            }
        }
    }

    void finalize_segment(std::int64_t coverage_end_exclusive, bool truncated) {
        for (const auto &pending : pending_) {
            emit(pending, coverage_end_exclusive, truncated);
        }
        pending_.clear();
    }

    void emit(const Pending &pending, std::int64_t coverage_end_exclusive,
              bool forced_truncation) {
        LunarFlash flash;
        flash.id = pending.id;
        flash.segment = pending.segment;
        flash.initial_trigger_us = pending.trigger_us;
        flash.confirmation_us = std::min(pending.deadline_us_exclusive,
                                         coverage_end_exclusive) - 1;
        flash.profile_id = pending.profile_id;
        flash.profile_revision = pending.profile_revision;
        flash.integration_window_us = pending.selected_window;
        flash.on_counts_by_window = pending.on_counts_by_window;
        flash.coverage_truncated = pending.coverage_truncated || forced_truncation ||
                                   coverage_end_exclusive <
                                       pending.deadline_us_exclusive;

        long double x_sum = 0.0;
        long double y_sum = 0.0;
        std::set<std::pair<std::uint16_t, std::uint16_t>> pixels;
        std::set<std::pair<std::uint16_t, std::uint16_t>> on_pixels;
        flash.onset_us = std::numeric_limits<std::int64_t>::max();
        flash.first_source_index = std::numeric_limits<std::uint64_t>::max();
        const auto available_end = std::min(pending.deadline_us_exclusive,
                                            coverage_end_exclusive);
        for (const auto &item : history_) {
            if (item.event.camera_us < pending.window_begin_us ||
                item.event.camera_us >= available_end ||
                !spatial_match(item, pending.seed_x, pending.seed_y)) {
                continue;
            }
            if (item.event.polarity == 0 &&
                item.event.camera_us < pending.trigger_us) {
                continue;
            }
            if (item.event.polarity == 1) {
                ++flash.on_events;
                x_sum += item.event.x;
                y_sum += item.event.y;
                flash.onset_us = std::min(flash.onset_us, item.event.camera_us);
                on_pixels.emplace(item.event.x, item.event.y);
            } else if (item.event.camera_us >= pending.trigger_us) {
                ++flash.off_events;
            }
            pixels.emplace(item.event.x, item.event.y);
            flash.last_us = std::max(flash.last_us, item.event.camera_us);
            flash.first_source_index =
                std::min(flash.first_source_index, item.source_index);
        }
        flash.unique_pixels = pixels.size();
        flash.unique_on_pixels = on_pixels.size();
        if (flash.on_events > 0) {
            flash.centroid_x = static_cast<double>(x_sum / flash.on_events);
            flash.centroid_y = static_cast<double>(y_sum / flash.on_events);
        } else {
            flash.onset_us = pending.trigger_us;
            flash.first_source_index = 0;
            flash.centroid_x = pending.seed_x;
            flash.centroid_y = pending.seed_y;
        }
        flash.score = static_cast<double>(flash.on_events) +
                      0.5 * static_cast<double>(flash.off_events);
        flash.confirmed = !flash.coverage_truncated &&
                          flash.on_events >= configuration_.minimum_on_events &&
                          flash.unique_on_pixels >=
                              configuration_.minimum_unique_on_pixels &&
                          (!configuration_.require_off_support ||
                           flash.off_events >= configuration_.minimum_off_events);
        flash.confirmed ? ++metrics_.confirmed : ++metrics_.unconfirmed;
        if (sink_) sink_(flash);
    }

    void prune_history(std::int64_t coverage_end_exclusive) {
        const auto retention = checked_add(
            configuration_.integration_windows_us.back(),
            checked_add(configuration_.off_support_us,
                        checked_add(configuration_.duplicate_time_us, 1)));
        const auto cutoff = coverage_end_exclusive > retention
                                ? coverage_end_exclusive - retention
                                : 0;
        while (!history_.empty() && history_.front().event.camera_us < cutoff) {
            history_.pop_front();
        }
    }

    LunarConfirmationConfig configuration_;
    Sink sink_;
    std::deque<HistoricalEvent> history_;
    std::vector<Pending> pending_;
    LunarMetrics metrics_;
    std::uint64_t next_id_{1};
    std::uint64_t segment_{0};
    std::uint64_t previous_sequence_{0};
    std::uint64_t previous_source_end_{0};
    std::int64_t segment_coverage_begin_{0};
    std::int64_t previous_coverage_end_{0};
    bool have_block_{false};
    std::optional<std::int64_t> last_gap_end_us_;
};

} // namespace ebc::detection
