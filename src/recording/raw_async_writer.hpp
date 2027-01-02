#pragma once

#include <algorithm>
#include <condition_variable>
#include <chrono>
#include <optional>
#include "performance/monitor.hpp"
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace ebc::recording {

// Writes an SDK-generated RAW header followed by unchanged transport bytes.
// Unlike the SDK writer's internal task queue, this queue has a hard budget,
// including the chunk currently blocked in write().
class RawAsyncWriter final {
public:
    struct Metrics {
        std::size_t bytes{0};
        std::size_t high_water{0};
        std::uint64_t written_bytes{0};
        bool failed{false};
        std::size_t buffers{0};
        std::size_t high_water_buffers{0};
        std::optional<std::int64_t> oldest_monotonic_ns;
        std::optional<performance::StageSample> last_written;
    };

    RawAsyncWriter(const std::filesystem::path &path, const std::string &raw_header,
                   std::size_t capacity = 64 * 1024 * 1024)
        : capacity_(capacity), path_(path) {
        if (capacity_ == 0) throw std::invalid_argument("RAW queue capacity is zero");
        output_.exceptions(std::ios::failbit | std::ios::badbit);
        output_.open(path, std::ios::binary | std::ios::out);
        output_ << raw_header;
        worker_ = std::thread([this] { drain(); });
    }

    ~RawAsyncWriter() {
        try { close(); } catch (...) {}
    }

    bool try_buffer(const std::uint8_t *data, std::size_t size,
                    std::optional<performance::StageSample> decoded = {}) {
        if (!size) return true;
        std::lock_guard<std::mutex> guard(mutex_);
        if (closed_ || failed_) return false;
        if (size > capacity_ - bytes_ || queue_.size() + in_flight_.has_value() >= maximum_buffers) {
            fail_locked("RAW recording queue exhausted");
            return false;
        }
        try {
            queue_.push_back({std::vector<std::uint8_t>(data, data + size), steady_ns(), decoded});
        } catch (...) {
            fail_locked("RAW recording buffer allocation failed");
            return false;
        }
        bytes_ += size;
        high_water_ = std::max(high_water_, bytes_);
        high_water_buffers_ = std::max(high_water_buffers_, queue_.size() + in_flight_.has_value());
        ready_.notify_one();
        return true;
    }

    void close() {
        {
            std::lock_guard<std::mutex> guard(mutex_);
            closed_ = true;
            ready_.notify_one();
        }
        if (worker_.joinable()) worker_.join();
        if (failed_) throw std::runtime_error(error_);
    }

    Metrics metrics() const {
        std::lock_guard<std::mutex> guard(mutex_);
        auto oldest = in_flight_;
        if (!oldest && !queue_.empty()) oldest = queue_.front().queued_ns;
        return {bytes_, high_water_, written_bytes_, failed_, queue_.size() + in_flight_.has_value(),
                high_water_buffers_, oldest, last_written_};
    }

    static constexpr std::size_t maximum_buffers = 4096;
    std::size_t capacity() const noexcept { return capacity_; }
    const std::filesystem::path &path() const noexcept { return path_; }

private:
    struct Buffer {
        std::vector<std::uint8_t> bytes;
        std::int64_t queued_ns{0};
        std::optional<performance::StageSample> decoded;
    };

    static std::int64_t steady_ns() {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    void fail_locked(const char *reason) {
        failed_ = true;
        error_ = reason;
        for (const auto &buffer : queue_) bytes_ -= buffer.bytes.size();
        queue_.clear();
        ready_.notify_one();
    }

    void drain() noexcept {
        try {
            while (true) {
                Buffer buffer;
                {
                    std::unique_lock<std::mutex> guard(mutex_);
                    ready_.wait(guard, [this] { return failed_ || closed_ || !queue_.empty(); });
                    if (failed_ || queue_.empty()) break;
                    buffer = std::move(queue_.front());
                    queue_.pop_front();
                    in_flight_ = buffer.queued_ns;
                }
                const auto size = buffer.bytes.size();
                try {
                    output_.write(reinterpret_cast<const char *>(buffer.bytes.data()), size);
                } catch (...) {
                    std::lock_guard<std::mutex> guard(mutex_);
                    bytes_ -= size;
                    in_flight_.reset();
                    throw;
                }
                // Release the in-flight allocation before returning its budget.
                std::vector<std::uint8_t>().swap(buffer.bytes);
                std::lock_guard<std::mutex> guard(mutex_);
                bytes_ -= size;
                written_bytes_ += size;
                in_flight_.reset();
                if (buffer.decoded) {
                    written_events_ += buffer.decoded->total_events;
                    last_written_ = *buffer.decoded;
                    last_written_->total_events = written_events_;
                    last_written_->monotonic_ns = steady_ns();
                }
            }
            output_.close();
        } catch (const std::exception &error) {
            std::lock_guard<std::mutex> guard(mutex_);
            fail_locked(error.what());
        }
    }

    const std::size_t capacity_;
    const std::filesystem::path path_;
    mutable std::mutex mutex_;
    std::condition_variable ready_;
    std::deque<Buffer> queue_;
    std::ofstream output_;
    std::thread worker_;
    std::string error_;
    std::size_t bytes_{0};
    std::size_t high_water_{0};
    std::uint64_t written_bytes_{0};
    std::uint64_t written_events_{0};
    std::size_t high_water_buffers_{0};
    std::optional<std::int64_t> in_flight_;
    std::optional<performance::StageSample> last_written_;
    bool closed_{false};
    bool failed_{false};
};

} // namespace ebc::recording
