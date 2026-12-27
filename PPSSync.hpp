#pragma once

#include "timing/clock_model.hpp"

#include <cstdint>
#include <mutex>
#include <optional>

struct PPSSnapshot {
    bool edgeAccepted{false};
    bool duplicateEdge{false};
    std::optional<std::int64_t> cameraTimestampUs;
    std::optional<std::int64_t> intervalUs;
    std::optional<std::int64_t> jitterUs;
    std::uint64_t missedPulses{0};
    ebc::timing::Estimate time;
};

class PPSSync {
public:
    PPSSync();

    void startSegment(std::uint64_t segment);
    PPSSnapshot observeRisingEdge(std::int64_t cameraTimestampUs,
                                  std::int64_t receiptMonotonicNanoseconds);
    ebc::timing::AssociationStatus associateEpoch(const ebc::timing::PpsEpochMessage &message);
    PPSSnapshot latest() const;
    PPSSnapshot snapshot(std::int64_t cameraTimestampUs) const;

private:
    mutable std::mutex mutex_;
    ebc::timing::PpsClockModel clock_;
    ebc::timing::PpsAssociator associator_;
    PPSSnapshot latest_;
};
