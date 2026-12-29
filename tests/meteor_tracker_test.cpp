#include "detection/meteor_tracker.hpp"
#include "recording/triggered_windows.hpp"

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <stdexcept>
#include <vector>

using ebc::detection::Candidate;
using ebc::detection::MeteorTrack;
using ebc::detection::MeteorTracker;
using ebc::detection::MeteorTrackerConfig;
using ebc::detection::TrackTermination;
using ebc::acquisition::BlockMetadata;
using ebc::acquisition::Event;
using ebc::acquisition::EventBlock;
using ebc::acquisition::UnfilteredRingBuffer;
using ebc::recording::TriggerWindowConfiguration;
using ebc::recording::TriggeredWindowRecorder;

namespace {

void require(bool condition, const char *message) {
    if (!condition) throw std::runtime_error(message);
}

Candidate point(std::int64_t bin, double x, double y, std::uint64_t segment = 0) {
    Candidate value;
    value.segment = segment;
    value.bin_number = bin;
    value.bin_begin_us = bin * 10'000;
    value.bin_end_us = value.bin_begin_us + 10'000;
    value.onset_us = value.bin_begin_us + 1'000;
    value.last_us = value.bin_begin_us + 5'000;
    value.centroid_x = x;
    value.centroid_y = y;
    value.supported_events = 10;
    value.unique_pixels = 5;
    value.profile_id = "meteor";
    value.profile_revision = 4;
    return value;
}

std::shared_ptr<const EventBlock> event_block(std::uint64_t sequence,
                                              std::uint64_t source) {
    const auto begin = static_cast<std::int64_t>(sequence) * 10'000;
    return std::make_shared<const EventBlock>(
        BlockMetadata{0, sequence, source, begin, begin + 9'999,
                      2'000'000 + static_cast<std::int64_t>(sequence), 32, 24},
        std::vector<Event>{{begin + 1'000, 0, 0, 0},
                           {begin + 5'000, 31, 23, 1}});
}

MeteorTrackerConfig config() {
    MeteorTrackerConfig value;
    value.association_gate_px = 3.0;
    value.maximum_gap_bins = 2;
    value.minimum_observations = 3;
    value.minimum_speed_px_per_s = 20.0;
    value.maximum_speed_px_per_s = 10'000.0;
    value.maximum_rms_residual_px = 0.5;
    value.fit_history = 8;
    value.maximum_tracks = 16;
    return value;
}

} // namespace

int main() {
    std::vector<MeteorTrack> terminated;
    MeteorTracker tracker(config(), [&](const MeteorTrack &track) {
        terminated.push_back(track);
    });
    require(tracker.update(0, 0, {point(0, 1, 2)}).empty() &&
                tracker.update(0, 1, {point(1, 2, 2)}).empty(),
            "meteor needs multiple consistent observations");
    auto slow = tracker.update(0, 2, {point(2, 3, 2)});
    require(slow.size() == 1 && slow[0].track.confirmed &&
                std::abs(slow[0].track.velocity_x_px_per_s - 100.0) < 1e-9 &&
                std::abs(slow[0].track.velocity_y_px_per_s) < 1e-9 &&
                slow[0].track.rms_residual_px < 1e-9 &&
                slow[0].recording_trigger_us == 25'000 &&
                slow[0].recording_trigger_id >= (std::uint64_t{1} << 63),
            "slow linear meteor yields an exact fit and namespaced recording extension");
    auto after_gap = tracker.update(0, 4, {point(4, 5, 2)});
    require(after_gap.size() == 1 && after_gap[0].track.id == slow[0].track.id &&
                after_gap[0].track.observations == 4 &&
                after_gap[0].recording_start_us == 25'000,
            "short interruption retains identity and extends coverage from the prior observation");

    // Two targets cross without exchanging identities because association uses
    // constant-velocity predictions rather than nearest previous positions.
    MeteorTracker crossing(config());
    crossing.update(0, 0, {point(0, 0, 10), point(0, 10, 10)});
    crossing.update(0, 1, {point(1, 2, 10), point(1, 8, 10)});
    auto cross2 = crossing.update(0, 2, {point(2, 4, 10), point(2, 6, 10)});
    auto cross3 = crossing.update(0, 3, {point(3, 6, 10), point(3, 4, 10)});
    require(cross2.size() == 2 && cross3.size() == 2 &&
                cross3[0].track.velocity_x_px_per_s > 0 &&
                cross3[1].track.velocity_x_px_per_s < 0 &&
                cross3[0].track.rms_residual_px < 1e-9 &&
                cross3[1].track.rms_residual_px < 1e-9,
            "crossing tracks preserve opposite velocity identities");

    // Stationary flashes and repeated hot pixels never satisfy the velocity
    // requirement, though their bounded provisional tracks remain auditable.
    MeteorTracker stationary(config());
    stationary.update(0, 0, {point(0, 8, 8)});
    stationary.update(0, 1, {point(1, 8, 8)});
    require(stationary.update(0, 2, {point(2, 8, 8)}).empty() &&
                stationary.metrics().rejected_stationary_updates == 1,
            "stationary flash or hot pixel is not a meteor track");

    // A long interruption emits a terminated summary before a new provisional
    // track is allocated for the later point.
    tracker.update(0, 8, {point(8, 9, 2)});
    require(!terminated.empty() && terminated.back().confirmed &&
                terminated.back().termination == TrackTermination::Gap &&
                terminated.back().first_camera_us == 5'000 &&
                terminated.back().last_camera_us == 45'000 &&
                tracker.active_track_count() == 1,
            "long gap terminates and records the complete confirmed track range");

    tracker.flush();
    require(tracker.active_track_count() == 0 &&
                terminated.back().termination == TrackTermination::ObservationEnd,
            "observation shutdown terminates all remaining tracks");

    // Segment resets terminate old fits; timestamps from different camera
    // clock domains are never combined.
    std::vector<MeteorTrack> reset;
    MeteorTracker segmented(config(), [&](const MeteorTrack &track) {
        reset.push_back(track);
    });
    segmented.update(0, 0, {point(0, 1, 1)});
    segmented.update(1, 0, {point(0, 2, 1, 1)});
    require(reset.size() == 1 &&
                reset[0].termination == TrackTermination::SegmentEnd &&
                segmented.active_track_count() == 1,
            "timing segment transition resets motion fit");

    auto limited_config = config();
    limited_config.maximum_tracks = 1;
    MeteorTracker limited(limited_config);
    bool overflow = false;
    try {
        limited.update(0, 0, {point(0, 1, 1), point(0, 20, 20)});
    } catch (const std::overflow_error &) {
        overflow = true;
    }
    require(overflow, "track overload is explicit rather than silently lossy");

    // Native integration: moving-corridor detections extend one merged time
    // range, but recording still recovers every original full-sensor event.
    const auto sample = event_block(0, 0);
    UnfilteredRingBuffer ring(2'000'000, sample->storage_bytes() * 20);
    TriggeredWindowRecorder windows(
        ring, TriggerWindowConfiguration{10'000, 0, 10'000, 10'000});
    MeteorTracker integrated(config());
    std::uint64_t source = 0;
    for (std::int64_t bin = 0; bin <= 4; ++bin) {
        require(ring.append(event_block(bin, source)), "append meteor reference bin");
        source += 2;
        for (const auto &update : integrated.update(
                 0, bin, {point(bin, 5.0 + bin, 10.0)})) {
            windows.trigger(update.recording_trigger_id, 0,
                            update.recording_trigger_us);
        }
    }
    require(ring.append(event_block(5, source)), "append meteor post bin");
    source += 2;
    require(ring.append(event_block(6, source)), "append completion coverage");
    auto recorded = windows.complete_through(0, 70'000);
    require(recorded.size() == 1 &&
                recorded[0].begin_camera_us == 10'000 &&
                recorded[0].end_camera_us_exclusive == 60'000 &&
                recorded[0].event_count() == 10 &&
                recorded[0].candidate_ids.size() == 3,
            "long meteor track merges extensions and retains all events in bins 1 through 5");
    for (const auto &slice : recorded[0].slices) {
        for (auto offset = slice.begin_offset; offset < slice.end_offset; ++offset) {
            const auto &event = slice.block->events()[offset];
            require((event.x == 0 && event.y == 0 && event.polarity == 0) ||
                        (event.x == 31 && event.y == 23 && event.polarity == 1),
                    "meteor corridor never crops position or polarity from science data");
        }
    }

    return EXIT_SUCCESS;
}
