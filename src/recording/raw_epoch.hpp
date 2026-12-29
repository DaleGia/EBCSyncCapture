#pragma once

#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string_view>

namespace ebc::recording {

inline constexpr std::int64_t evt3_wrap_us = 1LL << 24;

// EVT3 TIME_HIGH and TIME_LOW describe a 24-bit timer. An independent
// file decoder unwraps subsequent rollovers but has no earlier epochs.
// A nonzero offset is only considered when it is an integral EVT3 epoch.
inline std::int64_t raw_epoch_offset(std::string_view format, std::int64_t live_first,
                                      std::int64_t decoded_first) {
    if (decoded_first < 0 || live_first < decoded_first)
        throw std::runtime_error("RAW decoder starts outside the audited camera epoch");
    const auto offset = live_first - decoded_first;
    if (offset && (format.substr(0, format.find(';')) != "EVT3" || offset % evt3_wrap_us != 0))
        throw std::runtime_error("RAW file differs by an unsupported camera epoch offset");
    return offset;
}

inline std::int64_t restore_raw_epoch(std::int64_t time, std::int64_t offset) {
    if (time < 0 || offset < 0 || time > std::numeric_limits<std::int64_t>::max() - offset)
        throw std::runtime_error("RAW camera epoch overflows timestamp representation");
    return time + offset;
}

} // namespace ebc::recording
