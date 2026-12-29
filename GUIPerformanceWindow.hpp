#pragma once

#include <nanogui/nanogui.h>

#include "performance/live_snapshot.hpp"

#include <array>
#include <iomanip>
#include <sstream>
#include <string>

inline void update_performance_widgets(const ebc::performance::LiveSnapshot &perf,
                                nanogui::Label *status,
                                const std::array<nanogui::Label *, 8> &rows,
                                bool show_details) {
    using namespace ebc::performance;
    const auto &metrics = perf.metrics;
    const std::array<const char *, 4> warnings{"Normal", "Advisory", "Warning", "Critical"};
    const std::array<const char *, 5> integrity{"Idle", "Active", "Active", "At risk", "FAILED"};
    const auto lag = [](const auto &time) {
        return time ? std::to_string(*time / 1000) + " ms" : "unknown";
    };
    std::ostringstream summary;
    summary << warnings[static_cast<std::size_t>(metrics.warning)] << "   |   "
            << integrity[static_cast<std::size_t>(metrics.recording_integrity)]
            << "   |   " << std::fixed << std::setprecision(2)
            << metrics.incoming_events_per_second / 1e6 << " MEv/s   |   lag "
            << lag(metrics.processing_lag_us) << "   |   drops " << metrics.software_dropped_events;
    status->setCaption(summary.str());
    status->setColor(metrics.warning >= WarningLevel::Warning
        ? nanogui::Color(255, 110, 75, 255) : nanogui::Color(235, 235, 235, 255));
    if (!show_details) return;
    std::array<std::ostringstream, 8> detail;
    for (auto &line : detail) line << std::fixed << std::setprecision(2);
    detail[0] << "Events MEv/s  in " << metrics.incoming_events_per_second / 1e6
              << "  processed " << metrics.processed_events_per_second / 1e6
              << "  written " << metrics.written_events_per_second / 1e6;
    detail[1] << "Lag  science " << lag(metrics.processing_lag_us)
              << "  writer " << lag(metrics.recording_lag_us)
              << "  queue age " << (metrics.oldest_queue_age_ns ?
                    std::to_string(*metrics.oldest_queue_age_ns / 1'000'000) + " ms" : "idle");
    detail[2] << "Queued blocks / peak  preview " << perf.preview.blocks << "/" << perf.preview.high_water_blocks
              << "  science " << perf.science.blocks << "/" << perf.science.high_water_blocks
              << "  HDF5 " << perf.hdf5.commands << "/" << perf.hdf5.high_water_commands
              << "  RAW " << perf.raw.commands << "/" << perf.raw.high_water_commands;
    detail[3] << "Queue fill " << metrics.maximum_queue_fill * 100 << "%  history "
              << perf.history.retained_history_us / 1e6 << " s  event pool peak "
              << perf.pool.high_water_bytes / 1e6 << " MB";
    detail[4] << "Process CPU " << perf.process_cpu_percent << "%  RSS " << perf.rss_bytes / 1e6
              << " MB  disk " << perf.disk_bytes_per_second / 1e6 << " MB/s";
    detail[5] << "Disk free " << (perf.disk_available ?
        std::to_string(*perf.disk_available / (1ULL << 30)) + " GiB" : "unknown")
              << "  time left " << (perf.seconds_remaining ?
        std::to_string(static_cast<std::uint64_t>(*perf.seconds_remaining / 60)) + " min" : "unknown");
    detail[6] << (metrics.stream_stalled ? "Input stalled" : (metrics.detector_idle ? "Detector idle" : "Input active"))
              << "  skipped bins " << metrics.skipped_detection_bins
              << "  missed PPS " << metrics.missed_pps_pulses << "  transport loss unknown";
    detail[7] << (perf.preview_shed ? "Preview suspended" : "Preview permitted")
              << (perf.realtime_skip ? "  real-time shedding" : "")
              << (perf.continuous_fallback ? "  continuous fallback" : "");
    for (std::size_t row = 0; row < rows.size(); ++row) rows[row]->setCaption(detail[row].str());
}
