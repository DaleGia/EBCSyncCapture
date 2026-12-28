#include "PPSSync.hpp"

#include <cstdlib>
#include <stdexcept>

namespace {

void require(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

} // namespace

int main() {
    PPSSync sync;
    sync.startSegment(7);

    constexpr std::int64_t epoch_seconds = 1'800'000'000;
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
            epoch_seconds + index, 0, monotonic_ns + 250'000'000, 5'000, true};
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

    const auto duplicate = sync.observeRisingEdge(7'000'004, 12'100'000'000LL);
    require(!duplicate.edgeAccepted && duplicate.duplicateEdge, "duplicate camera edge rejected");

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
        const auto camera_us = 20'000'000 + index * 1'000'002;
        const auto monotonic_ns = 30'000'000'000LL + index * 1'000'000'000LL;
        require(sync.observeRisingEdge(camera_us, monotonic_ns).edgeAccepted,
                "stress PPS edge accepted");
        if (index != 0 && index % 997 == 0) {
            continue;
        }
        const auto association = sync.associateEpochDetailed(
            {stress_epoch_seconds + index, 0, monotonic_ns + 250'000'000,
             5'000, true});
        require(association.status == ebc::timing::AssociationStatus::Matched &&
                    association.anchor &&
                    association.anchor->utc_ns ==
                        (stress_epoch_seconds + index) *
                            ebc::timing::kNsPerSecond,
                "stress epoch associated with the correct edge");
        ++matched;
    }
    require(matched == 9'990, "stress run contains the expected missing epochs");
    const auto stress = sync.latest();
    require(stress.time.quality == ebc::timing::Quality::Locked &&
                stress.time.utc_ns.has_value(),
            "stress clock remains locked without inventing missing anchors");
    return EXIT_SUCCESS;
}
