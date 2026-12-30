#include "performance/overload.hpp"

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
    {
        Monitor pressure;
        pressure.set_stream_expected(true);
        pressure.set_stream_heartbeat(3'000'000'000);
        pressure.observe(Stage::Received, {0, 10, 1'000'000'000, 100});
        pressure.observe(Stage::Processed, {0, 10, 1'000'000'000, 100});
        auto idle = pressure.sample(3'100'000'000);
        require(idle.detector_idle && !idle.stream_stalled && idle.incoming_events_per_second == 0.0,
                "transport heartbeat separates a quiet sensor from a stream stall");
        pressure.set_recording_state(true, false);
        pressure.set_queue(2, {1, 1024, 1, 2'000'000'000, 1, 64, 1});
        const auto slow_disk = pressure.sample(3'100'000'000);
        require(slow_disk.warning == WarningLevel::Critical && slow_disk.detector_idle,
                "in-flight disk age raises warning independently of detector progress");
        const auto disk_action = choose_actions(OverloadPolicy::Preserve, slow_disk, false, false, true);
        require(disk_action.shed_preview && !disk_action.continuous_fallback &&
                    !disk_action.skip_detection && !disk_action.request_bias_target,
                "disk stalls shed preview without creating additional writes or detection gaps");
        pressure.set_queue(2, {0, 1024, 1, std::nullopt, 0, 64, 1});
        pressure.set_queue(1, {1, 1024, 1, 2'500'000'000, 9, 10, 9});
        pressure.observe(Stage::Received, {0, 600'000, 3'050'000'000, 1000});
        const auto cpu_stall = pressure.sample(3'100'000'000);
        require(cpu_stall.maximum_queue_fill == 0.9 && cpu_stall.processing_lag_us == 599'990,
                "bounded command pressure and camera lag detect CPU stalls");
        require(choose_actions(OverloadPolicy::Preserve, cpu_stall, true, true, true).continuous_fallback &&
                    !choose_actions(OverloadPolicy::Preserve, cpu_stall, true, false, true).continuous_fallback &&
                    choose_actions(OverloadPolicy::Realtime, cpu_stall, true, true, true).skip_detection,
                "each overload policy uses its authorized action");
        pressure.set_recording_state(true, true);
        const auto failed = pressure.sample(3'100'000'000);
        require(!choose_actions(OverloadPolicy::Preserve, failed, true, true, true).continuous_fallback &&
                    !choose_actions(OverloadPolicy::Realtime, failed, true, true, true).skip_detection &&
                    !choose_actions(OverloadPolicy::Preserve, failed, true, true, true).request_bias_target,
                "a failed writer suppresses fallback and optional detection shedding");
        auto stopped = cpu_stall;
        stopped.stream_stalled = true;
        require(!choose_actions(OverloadPolicy::Preserve, stopped, true, true, true).request_bias_target,
                "a stalled stream suppresses the alternate bias target");
    }
    return EXIT_SUCCESS;
}
