#include "PPSSync.hpp"
#include "acquisition/lifecycle.hpp"
#include "performance/monitor.hpp"
#include "timing/pps_epoch_input.hpp"

#include <cstdlib>
#include <set>
#include <stdexcept>
#include <string>

namespace {

void require(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

struct LifecycleBackend : ebc::acquisition::Backend {
    int stream_starts{0};
    int stream_stops{0};
    std::set<std::string> recordings;

    bool start_stream() override {
        ++stream_starts;
        return true;
    }
    bool stop_stream() override {
        ++stream_stops;
        return true;
    }
    bool start_recording(const std::string &path) override {
        return recordings.insert(path).second;
    }
    bool stop_recording(const std::string &path) override {
        return recordings.erase(path) == 1;
    }
};

} // namespace

int main() {
    const auto epoch_message = ebc::timing::parse_epoch_message(
        "EBC-PPS-2 1700000000 250000000 8800000000 9000000000 1000", 9'100'000'000LL);
    require(epoch_message.valid && epoch_message.utc_nanoseconds == 250'000'000 &&
                epoch_message.pulse_monotonic_ns == 8'800'000'000LL,
            "explicit pulse epoch parser preserves integer nanoseconds");
    require(!ebc::timing::parse_epoch_message("TPV 1700000000 0 9000000000 1000", 9'000'000'000LL).valid &&
                !ebc::timing::parse_epoch_message("EBC-PPS-1 1 0 1 0", 1).valid &&
                !ebc::timing::parse_epoch_message("EBC-PPS-2 1 0 1 2 0", 4'000'000'000LL).valid,
            "generic time reports and delayed FIFO input are rejected");
    PPSSync sync;
    sync.startSegment(7);

    constexpr std::int64_t epoch_seconds = 1'800'000'000;
    require(sync.observeRisingEdge(5'000'000, 10'000'000'000LL).edgeAccepted,
            "cold camera PPS edge received");
    const auto stale_before_lock = sync.associateEpochDetailed(
        {epoch_seconds - 1, 0, 10'200'000'000LL, 5'000, true, 9'000'000'000LL});
    require(stale_before_lock.status == ebc::timing::AssociationStatus::NoCandidate &&
                !stale_before_lock.anchor, "late previous pulse cannot seed a false lock");
    require(sync.associateEpochDetailed({epoch_seconds, 0, 10'200'000'000LL, 5'000, true}).status ==
                ebc::timing::AssociationStatus::InvalidMessage, "untagged epoch is invalid");
    sync.startSegment(7);
    for (std::int64_t index = 0; index < 3; ++index) {
        const auto camera_us = 5'000'000 + index * 1'000'002;
        const auto monotonic_ns = 10'000'000'000LL + index * 1'000'000'000LL;
        const auto edge = sync.observeRisingEdge(camera_us, monotonic_ns);
        require(edge.edgeAccepted, "PPS rising edge accepted");
        if (index > 0) {
            require(edge.intervalUs == 1'000'002 && edge.jitterUs == 2,
                    "consecutive interval and jitter");
        }
        const ebc::timing::PpsEpochMessage message{
            epoch_seconds + index, 0, monotonic_ns + 250'000'000, 5'000, true, monotonic_ns};
        const auto association = sync.associateEpochDetailed(message);
        require(association.status == ebc::timing::AssociationStatus::Matched &&
                    association.anchor &&
                    association.anchor->camera_us == camera_us,
                "explicit PPS epoch matched");
        if (index > 0) {
            require(association.intervalUs == 1'000'002 &&
                        association.jitterUs == 2,
                    "associated anchor retains its measured interval and jitter");
        }
    }

    const auto estimate = sync.snapshot(7'500'005);
    require(estimate.time.utc_ns.has_value(), "UTC estimate after three anchors");
    require(estimate.time.quality == ebc::timing::Quality::Locked, "timing lock state");
    require(estimate.time.uncertainty_ns && *estimate.time.uncertainty_ns >= 5'000,
            "anchor uncertainty propagated");
    require(sync.latest().time.quality == ebc::timing::Quality::Locked,
            "latest snapshot refreshed after epoch association");
    const auto holdover = sync.statusAtMonotonic(15'000'000'000LL);
    require(holdover.time.quality == ebc::timing::Quality::Holdover &&
                holdover.time.utc_ns == (epoch_seconds + 2) * ebc::timing::kNsPerSecond,
            "lock ages without trigger activity and leaves the displayed edge epoch unchanged");
    require(sync.statusAtMonotonic(23'000'000'001LL).time.quality == ebc::timing::Quality::Invalid &&
                !sync.statusAtMonotonic(23'000'000'001LL).time.utc_ns,
            "a disconnected PPS signal cannot display an indefinitely valid lock");

    // Preview is only a consumer of the continuous stream. Toggling it must
    // neither restart acquisition nor create a new PPS timing segment.
    LifecycleBackend lifecycle_backend;
    ebc::acquisition::Lifecycle lifecycle(lifecycle_backend, true);
    require(lifecycle.connect().ok && lifecycle.start_streaming().ok,
            "continuous stream started for PPS lifecycle integration");
    require(lifecycle.set_preview(true).ok && lifecycle.set_preview(false).ok &&
                lifecycle.set_preview(true).ok && lifecycle.set_preview(false).ok,
            "preview toggles succeed around PPS edges");
    const auto after_preview = sync.observeRisingEdge(8'000'007, 13'000'000'000LL);
    require(after_preview.edgeAccepted && after_preview.intervalUs == 1'000'003 &&
                after_preview.jitterUs == 3 && lifecycle_backend.stream_starts == 1 &&
                lifecycle_backend.stream_stops == 0,
            "preview toggles preserve the continuous stream and PPS interval state");
    require(lifecycle.disconnect().ok && lifecycle_backend.stream_stops == 1,
            "disconnect stops the stream once after PPS lifecycle test");

    const auto duplicate = sync.observeRisingEdge(8'000'007, 13'100'000'000LL);
    require(!duplicate.edgeAccepted && duplicate.duplicateEdge, "duplicate camera edge rejected");

    const auto out_of_order = sync.observeRisingEdge(9'000'007, 12'999'999'999LL);
    require(!out_of_order.edgeAccepted && sync.latest().cameraTimestampUs == 8'000'007,
            "a stale host receipt cannot advance the interval clock");
    const auto missed = sync.observeRisingEdge(10'000'011, 15'000'000'000LL);
    ebc::performance::Monitor dashboard;
    dashboard.set_integrity_counters(0, 0, missed.missedPulses);
    require(missed.edgeAccepted && dashboard.sample(15'000'000'000LL).missed_pps_pulses == 1,
            "a missing physical edge is counted in the simulated live monitor");

    sync.startSegment(8);
    const auto reset = sync.latest();
    require(!reset.cameraTimestampUs && reset.time.quality == ebc::timing::Quality::NoSignal,
            "segment reset clears lock");

    // Long deterministic association run with periodic missing epoch messages.
    // The following message may associate only with the newest edge because the
    // skipped edge is outside the configured latency window.
    sync.startSegment(9);
    constexpr std::int64_t stress_epoch_seconds = 1'900'000'000;
    std::uint64_t matched = 0;
    for (std::int64_t index = 0; index < 10'000; ++index) {
        constexpr std::int64_t restart = 6501;
        if (index == restart) sync.startSegment(10);
        const auto camera_us = index < restart ? 20'000'000 + index * 1'000'002 :
            50'000 + (index - restart) * 1'000'002;
        const auto monotonic_ns = 30'000'000'000LL + index * 1'000'000'000LL;
        if (index == 1003) continue;
        const auto edge = sync.observeRisingEdge(camera_us, monotonic_ns);
        if (index == 1004) require(edge.missedPulses > 0, "skipped physical pulse counted");
        require(edge.edgeAccepted,
                "stress PPS edge accepted");
        if (index != 0 && index % 997 == 0) {
            continue;
        }
        if (index == 555) {
            const auto late = sync.associateEpochDetailed(
                {stress_epoch_seconds + index, 0, monotonic_ns + 950'000'000, 5'000, true, monotonic_ns});
            require(late.status == ebc::timing::AssociationStatus::NoCandidate && !late.anchor,
                    "late trusted-source message outside latency bounds rejected");
            continue;
        }
        if (index == 556) {
            const auto previous = sync.associateEpochDetailed(
                {stress_epoch_seconds + index - 1, 0, monotonic_ns + 200'000'000, 5'000, true, monotonic_ns - 1'000'000'000LL});
            require(previous.status == ebc::timing::AssociationStatus::NoCandidate && !previous.anchor,
                    "stale previous epoch cannot consume the next edge");
        }
        const auto association = sync.associateEpochDetailed(
            {stress_epoch_seconds + index, 0, monotonic_ns + 250'000'000,
             5'000, true, monotonic_ns});
        require(association.status == ebc::timing::AssociationStatus::Matched &&
                    association.anchor &&
                    association.anchor->segment == (index < restart ? 9 : 10) &&
                    association.anchor->camera_us == camera_us &&
                    association.anchor->utc_ns ==
                        (stress_epoch_seconds + index) *
                            ebc::timing::kNsPerSecond,
                "stress epoch associated with the correct edge");
        if (index % 211 == 0) {
            const auto repeated = sync.associateEpochDetailed(
                {stress_epoch_seconds + index, 0, monotonic_ns + 250'000'001, 5'000, true, monotonic_ns});
            require(repeated.status == ebc::timing::AssociationStatus::DuplicateEpoch && !repeated.anchor,
                    "duplicate message does not create a second anchor");
        }
        ++matched;
    }
    require(matched == 9'988, "stress run contains the expected missing epochs");
    const auto stress = sync.latest();
    require(stress.time.quality == ebc::timing::Quality::Locked &&
                stress.time.utc_ns.has_value(),
            "stress clock remains locked without inventing missing anchors");
    return EXIT_SUCCESS;
}
