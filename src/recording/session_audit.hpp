#pragma once

#include "acquisition/event_block.hpp"
#include "recording/session.hpp"
#include "recording/event_digest.hpp"
#include "timing/clock_model.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <condition_variable>
#include <cmath>
#include <cstdlib>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>

namespace ebc::recording {

struct AuditGnssSample {
    std::int64_t receipt_monotonic_ns{0};
    std::optional<std::int64_t> utc_ns;
    std::optional<std::int64_t> uncertainty_ns;
    int mode{0};
    std::optional<double> latitude_deg;
    std::optional<double> longitude_deg;
    std::optional<double> altitude_msl_m;
    bool time_valid{false};
    bool position_valid{false};
};

struct AuditPpsSample {
    std::uint64_t segment{0};
    std::int64_t camera_us{0};
    std::int64_t receipt_monotonic_ns{0};
    std::optional<std::int64_t> utc_ns;
    std::optional<std::int64_t> uncertainty_ns;
    std::optional<std::int64_t> interval_us;
    std::optional<std::int64_t> jitter_us;
    std::string quality;
    std::string association_status;
};

struct SessionAuditMetrics {
    std::size_t queued_commands{0};
    std::size_t high_water_commands{0};
    std::uint64_t accepted_commands{0};
    std::uint64_t rejected_commands{0};
    bool closed{false};
    bool failed{false};
};

// A bounded, single-consumer audit queue. Acquisition, GPSD and trigger
// callbacks only copy small scalar records into memory; all CSV I/O and fsync
// calls happen on the worker thread.
class ObservationAuditWriter final {
public:
    explicit ObservationAuditWriter(ObservationSession &session,
                                    std::size_t maximum_commands = 8192,
                                    std::int64_t system_anchor_interval_ns =
                                        100'000'000)
        : session_(session), maximum_commands_(maximum_commands),
          system_anchor_interval_ns_(system_anchor_interval_ns) {
        if (maximum_commands_ == 0 || system_anchor_interval_ns_ <= 0) {
            throw std::invalid_argument("invalid observation audit queue limits");
        }
        block_receipts_.exceptions(std::ios::failbit | std::ios::badbit);
        block_receipts_.open(session_.block_receipts_path(), std::ios::binary);
        block_receipts_ << "EBC-RAW-RECEIPTS-1\n";
        worker_ = std::thread([this] { worker_loop(); });
    }

    ObservationAuditWriter(const ObservationAuditWriter &) = delete;
    ObservationAuditWriter &operator=(const ObservationAuditWriter &) = delete;

    ~ObservationAuditWriter() { close(); }

    bool try_block(const acquisition::EventBlockRef &block) noexcept {
        if (!block) {
            return reject("null event block submitted to observation audit");
        }
        Command command;
        command.type = CommandType::Block;
        command.segment = block->metadata().segment;
        command.source_index = block->metadata().first_event_index;
        command.end_source_index = block->end_event_index();
        command.camera_us = block->last_camera_us();
        command.origin_camera_us = block->first_camera_us();
        command.receipt_monotonic_ns = block->metadata().receipt_monotonic_ns;
        command.receipt_utc_ns = block->metadata().receipt_system_utc_ns;
        command.block = block;
        return try_push(std::move(command));
    }

    bool try_gnss(AuditGnssSample sample) noexcept {
        Command command;
        command.type = CommandType::Gnss;
        command.gnss = std::move(sample);
        return try_push(std::move(command));
    }

    bool try_pps(AuditPpsSample sample) noexcept {
        Command command;
        command.type = CommandType::Pps;
        command.pps = std::move(sample);
        return try_push(std::move(command));
    }

    bool try_profile_revision(ProfileRevision sample) noexcept {
        Command command;
        command.type = CommandType::ProfileRevision;
        command.profile_revision = std::move(sample);
        return try_push(std::move(command));
    }

    bool close() noexcept {
        {
            std::lock_guard<std::mutex> guard(mutex_);
            closed_ = true;
        }
        condition_.notify_all();
        if (worker_.joinable()) {
            worker_.join();
        }
        std::lock_guard<std::mutex> guard(mutex_);
        return !failed_;
    }

    SessionAuditMetrics metrics() const {
        std::lock_guard<std::mutex> guard(mutex_);
        return {queue_.size(), high_water_commands_, accepted_commands_,
                rejected_commands_, closed_, failed_};
    }

    EventDigest digest_after_close() const {
        if (worker_.joinable()) throw std::logic_error("audit must be joined before reading digest");
        return digest_;
    }

