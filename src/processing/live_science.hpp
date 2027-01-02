#pragma once

#include "acquisition/ring_buffer.hpp"
#include "detection/spatiotemporal.hpp"
#include "detection/meteor_tracker.hpp"
#include "detection/lunar_flash.hpp"
#include "recording/triggered_windows.hpp"
#include "performance/overload.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <limits>
#include <stdexcept>
#include <utility>
#include <vector>

namespace ebc::processing {

// Single-worker coordinator for detection and full-sensor triggered recovery.
// Detection sees the immutable original block but can only contribute a time;
// the recorder always selects unfiltered events from the independent ring.
class LiveSciencePipeline final {
public:
    using CandidateSink = std::function<void(std::uint64_t,
                                             const detection::Candidate &)>;
    using WindowSink =
        std::function<void(recording::MaterializedTriggerWindow &&)>;
    using SegmentBeginSink =
        std::function<void(const acquisition::EventBlockRef &)>;
    using SegmentEndSink =
        std::function<void(std::uint64_t, std::uint64_t)>;
    using GapSink = std::function<void(const performance::DetectionGap &)>;
    using LunarSink = std::function<void(const detection::LunarFlash &)>;
    using MeteorSink = std::function<void(const detection::MeteorTrack &)>;
    struct WorkTimes {
        std::chrono::nanoseconds history{}, lunar_input{}, detector{}, lunar_confirmation{}, windows{};
    };

    struct Settings {
        detection::Profile detector;
        std::int64_t pre_us;
        std::int64_t post_us;
        bool meteor{false};
        std::optional<detection::LunarConfirmationConfig> lunar{};
        std::shared_ptr<const detection::HotPixelMask> hot_pixels{};
    };
    using ProfileBoundary = std::function<std::optional<Settings>(
        std::uint64_t, std::int64_t, std::uint64_t, std::int64_t, std::int64_t)>;

    LiveSciencePipeline(std::int64_t history_us, std::size_t maximum_ring_bytes,
                        detection::Profile profile,
                        std::int64_t pre_trigger_us,
                        std::int64_t post_trigger_us,
                        CandidateSink candidate_sink = {},
                        WindowSink window_sink = {},
                        SegmentBeginSink segment_begin_sink = {},
                        SegmentEndSink segment_end_sink = {}, ProfileBoundary profile_boundary = {},
                        bool meteor = false, MeteorSink meteor_sink = {}, GapSink gap_sink = {},
                        std::optional<detection::LunarConfirmationConfig> lunar = {}, LunarSink lunar_sink = {},
                        bool measure_work = false, std::shared_ptr<const detection::HotPixelMask> hot_pixels = {})
        : ring_(history_us, maximum_ring_bytes),
          recorder_(ring_, recording::TriggerWindowConfiguration{
                               profile.bin_us, profile.bin_origin_us,
                               pre_trigger_us, post_trigger_us}),
          candidate_sink_(std::move(candidate_sink)),
          window_sink_(std::move(window_sink)),
          segment_begin_sink_(std::move(segment_begin_sink)),
          segment_end_sink_(std::move(segment_end_sink)),
          meteor_sink_(std::move(meteor_sink)), gap_sink_(std::move(gap_sink)),
          lunar_sink_(std::move(lunar_sink)), measure_work_(measure_work),
          tracker_(meteor_config_, [this](const auto &track) {
              if (track.confirmed && meteor_sink_) meteor_sink_(track);
          }),
          meteor_enabled_(meteor), stream_windows_(meteor), pre_trigger_us_(pre_trigger_us),
          detector_(std::move(profile), [this](const detection::Candidate &candidate) {
              on_candidate(candidate);
          }, std::nullopt, [this, boundary = std::move(profile_boundary)](
              auto segment, auto camera_us, auto source, auto event_us) -> std::optional<detection::Profile> {
              if (!boundary) return std::nullopt;
              auto settings = boundary(segment, camera_us, source, event_us, serialized_end_us_);
              if (!settings) return std::nullopt;
              if (meteor_enabled_) tracker_.flush(detection::TrackTermination::ProfileChange);
              meteor_enabled_ = settings->meteor;
              configure_lunar(settings->lunar);
              detector_.set_hot_pixels(settings->hot_pixels);
              if (lunar_) lunar_->set_hot_pixels(settings->hot_pixels);
              stream_windows_ |= meteor_enabled_;
              pre_trigger_us_ = settings->pre_us;
              recorder_.configure_future_triggers({settings->detector.bin_us,
                  settings->detector.bin_origin_us, settings->pre_us, settings->post_us});
              return std::move(settings->detector);
          }, [this](auto segment, auto bin, auto end) { on_bin(segment, bin, end); }) {
        configure_lunar(lunar);
        detector_.set_hot_pixels(hot_pixels);
        if (lunar_) lunar_->set_hot_pixels(std::move(hot_pixels));
    }

