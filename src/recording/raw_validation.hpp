#pragma once
#include "recording/event_digest.hpp"
#include "recording/raw_epoch.hpp"
#include <metavision/hal/device/device.h>
#include <metavision/hal/device/device_discovery.h>
#include <metavision/hal/facilities/i_event_decoder.h>
#include <metavision/hal/facilities/i_events_stream.h>
#include <metavision/hal/facilities/i_events_stream_decoder.h>
#include <metavision/hal/utils/raw_file_config.h>
#include <metavision/hal/utils/raw_file_header.h>
#include <metavision/sdk/base/events/event_cd.h>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <vector>

namespace ebc::recording {
struct RawVerification {
    EventDigest acquisition;
    std::uint64_t file_hash{0};
    std::int64_t file_to_camera_offset_us{0};
};

// Reopen via the same HAL API used by Metavision analysis tools, with timestamp
// shifting disabled. No successful SDK close is accepted without replay proof.
inline RawVerification validate_raw(const std::filesystem::path &path,
                               const std::filesystem::path &clock_path,
                               const EventDigest &expected,
                               std::optional<std::uint64_t> payload_bytes = std::nullopt) {
    if (expected.count == 0)
        throw std::runtime_error("RAW observation has no decoded events to verify");
    if (expected.first_source > std::numeric_limits<std::uint64_t>::max() - (expected.count - 1))
        throw std::runtime_error("RAW observation source range exceeds index representation");
    std::string format;
    {
        std::ifstream raw(path, std::ios::binary);
        if (!raw) throw std::runtime_error("cannot open RAW header");
        const Metavision::RawFileHeader header(raw);
        format = header.get_field("format");
        if (payload_bytes) {
            const auto offset = raw.tellg();
            const auto size = std::filesystem::file_size(path);
            if (offset < 0 || static_cast<std::uint64_t>(offset) > size ||
                size - static_cast<std::uint64_t>(offset) != *payload_bytes)
                throw std::runtime_error("RAW payload byte count differs from submitted buffers");
        }
    }
    std::ifstream clocks(clock_path);
    clocks.exceptions(std::ios::badbit);
    std::string line;
    if (!std::getline(clocks, line) || line !=
        "segment,source_index,camera_us,receipt_monotonic_ns,receipt_utc_ns,host_step_detected")
        throw std::runtime_error("missing or invalid RAW clock audit header");
    std::vector<std::pair<std::uint64_t, std::int64_t>> anchors;
    while (std::getline(clocks, line)) {
        std::istringstream row(line);
        std::string sid, index, time;
        if (!std::getline(row, sid, ',') || !std::getline(row, index, ',') ||
            !std::getline(row, time, ',')) throw std::runtime_error("invalid RAW clock audit");
        anchors.emplace_back(std::stoull(index), std::stoll(time));
    }
    if (anchors.empty() || anchors.back().first != expected.first_source + (expected.count - 1))
        throw std::runtime_error("RAW clock audit lacks its final event anchor");
    Metavision::RawFileConfig config;
    config.do_time_shifting_ = false;
    config.build_index_ = false;
    auto device = Metavision::DeviceDiscovery::open_raw_file(path.string(), config);
    if (!device) throw std::runtime_error("RAW verification cannot reopen recording");
    auto *stream = device->get_facility<Metavision::I_EventsStream>();
    auto *decoder = device->get_facility<Metavision::I_EventsStreamDecoder>();
    auto *cd = device->get_facility<Metavision::I_EventDecoder<Metavision::EventCD>>();
    if (!stream || !decoder || !cd) throw std::runtime_error("RAW verification lacks decoder");
    EventDigest actual, file;
    std::int64_t timestamp_offset = 0;
    std::size_t next_anchor = 0;
    cd->add_event_buffer_callback([&](const Metavision::EventCD *begin,
                                     const Metavision::EventCD *end) {
        for (auto event = begin; event != end; ++event) {
            if (actual.count == 0)
                timestamp_offset = raw_epoch_offset(format, expected.first_camera, event->t);
            if (actual.count >= expected.count)
                throw std::runtime_error("RAW file contains events beyond audited bounds");
            const auto source = expected.first_source + actual.count;
            const auto camera_us = restore_raw_epoch(event->t, timestamp_offset);
            if (next_anchor < anchors.size() && anchors[next_anchor].first <= source) {
                if (anchors[next_anchor].first != source || anchors[next_anchor].second != camera_us)
                    throw std::runtime_error("RAW event disagrees with clock anchor");
                ++next_anchor;
            }
            const auto polarity = static_cast<std::uint8_t>(event->p);
            actual.add(camera_us, event->x, event->y, polarity);
            if (timestamp_offset) file.add(event->t, event->x, event->y, polarity);
        }
    });
    stream->start();
    try {
        while (true) {
            const int available = stream->wait_next_buffer();
            if (available < 0) break;
            if (available == 0) continue;
            const auto buffer = stream->get_latest_raw_data();
            decoder->decode(buffer->data(), buffer->data() + buffer->size());
        }
    } catch (...) { stream->stop(); throw; }
    stream->stop();
    if (actual.count != expected.count || actual.hash != expected.hash ||
        actual.first_camera != expected.first_camera || actual.last_camera != expected.last_camera ||
        next_anchor != anchors.size())
        throw std::runtime_error("RAW replay differs from live event audit (count/order/tuple/anchor mismatch)");
    return {actual, timestamp_offset ? file.hash : actual.hash, timestamp_offset};
}
}
