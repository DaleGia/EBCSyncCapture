#include "performance/monitor.hpp"

#include <cmath>
#include <cstdlib>
#include <stdexcept>

using namespace ebc::performance;

namespace {

void require(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

} // namespace

int main() {
    Monitor monitor;
    monitor.set_stream_expected(true);
    monitor.observe(Stage::Received, {0, 1'000'000, 1'000'000'000, 0});
    monitor.observe(Stage::Processed, {0, 1'000'000, 1'000'000'000, 0});
    monitor.observe(Stage::Written, {0, 1'000'000, 1'000'000'000, 0});
    monitor.observe(Stage::Received, {0, 2'000'000, 2'000'000'000, 10'000'000});
    monitor.observe(Stage::Processed, {0, 1'900'000, 2'000'000'000, 9'000'000});
    monitor.observe(Stage::Written, {0, 1'800'000, 2'000'000'000, 8'000'000});
    monitor.set_queue(0, {50, 100, 50, 1'900'000'000});
    monitor.set_queue(1, {0, 100, 75, std::nullopt});
    monitor.set_queue(2, {0, 100, 90, std::nullopt});
    monitor.set_history(2'000'000, 1'500'000);

    auto snapshot = monitor.sample(2'000'000'000);
    require(std::abs(snapshot.incoming_events_per_second - 10'000'000.0) < 0.1,
            "incoming event rate");
    require(snapshot.processing_lag_us == 100'000 && snapshot.recording_lag_us == 200'000,
            "same-segment processing and recording lag");
    require(snapshot.oldest_queue_age_ns == 100'000'000 &&
                snapshot.maximum_queue_fill == 0.5,
            "queue age and utilisation");
    require(snapshot.warning == WarningLevel::Advisory && !snapshot.stream_stalled &&
                !snapshot.detector_idle,
            "warning selects worst lag or queue threshold");
    require(snapshot.transport_loss == TransportLossStatus::Unknown &&
                !snapshot.transport_dropped_events,
            "unobservable camera transport loss remains unknown");

    monitor.set_recording_state(true, false);
    snapshot = monitor.sample(2'000'000'001);
    require(snapshot.recording_integrity ==
                RecordingIntegrity::HealthySoftwarePathTransportUnknown,
            "software health does not imply zero transport loss");
    monitor.set_transport_loss(0);
    snapshot = monitor.sample(2'000'000'002);
    require(snapshot.transport_loss == TransportLossStatus::NoneReported &&
                snapshot.recording_integrity == RecordingIntegrity::Healthy,
            "zero transport loss only when an observable counter reports it");
    monitor.set_transport_loss(5);
    snapshot = monitor.sample(2'000'000'002);
    require(snapshot.transport_loss == TransportLossStatus::LossReported &&
                snapshot.warning == WarningLevel::Critical &&
                snapshot.recording_integrity == RecordingIntegrity::Failed,
            "reported transport loss fails recording integrity");
    monitor.set_transport_loss(0);

    monitor.set_queue(0, {95, 100, 95, 1'900'000'000});
    snapshot = monitor.sample(2'000'000'003);
    require(snapshot.warning == WarningLevel::Critical &&
                snapshot.recording_integrity == RecordingIntegrity::AtRisk,
            "critical queue pressure marks recording at risk");
    monitor.set_queue(0, {0, 100, 95, std::nullopt});
    require(monitor.sample(2'000'000'004).warning == WarningLevel::Critical &&
                monitor.sample(2'000'000'005).warning == WarningLevel::Critical &&
                monitor.sample(2'000'000'006).warning == WarningLevel::Advisory,
            "warning recovery uses hysteresis");

    monitor.observe(Stage::Received, {1, 10, 3'000'000'000, 10'000'001});
    snapshot = monitor.sample(3'000'000'000);
    require(!snapshot.processing_lag_us && !snapshot.recording_lag_us,
            "lag is unavailable across timing segments");

    monitor.observe(Stage::Processed, {1, 10, 3'000'000'000, 10'000'001});
    monitor.set_queue(0, {0, 100, 95, std::nullopt});
    snapshot = monitor.sample(3'000'000'001);
    require(snapshot.detector_idle, "caught-up detector is distinguished from a stall");
    snapshot = monitor.sample(4'100'000'001);
    require(snapshot.stream_stalled && !snapshot.detector_idle &&
                snapshot.warning == WarningLevel::Critical,
            "expected stream with no recent input is a critical stall");

    monitor.set_history(500'000, 2'000'000);
    monitor.set_integrity_counters(12, 3, 2);
    monitor.set_recording_state(true, false);
    snapshot = monitor.sample(4'100'000'002);
    require(snapshot.history_threatened && snapshot.software_dropped_events == 12 &&
                snapshot.skipped_detection_bins == 3 && snapshot.missed_pps_pulses == 2 &&
                snapshot.recording_integrity == RecordingIntegrity::Failed,
            "history threat and measured software loss fail recording integrity");

    monitor.set_recording_state(true, true);
    snapshot = monitor.sample(4'100'000'003);
    require(snapshot.recording_integrity == RecordingIntegrity::Failed,
            "writer failure cannot appear healthy");
    return EXIT_SUCCESS;
}