    LiveSciencePipeline(const LiveSciencePipeline &) = delete;
    LiveSciencePipeline &operator=(const LiveSciencePipeline &) = delete;

    void consume(const acquisition::EventBlockRef &block, bool skip_detection = false) {
        if (finished_ || !block) {
            throw std::logic_error(finished_ ? "science pipeline is finished" :
                                                "null science block");
        }
        const auto &metadata = block->metadata();
        if (have_segment_ && metadata.segment != segment_) {
            if (metadata.segment < segment_) {
                throw std::invalid_argument("science timing segment moved backwards");
            }
            // Finalize the old detector bin while its ring history is still
            // resident. Appending a new segment intentionally evicts that data.
            flush_detection_gap();
            detector_.flush();
            if (lunar_) lunar_->flush();
            tracker_.flush(detection::TrackTermination::SegmentEnd);
            emit(recorder_.complete_through(segment_, observed_end_exclusive_us_));
            emit(recorder_.terminate_segment(
                segment_, observed_end_exclusive_us_,
                recording::WindowTermination::TimestampReset));
            end_segment();
            serialized_end_us_ = 0;
            finalized_bin_end_us_ = 0;
        } else if (have_segment_ && meteor_enabled_ &&
                   (metadata.first_event_index != last_source_index_exclusive_ ||
                    metadata.sequence != last_sequence_ + 1)) {
            tracker_.flush(detection::TrackTermination::InputGap);
        }
        if (!have_segment_ || metadata.segment != segment_) {
            if (segment_begin_sink_) {
                segment_begin_sink_(block);
            }
        }

        segment_ = metadata.segment;
        have_segment_ = true;
        const bool retained = timed(work_times_.history, [&] { return ring_.append(block); });
        if (skip_detection || continuous_fallback_) {
            if (lunar_) lunar_->flush();
            if (!pending_detection_gap_ && meteor_enabled_)
                tracker_.flush(detection::TrackTermination::InputGap);
            record_detection_skip(block);
        } else {
            flush_detection_gap();
            current_block_ = block;
            if (lunar_) timed(work_times_.lunar_input, [&] { lunar_->consume(block, true); });
            try {
                timed(work_times_.detector, [&] { detector_.consume(block); });
            } catch (...) {
                current_block_.reset();
                if (lunar_) lunar_->flush();
                throw;
            }
            current_block_.reset();
            if (lunar_) {
                lunar_inhibition_ |= lunar_->detection_active();
                timed(work_times_.lunar_confirmation, [&] { lunar_->settle(); });
            }
        }
        observed_end_exclusive_us_ = exclusive_after(metadata.software_coverage_end_us);
        // A decoder may deliver more events at the same timestamp in its
        // next callback. Only a later watermark seals a boundary timestamp.
        const auto watermark_exclusive = metadata.software_coverage_end_us;
        last_source_index_exclusive_ = block->end_event_index();
        last_sequence_ = metadata.sequence;
        timed(work_times_.windows, [&] {
            if (stream_windows_) {
                const auto bin_us = detector_.profile().bin_us;
                const auto rounded_pre = pre_trigger_us_ == 0 ? 0 :
                    (1 + (pre_trigger_us_ - 1) / bin_us) * bin_us;
                const auto lookback = rounded_pre + bin_us *
                    (meteor_enabled_ ? meteor_config_.maximum_confirmation_bins + 1 : 1);
                const auto safe_end = std::max<std::int64_t>(0, finalized_bin_end_us_ - lookback);
                emit(recorder_.stream_through(segment_, watermark_exclusive, safe_end));
            } else {
                emit(recorder_.complete_through(segment_, watermark_exclusive));
            }
        });
        if (!retained) {
            ++ring_rejected_blocks_seen_;
        }
    }

    void finish(recording::WindowTermination reason =
                    recording::WindowTermination::ObservationStop) {
        if (finished_) {
            return;
        }
        if (reason == recording::WindowTermination::Complete) {
            throw std::invalid_argument("finish requires a terminal reason");
        }
        flush_detection_gap();
        if (have_segment_) {
            detector_.flush();
            if (lunar_) lunar_->flush();
            tracker_.flush();
            emit(recorder_.complete_through(segment_, observed_end_exclusive_us_));
            emit(recorder_.terminate_segment(segment_, observed_end_exclusive_us_,
                                              reason));
            end_segment();
        }
        finished_ = true;
    }

