#pragma once

#include <cstdint>
#include <string>

namespace ebc::recording {

struct ProfileRevision {
    std::uint64_t segment{0};
    std::int64_t boundary_us{0};
    std::uint64_t first_source{0};
    std::uint64_t revision{0};
    std::string json;
};

} // namespace ebc::recording
