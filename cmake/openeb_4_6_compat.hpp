#pragma once

#include <cstdint>

#include <boost/version.hpp>

#if BOOST_VERSION >= 109000
#include <string>

#include <boost/filesystem/path.hpp>

// OpenEB 4.6.2 uses convenience functions removed by Boost.Filesystem 1.90.
// Keep the pinned third-party source pristine while supporting newer hosts.
namespace boost::filesystem {
inline std::string extension(const std::string &value) {
    return path(value).extension().string();
}

inline path change_extension(const std::string &value, const path &replacement) {
    path result(value);
    result.replace_extension(replacement);
    return result;
}
} // namespace boost::filesystem
#endif
