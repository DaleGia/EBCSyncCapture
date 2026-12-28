#include "PPSSync.hpp"

#include <algorithm>

PPSSync::PPSSync() {
    startSegment(0);
}

void PPSSync::startSegment(std::uint64_t segment) {
    std::lock_guard<std::mutex> guard(mutex_);
    segment_ = segment;
    clock_.start_segment(segment);
    associator_.start_segment(segment);
    latest_ = {};
    latest_.segment = segment_;
    edgeDetails_.clear();
}

PPSSnapshot PPSSync::observeRisingEdge(std::int64_t cameraTimestampUs,
                                       std::int64_t receiptMonotonicNanoseconds) {
    std::lock_guard<std::mutex> guard(mutex_);
    const auto edge = clock_.observe_rising_edge(cameraTimestampUs);
    if (edge.accepted) {
        associator_.observe_rising_edge(cameraTimestampUs, receiptMonotonicNanoseconds);
        edgeDetails_.push_back(
            {cameraTimestampUs, edge.interval_us, edge.jitter_us});
        while (edgeDetails_.size() > 16) {
            edgeDetails_.pop_front();
        }
    }
    latest_.edgeAccepted = edge.accepted;
    latest_.segment = segment_;
    latest_.duplicateEdge = edge.duplicate;
    latest_.cameraTimestampUs = cameraTimestampUs;
    latest_.intervalUs = edge.interval_us;
    latest_.jitterUs = edge.jitter_us;
    latest_.missedPulses = clock_.missed_edges();
    latest_.time = clock_.estimate(cameraTimestampUs);
    return latest_;
}

PPSAssociation PPSSync::associateEpochDetailed(
    const ebc::timing::PpsEpochMessage &message) {
    std::lock_guard<std::mutex> guard(mutex_);
    auto association = associator_.associate(message);
    if (association.anchor) {
        if (!clock_.add_anchor(association.anchor->camera_us, association.anchor->utc_ns,
                               association.anchor->uncertainty_ns)) {
            association.status = ebc::timing::AssociationStatus::ClockRejected;
            association.anchor.reset();
            return {association.status, std::nullopt, std::nullopt,
                    std::nullopt, clock_.quality()};
        }
        if (latest_.cameraTimestampUs) {
            latest_.time = clock_.estimate(*latest_.cameraTimestampUs);
        }
    }
    PPSAssociation result;
    result.status = association.status;
    result.anchor = association.anchor;
    result.quality = clock_.quality();
    if (association.anchor) {
        const auto found = std::find_if(
            edgeDetails_.begin(), edgeDetails_.end(), [&](const EdgeDetails &edge) {
                return edge.cameraUs == association.anchor->camera_us;
            });
        if (found != edgeDetails_.end()) {
            result.intervalUs = found->intervalUs;
            result.jitterUs = found->jitterUs;
        }
    }
    return result;
}

ebc::timing::AssociationStatus PPSSync::associateEpoch(
    const ebc::timing::PpsEpochMessage &message) {
    return associateEpochDetailed(message).status;
}

PPSSnapshot PPSSync::latest() const {
    std::lock_guard<std::mutex> guard(mutex_);
    return latest_;
}

PPSSnapshot PPSSync::snapshot(std::int64_t cameraTimestampUs) const {
    std::lock_guard<std::mutex> guard(mutex_);
    auto result = latest_;
    result.time = clock_.estimate(cameraTimestampUs);
    return result;
}