    std::string error() const {
        std::lock_guard<std::mutex> guard(mutex_);
        return error_.data();
    }

private:
    enum class CommandType { Block, Gnss, Pps, ProfileRevision };
    struct Command {
        CommandType type{CommandType::Block};
        std::uint64_t segment{0};
        std::uint64_t source_index{0};
        std::uint64_t end_source_index{0};
        std::int64_t origin_camera_us{0};
        std::int64_t camera_us{0};
        std::int64_t receipt_monotonic_ns{0};
        std::int64_t receipt_utc_ns{-1};
        AuditGnssSample gnss;
        AuditPpsSample pps;
        ProfileRevision profile_revision;
        acquisition::EventBlockRef block;
    };

    bool reject(const char *reason) noexcept {
        std::lock_guard<std::mutex> guard(mutex_);
        ++rejected_commands_;
        fail_locked(reason);
        condition_.notify_all();
        return false;
    }

    bool try_push(Command command) noexcept {
        std::lock_guard<std::mutex> guard(mutex_);
        const auto bytes = command.block ? command.block->storage_bytes() : command.profile_revision.json.size();
        if (closed_ || failed_ || queue_.size() >= maximum_commands_ ||
            bytes > maximum_block_bytes_ - queued_block_bytes_) {
            ++rejected_commands_;
            fail_locked(closed_ ? "observation audit producer remained active after close"
                                : "observation audit queue capacity exceeded");
            condition_.notify_all();
            return false;
        }
        try {
            queue_.push_back(std::move(command));
        } catch (const std::exception &) {
            ++rejected_commands_;
            fail_locked("observation audit queue allocation failed");
            condition_.notify_all();
            return false;
        }
        ++accepted_commands_;
        queued_block_bytes_ += bytes;
        high_water_commands_ = std::max(high_water_commands_, queue_.size());
        condition_.notify_one();
        return true;
    }

    void fail_locked(const char *reason) noexcept {
        rejected_commands_ += queue_.size();
        queue_.clear();
        queued_block_bytes_ = 0;
        failed_ = true;
        if (error_[0] == '\0') {
            // Reporting memory pressure must not itself allocate and terminate
            // an acquisition callback declared noexcept.
            std::snprintf(error_.data(), error_.size(), "%s", reason);
        }
    }

    void worker_loop() noexcept {
        try {
            while (true) {
                Command command;
                {
                    std::unique_lock<std::mutex> guard(mutex_);
                    condition_.wait(guard, [this] {
                        return closed_ || failed_ || !queue_.empty();
                    });
                    if (failed_ || (closed_ && queue_.empty())) {
                        break;
                    }
                    command = std::move(queue_.front());
                    queue_.pop_front();
                    queued_block_bytes_ -= command.block ? command.block->storage_bytes() : command.profile_revision.json.size();
                }
                process(command);
            }
            std::lock_guard<std::mutex> guard(mutex_);
            if (!failed_) {
                finish_segment();
                block_receipts_.close();
                session_.seal_block_receipts();
            }
        } catch (const std::exception &failure) {
            std::lock_guard<std::mutex> guard(mutex_);
            fail_locked(failure.what());
        }
    }

    void process(const Command &command) {
        switch (command.type) {
        case CommandType::ProfileRevision:
            session_.append_detection_revision(command.profile_revision);
            break;
        case CommandType::Block:
            process_block(command);
            break;
        case CommandType::Gnss:
            session_.append_gnss(
                command.gnss.receipt_monotonic_ns, command.gnss.utc_ns,
                command.gnss.uncertainty_ns, command.gnss.mode,
                command.gnss.latitude_deg, command.gnss.longitude_deg,
                command.gnss.altitude_msl_m, command.gnss.time_valid,
                command.gnss.position_valid);
            break;
        case CommandType::Pps:
            session_.append_pps(
                command.pps.segment, command.pps.camera_us,
                command.pps.receipt_monotonic_ns, command.pps.utc_ns,
                command.pps.uncertainty_ns, command.pps.interval_us,
                command.pps.jitter_us, command.pps.quality,
                command.pps.association_status);
            break;
        }
    }

