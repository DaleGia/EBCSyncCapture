#pragma once

#include "timing/clock_model.hpp"

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <filesystem>
#include <functional>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ebc::timing {

inline PpsEpochMessage parse_epoch_message(const std::string &line, std::int64_t now_ns) {
    std::istringstream input(line);
    std::string version, trailing;
    PpsEpochMessage result;
    if (!(input >> version >> result.utc_seconds >> result.utc_nanoseconds >>
          result.pulse_monotonic_ns >> result.receipt_monotonic_ns >> result.uncertainty_ns) ||
        version != "EBC-PPS-2" || (input >> trailing) ||
        result.pulse_monotonic_ns < 0 || result.pulse_monotonic_ns > result.receipt_monotonic_ns ||
        result.receipt_monotonic_ns < 0 || result.receipt_monotonic_ns > now_ns ||
        now_ns - result.receipt_monotonic_ns > 2 * kNsPerSecond) return {};
    result.valid = true;
    return result;
}

// A calibrated, pulse-specific receiver adapter supplies already identified
// epochs. The FIFO carries no generic GPSD TPV reports and is opt-in.
class EpochInput final {
public:
    using Receiver = std::function<void(const PpsEpochMessage &)>;
    using Error = std::function<void(const std::string &)>;

    EpochInput(const std::filesystem::path &path, Receiver receiver, Error error)
        : receiver_(std::move(receiver)), error_(std::move(error)) {
        // Linux O_RDWR keeps the FIFO readable while the external adapter
        // disconnects. The acquisition process never writes to it.
        descriptor_ = ::open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
        if (descriptor_ < 0)
            throw std::system_error(errno, std::generic_category(), "opening PPS epoch FIFO");
        struct stat state {};
        if (::fstat(descriptor_, &state) != 0 || !S_ISFIFO(state.st_mode) ||
            state.st_uid != ::geteuid() || (state.st_mode & 0077) != 0) {
            ::close(descriptor_);
            throw std::invalid_argument("PPS epoch input must be an owned FIFO with mode 0600");
        }
        try { worker_ = std::thread([this] { run(); }); }
        catch (...) {
            ::close(descriptor_);
            throw;
        }
    }

    EpochInput(const EpochInput &) = delete;
    EpochInput &operator=(const EpochInput &) = delete;

    ~EpochInput() {
        stopping_.store(true);
        worker_.join();
        ::close(descriptor_);
    }

private:
    void run() noexcept {
        try {
            std::string line;
            line.reserve(256);
            bool too_long = false;
            while (!stopping_.load()) {
                pollfd descriptor{descriptor_, POLLIN, 0};
                const auto ready = ::poll(&descriptor, 1, 200);
                if (ready < 0 && errno == EINTR) continue;
                if (ready < 0 || (descriptor.revents & (POLLERR | POLLNVAL)))
                    throw std::runtime_error("PPS epoch input polling failed");
                if (!(descriptor.revents & POLLIN)) continue;
                std::array<char, 1024> buffer{};
                const auto count = ::read(descriptor_, buffer.data(), buffer.size());
                if (count < 0 && (errno == EINTR || errno == EAGAIN)) continue;
                if (count < 0) throw std::runtime_error("PPS epoch input read failed");
                for (ssize_t i = 0; i < count; ++i) {
                    if (buffer[i] == '\n') {
                        const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count();
                        receiver_(too_long ? PpsEpochMessage{} : parse_epoch_message(line, now));
                        line.clear();
                        too_long = false;
                    } else if (line.size() < 256) {
                        line.push_back(buffer[i]);
                    } else {
                        too_long = true;
                    }
                }
            }
        } catch (const std::exception &failure) {
            if (error_) error_(failure.what());
        }
    }

    int descriptor_{-1};
    Receiver receiver_;
    Error error_;
    std::atomic<bool> stopping_{false};
    std::thread worker_;
};

} // namespace ebc::timing
