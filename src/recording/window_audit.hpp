#pragma once

#include <cerrno>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <mutex>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>

#include <fcntl.h>
#include <unistd.h>

namespace ebc::recording {

// Independent of the HDF5 writer and camera callback. A missing final
// record leaves the end of the observation unknown.
class WindowAudit final {
public:
    explicit WindowAudit(const std::filesystem::path &path) {
        fd_ = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
        if (fd_ < 0) throw std::system_error(errno, std::generic_category(), "open window audit");
        try {
            const auto directory = path.has_parent_path() ? path.parent_path() : std::filesystem::path(".");
            const int parent = ::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            if (parent < 0) throw std::system_error(errno, std::generic_category(), "open window audit directory");
            const int result = ::fsync(parent);
            const int error = errno;
            ::close(parent);
            if (result != 0) throw std::system_error(error, std::generic_category(), "sync window audit directory");
            queue_.emplace_back(R"({"record":"header","schema":"EBC-window-audit-1"})" "\n");
            worker_ = std::thread([this] { drain(); });
        } catch (...) {
            ::close(fd_);
            throw;
        }
    }

    WindowAudit(const WindowAudit &) = delete;
    WindowAudit &operator=(const WindowAudit &) = delete;

    ~WindowAudit() { close(); }

    bool append(std::string line) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_ || failed_) return false;
        if (queue_.size() >= 1024 || line.size() >= 1024 ||
            line.size() + 1 > (16U << 20) - accepted_bytes_) {
            failed_ = true;
            wake_.notify_one();
            return false;
        }
        line.push_back('\n');
        accepted_bytes_ += line.size();
        queue_.push_back(std::move(line));
        wake_.notify_one();
        return true;
    }

    bool close() noexcept {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            closed_ = true;
        }
        wake_.notify_one();
        if (worker_.joinable()) {
            worker_.join();
            if (::close(fd_) != 0) failed_ = true;
        }
        return !failed_;
    }

private:
    void drain() noexcept {
        for (;;) {
            std::string line;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                wake_.wait(lock, [this] { return closed_ || failed_ || !queue_.empty(); });
                if (queue_.empty()) return;
                line = std::move(queue_.front());
                queue_.pop_front();
            }
            std::size_t sent = 0;
            while (sent < line.size()) {
                const auto result = ::write(fd_, line.data() + sent, line.size() - sent);
                if (result < 0 && errno == EINTR) continue;
                if (result <= 0) break;
                sent += static_cast<std::size_t>(result);
            }
            if (sent != line.size() || ::fdatasync(fd_) != 0) {
                std::lock_guard<std::mutex> lock(mutex_);
                failed_ = true;
                return;
            }
        }
    }

    int fd_{-1};
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<std::string> queue_;
    std::size_t accepted_bytes_{0};
    bool closed_{false};
    bool failed_{false};
    std::thread worker_;
};

} // namespace ebc::recording