    void enable_continuous_fallback() {
        if (continuous_fallback_) return;
        // Keep the timing segment open. Finish already selected event slices
        // before the caller begins copying whole subsequent source blocks.
        if (have_segment_) {
            detector_.flush();
            if (lunar_) lunar_->flush();
            tracker_.flush(detection::TrackTermination::InputGap);
            emit(recorder_.terminate_segment(segment_, observed_end_exclusive_us_,
                                              recording::WindowTermination::OverloadFallback));
        }
        continuous_fallback_ = true;
    }

    WorkTimes work_times() const noexcept { return work_times_; }

    std::uint64_t skipped_detection_bins() const noexcept { return skipped_detection_bins_; }

    const detection::Metrics &detection_metrics() const noexcept {
        return detector_.metrics();
    }

    acquisition::RingMetrics ring_metrics() const { return ring_.metrics(); }
    std::vector<acquisition::LossInterval> take_ring_losses() { return ring_.take_loss_intervals(); }
    std::uint64_t unlogged_ring_losses() const { return ring_.unlogged_loss_intervals(); }

    std::uint64_t candidate_count() const noexcept { return candidate_count_; }
    std::uint64_t lunar_confirmed() const noexcept { return lunar_confirmed_; }
    std::uint64_t lunar_truncated() const noexcept { return lunar_truncated_; }
    std::uint64_t lunar_history_budget_evictions() const noexcept {
        return lunar_history_budget_evictions_ + (lunar_ ? lunar_->metrics().history_budget_evictions : 0);
    }
    std::uint64_t lunar_pending_budget_rejections() const noexcept {
        return lunar_pending_budget_rejections_ + (lunar_ ? lunar_->metrics().pending_budget_rejections : 0);
    }
    // The rate controller samples on the same worker after detector consume.
    // Coalesce confirmed candidates until that sample so short flashes are
    // not missed between controller ticks.
    bool take_transient_inhibition() noexcept {
        const auto recent = std::exchange(transient_since_sample_, false);
        const auto lunar_recent = std::exchange(lunar_inhibition_, false);
        return recent || lunar_recent || (lunar_ && lunar_->detection_active());
    }
    std::uint64_t completed_window_count() const noexcept {
        return completed_window_count_;
    }
    std::uint64_t completed_event_count() const noexcept {
        return completed_event_count_;
    }
    std::uint64_t incomplete_window_count() const noexcept {
        return incomplete_window_count_;
    }
    std::uint64_t ring_rejected_blocks_seen() const noexcept {
        return ring_rejected_blocks_seen_;
    }

private:
    template <typename F>
    auto timed(std::chrono::nanoseconds &total, F action) -> decltype(action()) {
        if (!measure_work_) return action();
        struct Sample {
            std::chrono::nanoseconds &total;
            std::chrono::steady_clock::time_point started{std::chrono::steady_clock::now()};
            ~Sample() { total += std::chrono::steady_clock::now() - started; }
        } sample{total};
        return action();
    }

    void configure_lunar(const std::optional<detection::LunarConfirmationConfig> &configuration) {
        if (!configuration) {
            if (lunar_) {
                lunar_->flush();
                lunar_history_budget_evictions_ += lunar_->metrics().history_budget_evictions;
                lunar_pending_budget_rejections_ += lunar_->metrics().pending_budget_rejections;
                lunar_.reset();
            }
            return;
        }
        if (lunar_) lunar_->configure(*configuration);
        else {
            lunar_.emplace(*configuration, [this](const auto &flash) {
                lunar_confirmed_ += flash.confirmed;
                lunar_truncated_ += flash.coverage_truncated;
                if (lunar_sink_) lunar_sink_(flash);
            });
            if (current_block_) lunar_->consume(current_block_, true);
        }
    }

    void record_detection_skip(const acquisition::EventBlockRef &block) {
        const auto range = detector_.skip(block);
        const auto &metadata = block->metadata();
        if (pending_detection_gap_ &&
            (pending_detection_gap_->segment != metadata.segment ||
             pending_detection_gap_->end_source != metadata.first_event_index ||
             (range && range->first > pending_detection_gap_->end_us))) {
            flush_detection_gap();
        }
        if (range) {
            const auto count = static_cast<std::uint64_t>(
                (range->second - range->first) / detector_.profile().bin_us);
            skipped_detection_bins_ += count;
            if (!pending_detection_gap_) {
                pending_detection_gap_ = performance::DetectionGap{metadata.segment,
                    range->first, range->second, metadata.first_event_index,
                    block->end_event_index(), count};
            } else {
                pending_detection_gap_->end_us = range->second;
                pending_detection_gap_->bins += count;
            }
        }
        if (pending_detection_gap_)
            pending_detection_gap_->end_source = block->end_event_index();
    }

    void flush_detection_gap() {
        if (!pending_detection_gap_) return;
        if (gap_sink_) gap_sink_(*pending_detection_gap_);
        pending_detection_gap_.reset();
    }

