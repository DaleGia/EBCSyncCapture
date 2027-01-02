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
    lastAcceptedReceiptNs_.reset();
    lastAcceptedCameraUs_.reset();
}

PPSSnapshot PPSSync::observeRisingEdge(std::int64_t cameraTimestampUs,
                                       std::int64_t receiptMonotonicNanoseconds) {
    std::lock_guard<std::mutex> guard(mutex_);
    if (receiptMonotonicNanoseconds < 0 ||
        (lastAcceptedReceiptNs_ && receiptMonotonicNanoseconds < *lastAcceptedReceiptNs_)) {
        auto rejected = latest_;
        rejected.cameraTimestampUs = cameraTimestampUs;
        rejected.edgeAccepted = false;
        rejected.duplicateEdge = false;
        rejected.intervalUs.reset();
        rejected.jitterUs.reset();
        rejected.time = {};
        return rejected;
    }
    const auto edge = clock_.observe_rising_edge(cameraTimestampUs);
    if (edge.accepted) {
        if (associator_.observe_rising_edge(cameraTimestampUs, receiptMonotonicNanoseconds)) {
            lastAcceptedReceiptNs_ = receiptMonotonicNanoseconds;
            lastAcceptedCameraUs_ = cameraTimestampUs;
        }
        edgeDetails_.push_back(
            {cameraTimestampUs, edge.interval_us, edge.jitter_us});
        while (edgeDetails_.size() > 16) {
            edgeDetails_.pop_front();
        }
    }
    PPSSnapshot result{segment_, edge.accepted, edge.duplicate, cameraTimestampUs,
                       edge.interval_us, edge.jitter_us, clock_.missed_edges(),
                       edge.accepted ? clock_.estimate(cameraTimestampUs) : ebc::timing::Estimate{}};
    if (edge.accepted) latest_ = result;
    return result;
}

PPSAssociation PPSSync::associateEpochDetailed(
    const ebc::timing::PpsEpochMessage &message) {
    std::lock_guard<std::mutex> guard(mutex_);
    const auto association = associator_.associate(message, [this](const auto &anchor) {
        return clock_.add_anchor(anchor.camera_us, anchor.utc_ns, anchor.uncertainty_ns);
    });
    if (association.anchor && lastAcceptedCameraUs_)
        latest_.time = clock_.estimate(*lastAcceptedCameraUs_);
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

PPSSnapshot PPSSync::statusAtMonotonic(std::int64_t nowNs) const {
    std::lock_guard<std::mutex> guard(mutex_);
    auto result = latest_;
    if (!lastAcceptedReceiptNs_ || !lastAcceptedCameraUs_ || nowNs < *lastAcceptedReceiptNs_)
        return result;
    const auto elapsed = (nowNs - *lastAcceptedReceiptNs_) / 1000;
    const auto camera = *lastAcceptedCameraUs_;
    if (elapsed > std::numeric_limits<std::int64_t>::max() - camera) {
        result.time = {std::nullopt, std::nullopt, ebc::timing::Quality::Invalid};
    } else {
        const auto current_quality = clock_.estimate(camera + elapsed).quality;
        // This is an edge timestamp display. Monotonic elapsed time ages
        // its lock status, but must never rewrite the observed PPS epoch.
        result.time = clock_.estimate(camera);
        result.time.quality = current_quality;
        if (current_quality == ebc::timing::Quality::Invalid)
            result.time = {std::nullopt, std::nullopt, current_quality};
    }
    return result;
}

PPSSnapshot PPSSync::snapshot(std::int64_t cameraTimestampUs) const {
    std::lock_guard<std::mutex> guard(mutex_);
    auto result = latest_;
    result.time = clock_.estimate(cameraTimestampUs);
    return result;
}
