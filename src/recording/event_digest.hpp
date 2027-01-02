#pragma once
#include <cstdint>
#include <initializer_list>

namespace ebc::recording {
// Non-cryptographic sequence fingerprint. Includes every original tuple and
// multiplicity, independent of callback partitioning; not tamper authentication.
struct EventDigest {
    std::uint64_t count{0};
    std::uint64_t hash{1469598103934665603ULL};
    std::uint64_t first_source{0};
    std::int64_t first_camera{-1};
    std::int64_t last_camera{-1};
    void add(std::int64_t t, std::uint16_t x, std::uint16_t y, std::uint8_t p) {
        if (count == 0) first_camera = t;
        last_camera = t;
        ++count;
        for (const std::uint64_t value : {static_cast<std::uint64_t>(t),
                                         std::uint64_t(x), std::uint64_t(y), std::uint64_t(p)}) {
            for (unsigned byte = 0; byte < 8; ++byte) {
                hash ^= (value >> (8 * byte)) & 255;
                hash *= 1099511628211ULL;
            }
        }
    }
};
}