    static std::int64_t exclusive_after(std::int64_t inclusive) {
        if (inclusive < 0 || inclusive == std::numeric_limits<std::int64_t>::max()) {
            throw std::overflow_error("invalid science coverage endpoint");
        }
        return inclusive + 1;
    }

    void on_candidate(const detection::Candidate &candidate) {
        if (candidate.segment != segment_ && have_segment_) {
            throw std::logic_error("detector candidate segment mismatch");
        }
        if (next_candidate_id_ == std::numeric_limits<std::uint64_t>::max()) {
            throw std::overflow_error("detection candidate id overflow");
        }
        const auto id = next_candidate_id_++;
        ++candidate_count_;
        if (meteor_enabled_) {
            if (meteor_candidates_.size() >= meteor_config_.maximum_candidates_per_bin)
                throw std::overflow_error("meteor candidate budget exceeded");
            meteor_candidates_.push_back(candidate);
            if (candidate_sink_) candidate_sink_(id, candidate);
            return;
        }
        transient_since_sample_ = true;
        // Arm scientific recovery before optional diagnostics. A logging/UI
        // sink failure must not prevent the unfiltered window from being pinned.
        recorder_.trigger(id, candidate.segment, candidate.last_us, serialized_end_us_);
        if (lunar_ && lunar_->seed(candidate, id)) lunar_inhibition_ = true;
        if (candidate_sink_) {
            candidate_sink_(id, candidate);
        }
    }

    void on_bin(std::uint64_t segment, std::int64_t bin, std::int64_t end) {
        finalized_bin_end_us_ = end;
        if (!meteor_enabled_) return;
        auto candidates = std::move(meteor_candidates_);
        meteor_candidates_.clear();
        for (const auto &update : tracker_.update(segment, bin, candidates)) {
            transient_since_sample_ = true;
            const auto &track = update.track;
            recorder_.extend_track(detection::meteor_window_contributor(track.id), segment,
                update.recording_start_us,
                track.last_camera_us, serialized_end_us_);
            if (meteor_sink_) meteor_sink_(track);
        }
    }

    void emit(std::vector<recording::MaterializedTriggerWindow> windows) {
        for (auto &window : windows) {
            serialized_end_us_ = std::max(serialized_end_us_, window.available_end_camera_us_exclusive);
            ++completed_window_count_;
            completed_event_count_ += window.event_count();
            if (!window.software_coverage_complete) {
                ++incomplete_window_count_;
            }
            if (window_sink_) {
                window_sink_(std::move(window));
            }
        }
    }

    void end_segment() {
        if (segment_end_sink_) {
            segment_end_sink_(segment_, last_source_index_exclusive_);
        }
    }

    acquisition::UnfilteredRingBuffer ring_;
    recording::TriggeredWindowRecorder recorder_;
    CandidateSink candidate_sink_;
    WindowSink window_sink_;
    SegmentBeginSink segment_begin_sink_;
    SegmentEndSink segment_end_sink_;
    MeteorSink meteor_sink_;
    GapSink gap_sink_;
    LunarSink lunar_sink_;
    const bool measure_work_;
    WorkTimes work_times_;
    std::optional<detection::LunarFlashConfirmer> lunar_;
    acquisition::EventBlockRef current_block_;
    bool lunar_inhibition_{false};
    std::uint64_t lunar_confirmed_{0};
    std::uint64_t lunar_truncated_{0};
    std::uint64_t lunar_history_budget_evictions_{0};
    std::uint64_t lunar_pending_budget_rejections_{0};
    std::optional<performance::DetectionGap> pending_detection_gap_;
    std::uint64_t skipped_detection_bins_{0};
    bool continuous_fallback_{false};
    detection::MeteorTrackerConfig meteor_config_;
    detection::MeteorTracker tracker_;
    std::vector<detection::Candidate> meteor_candidates_;
    bool meteor_enabled_{false};
    bool stream_windows_{false};
    std::int64_t pre_trigger_us_{0};
    detection::SpatiotemporalDetector detector_;
    std::uint64_t segment_{0};
    std::int64_t observed_end_exclusive_us_{0};
    std::int64_t serialized_end_us_{0};
    std::int64_t finalized_bin_end_us_{0};
    std::uint64_t next_candidate_id_{1};
    std::uint64_t last_source_index_exclusive_{0};
    std::uint64_t last_sequence_{0};
    std::uint64_t candidate_count_{0};
    std::uint64_t completed_window_count_{0};
    std::uint64_t completed_event_count_{0};
    std::uint64_t incomplete_window_count_{0};
    std::uint64_t ring_rejected_blocks_seen_{0};
    bool have_segment_{false};
    bool finished_{false};
    bool transient_since_sample_{false};
};

} // namespace ebc::processing
