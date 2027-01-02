#pragma once

#include "timing/clock_model.hpp"

#include <cstdint>
#include <mutex>
#include <optional>
#include <deque>

struct PPSSnapshot {
    std::uint64_t segment{0};
    bool edgeAccepted{false};
    bool duplicateEdge{false};
    std::optional<std::int64_t> cameraTimestampUs;
    std::optional<std::int64_t> intervalUs;
    std::optional<std::int64_t> jitterUs;
    std::uint64_t missedPulses{0};
    ebc::timing::Estimate time;
};

struct PPSAssociation {
    ebc::timing::AssociationStatus status{
        ebc::timing::AssociationStatus::InvalidMessage};
    std::optional<ebc::timing::Anchor> anchor;
    std::optional<std::int64_t> intervalUs;
    std::optional<std::int64_t> jitterUs;
    ebc::timing::Quality quality{ebc::timing::Quality::NoSignal};
};

class PPSSync {
public:
    PPSSync();

    void startSegment(std::uint64_t segment);
    PPSSnapshot observeRisingEdge(std::int64_t cameraTimestampUs,
                                  std::int64_t receiptMonotonicNanoseconds);
    PPSAssociation associateEpochDetailed(
        const ebc::timing::PpsEpochMessage &message);
    ebc::timing::AssociationStatus associateEpoch(const ebc::timing::PpsEpochMessage &message);
    PPSSnapshot latest() const;
    PPSSnapshot statusAtMonotonic(std::int64_t nowNs) const;
    PPSSnapshot snapshot(std::int64_t cameraTimestampUs) const;

private:
    mutable std::mutex mutex_;
    ebc::timing::PpsClockModel clock_;
    ebc::timing::PpsAssociator associator_;
    PPSSnapshot latest_;
    struct EdgeDetails {
        std::int64_t cameraUs{0};
        std::optional<std::int64_t> intervalUs;
        std::optional<std::int64_t> jitterUs;
    };
    std::deque<EdgeDetails> edgeDetails_;
    std::uint64_t segment_{0};
    std::optional<std::int64_t> lastAcceptedReceiptNs_;
    std::optional<std::int64_t> lastAcceptedCameraUs_;
};
