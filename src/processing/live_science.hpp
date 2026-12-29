#pragma once

#include "acquisition/ring_buffer.hpp"
#include "detection/spatiotemporal.hpp"
#include "recording/triggered_windows.hpp"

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
    struct Settings {
        detection::Profile detector;
        std::int64_t pre_us;
        std::int64_t post_us;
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
                        SegmentEndSink segment_end_sink = {}, ProfileBoundary profile_boundary = {})
        : ring_(history_us, maximum_ring_bytes),
          recorder_(ring_, recording::TriggerWindowConfiguration{
                               profile.bin_us, profile.bin_origin_us,
                               pre_trigger_us, post_trigger_us}),
          candidate_sink_(std::move(candidate_sink)),
          window_sink_(std::move(window_sink)),
          segment_begin_sink_(std::move(segment_begin_sink)),
          segment_end_sink_(std::move(segment_end_sink)),
          detector_(std::move(profile), [this](const detection::Candidate &candidate) {
              on_candidate(candidate);
          }, std::nullopt, [this, boundary = std::move(profile_boundary)](
              auto segment, auto camera_us, auto source, auto event_us) -> std::optional<detection::Profile> {
              if (!boundary) return std::nullopt;
              auto settings = boundary(segment, camera_us, source, event_us, serialized_end_us_);
              if (!settings) return std::nullopt;
              recorder_.configure_future_triggers({settings->detector.bin_us,
                  settings->detector.bin_origin_us, settings->pre_us, settings->post_us});
              return std::move(settings->detector);
          }) {}

    LiveSciencePipeline(const LiveSciencePipeline &) = delete;
    LiveSciencePipeline &operator=(const LiveSciencePipeline &) = delete;

    void consume(const acquisition::EventBlockRef &block) {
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
            detector_.flush();
            emit(recorder_.terminate_segment(
                segment_, observed_end_exclusive_us_,
                recording::WindowTermination::TimestampReset));
            end_segment();
            serialized_end_us_ = 0;
        }
        if (!have_segment_ || metadata.segment != segment_) {
            if (segment_begin_sink_) {
                segment_begin_sink_(block);
            }
        }

        segment_ = metadata.segment;
        have_segment_ = true;
        const bool retained = ring_.append(block);
        detector_.consume(block);
        observed_end_exclusive_us_ = exclusive_after(
            metadata.software_coverage_end_us);
        last_source_index_exclusive_ = block->end_event_index();
        emit(recorder_.complete_through(segment_, observed_end_exclusive_us_));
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
        if (have_segment_) {
            detector_.flush();
            emit(recorder_.terminate_segment(segment_, observed_end_exclusive_us_,
                                              reason));
            end_segment();
        }
        finished_ = true;
    }

    const detection::Metrics &detection_metrics() const noexcept {
        return detector_.metrics();
    }

    acquisition::RingMetrics ring_metrics() const { return ring_.metrics(); }

    std::uint64_t candidate_count() const noexcept { return candidate_count_; }
    // The rate controller samples on the same worker after detector consume.
    // Coalesce confirmed candidates until that sample so short flashes are
    // not missed between controller ticks.
    bool take_transient_inhibition() noexcept {
        return std::exchange(transient_since_sample_, false);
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
        transient_since_sample_ = true;
        // Arm scientific recovery before optional diagnostics. A logging/UI
        // sink failure must not prevent the unfiltered window from being pinned.
        recorder_.trigger(id, candidate.segment, candidate.last_us);
        if (candidate_sink_) {
            candidate_sink_(id, candidate);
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
    detection::SpatiotemporalDetector detector_;
    std::uint64_t segment_{0};
    std::int64_t observed_end_exclusive_us_{0};
    std::int64_t serialized_end_us_{0};
    std::uint64_t next_candidate_id_{1};
    std::uint64_t last_source_index_exclusive_{0};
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