    void process_block(const Command &command) {
        if (digest_.count == 0) digest_.first_source = command.source_index;
        if (command.source_index != digest_.first_source + digest_.count)
            throw std::runtime_error("noncontiguous RAW audit event indices");
        for (const auto &event : command.block->events())
            digest_.add(event.camera_us, event.x, event.y, event.polarity);
        const bool new_segment = !have_segment_ || current_segment_ != command.segment;
        const auto timing = timeline_.observe_block(command.source_index,
            command.end_source_index - command.source_index, command.origin_camera_us,
            command.camera_us, command.receipt_monotonic_ns, command.receipt_utc_ns, new_segment);
        write_block_receipt(command, timing.host_clock_step);
        if (new_segment) {
            finish_segment();
            have_segment_ = true;
            current_segment_ = command.segment;
            segment_origin_camera_us_ = command.origin_camera_us;
            segment_start_source_index_ = command.source_index;
            segment_end_source_index_ = command.end_source_index;
            segment_start_us_ = timing.first_session_us;
            have_system_anchor_ = false;
        } else {
            segment_end_source_index_ = command.end_source_index;
        }

        last_block_ = command;
        last_block_.block.reset();

        const bool anchor_due =
            !have_system_anchor_ ||
            command.receipt_monotonic_ns - last_anchor_monotonic_ns_ >=
                system_anchor_interval_ns_;
        if (!anchor_due || command.receipt_utc_ns < 0) {
            return;
        }
        std::optional<double> rate;
        if (last_diagnostic_receipt_ns_ >= 0 && command.receipt_monotonic_ns > last_diagnostic_receipt_ns_)
            rate = static_cast<double>(digest_.count - last_diagnostic_count_) * 1e9 /
                   (command.receipt_monotonic_ns - last_diagnostic_receipt_ns_);
        double queue_fill;
        {
            std::lock_guard<std::mutex> guard(mutex_);
            queue_fill = static_cast<double>(queued_block_bytes_) / maximum_block_bytes_;
        }
        session_.append_raw_diagnostics(command.receipt_monotonic_ns, command.segment,
                                        command.camera_us, rate, queue_fill);
        last_diagnostic_receipt_ns_ = command.receipt_monotonic_ns;
        last_diagnostic_count_ = digest_.count;
        write_system_anchor(command);
    }

    void write_block_receipt(const Command &command, bool host_step) {
        const std::array<std::uint64_t, 7> values{command.segment, command.source_index,
            command.end_source_index - command.source_index,
            static_cast<std::uint64_t>(command.camera_us),
            static_cast<std::uint64_t>(command.receipt_monotonic_ns),
            static_cast<std::uint64_t>(command.receipt_utc_ns), host_step ? 1ULL : 0ULL};
        std::array<char, 56> row{};
        for (std::size_t field = 0; field < values.size(); ++field)
            for (std::size_t byte = 0; byte < 8; ++byte)
                row[field * 8 + byte] = static_cast<char>((values[field] >> (byte * 8)) & 0xff);
        block_receipts_.write(row.data(), row.size());
    }

    void write_system_anchor(const Command &command) {
        bool host_step = false;
        if (have_system_anchor_) {
            const long double monotonic_delta =
                static_cast<long double>(command.receipt_monotonic_ns) -
                static_cast<long double>(last_anchor_monotonic_ns_);
            const long double utc_delta =
                static_cast<long double>(command.receipt_utc_ns) -
                static_cast<long double>(last_anchor_utc_ns_);
            host_step = std::fabs(utc_delta - monotonic_delta) > 1'000'000.0L;
        }
        session_.append_system_clock(
            command.segment, command.end_source_index - 1, command.camera_us,
            command.receipt_monotonic_ns, command.receipt_utc_ns, host_step);
        have_system_anchor_ = true;
        last_anchor_monotonic_ns_ = command.receipt_monotonic_ns;
        last_anchor_utc_ns_ = command.receipt_utc_ns;
        last_anchor_source_index_ = command.end_source_index - 1;
    }

    void finish_segment() {
        if (!have_segment_) {
            return;
        }
        if (last_block_.receipt_utc_ns >= 0 &&
            (!have_system_anchor_ || last_anchor_source_index_ !=
                                         last_block_.end_source_index - 1)) {
            write_system_anchor(last_block_);
        }
        session_.append_timing_segment(
            current_segment_, segment_origin_camera_us_, segment_start_us_,
            segment_start_source_index_, segment_end_source_index_);
        have_segment_ = false;
    }

    ObservationSession &session_;
    const std::size_t maximum_commands_;
    const std::int64_t system_anchor_interval_ns_;
    mutable std::mutex mutex_;
    std::condition_variable condition_;
    std::deque<Command> queue_;
    static constexpr std::size_t maximum_block_bytes_ = 64 * 1024 * 1024;
    std::size_t queued_block_bytes_{0};
    EventDigest digest_;
    std::int64_t last_diagnostic_receipt_ns_{-1};
    std::uint64_t last_diagnostic_count_{0};
    std::thread worker_;
    std::size_t high_water_commands_{0};
    std::uint64_t accepted_commands_{0};
    std::uint64_t rejected_commands_{0};
    bool closed_{false};
    bool failed_{false};
    std::array<char, 512> error_{};

    timing::SessionTimeline timeline_{1'000'000, false};
    std::ofstream block_receipts_;
    bool have_segment_{false};
    std::uint64_t current_segment_{0};
    std::int64_t segment_origin_camera_us_{0};
    std::int64_t segment_start_us_{0};
    std::uint64_t segment_start_source_index_{0};
    std::uint64_t segment_end_source_index_{0};
    bool have_system_anchor_{false};
    Command last_block_;
    std::uint64_t last_anchor_source_index_{0};
    std::int64_t last_anchor_monotonic_ns_{0};
    std::int64_t last_anchor_utc_ns_{0};
};

} // namespace ebc::recording
