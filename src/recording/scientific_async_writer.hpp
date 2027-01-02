#pragma once

#include "detection/spatiotemporal.hpp"
#include "recording/scientific_writer.hpp"
#include "recording/triggered_windows.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cmath>
#include <deque>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>

namespace ebc::recording {

struct ScientificWriterMetrics {
    std::size_t queued_commands{0};
    std::size_t queued_bytes{0};
    std::size_t high_water_commands{0};
    std::size_t high_water_bytes{0};
    std::uint64_t accepted_commands{0};
    std::uint64_t rejected_commands{0};
    std::uint64_t accepted_events{0};
    std::uint64_t rejected_events{0};
    std::uint64_t written_events{0};
    bool closed{false};
    bool failed{false};
    bool finalized{false};
    std::optional<std::int64_t> oldest_monotonic_ns;
    std::optional<performance::StageSample> last_written;
    std::size_t in_flight_bytes{0};
};

struct ScientificWriterInitialMetadata {
    std::string camera_configuration_json{"{}"};
    std::string filter_configuration_json{"{}"};
    std::string observation_json{"{}"};
};

struct ScientificGnssSample {
    std::int64_t receipt_monotonic_ns{0};
    std::int64_t utc_ns{0};
    // -1 means GPSD did not provide a defensible time uncertainty.
    std::int64_t uncertainty_ns{-1};
    std::int64_t mode{0};
    // INT64_MIN means that the corresponding position field was unavailable.
    std::int64_t latitude_nanodeg{std::numeric_limits<std::int64_t>::min()};
    std::int64_t longitude_nanodeg{std::numeric_limits<std::int64_t>::min()};
    std::int64_t altitude_mm{std::numeric_limits<std::int64_t>::min()};
};

struct ScientificPpsAnchor {
    std::uint64_t segment{0};
    std::int64_t camera_us{0};
    std::int64_t utc_ns{0};
    std::int64_t uncertainty_ns{0};
    std::int64_t interval_us{0};
    std::int64_t jitter_us{0};
    std::int64_t quality_code{0};
};

// Bounded single-consumer publication queue. The science worker submits
// metadata and immutable event slices without performing HDF5 calls. Queue
// rejection and writer failure are explicit integrity failures.
class ScientificAsyncWriter final {
public:
    ScientificAsyncWriter(const std::filesystem::path &path, std::uint16_t width,
                          std::uint16_t height, std::size_t maximum_commands,
                          std::size_t maximum_bytes, int compression = 1,
                          ScientificWriterInitialMetadata metadata = {},
                          std::chrono::milliseconds writer_test_stall = {})
        : maximum_commands_(maximum_commands), maximum_bytes_(maximum_bytes),
          writer_test_stall_(writer_test_stall),
          writer_(make_writer(path, width, height, maximum_commands,
                              maximum_bytes, compression, std::move(metadata))) {
        worker_ = std::thread([this] { worker_loop(); });
    }

    ScientificAsyncWriter(const ScientificAsyncWriter &) = delete;
    ScientificAsyncWriter &operator=(const ScientificAsyncWriter &) = delete;

    ~ScientificAsyncWriter() {
        bool needs_abort = false;
        {
            std::lock_guard<std::mutex> guard(mutex_);
            needs_abort = !closed_ && !finalized_ && !failed_;
        }
        if (needs_abort) {
            abort("scientific writer destroyed without explicit close");
        }
        close();
    }

    bool try_detection_gap(const performance::DetectionGap &gap) {
        Command command;
        command.type = CommandType::DetectionGap;
        command.detection_gap = gap;
        command.bytes = sizeof(Command);
        return try_push(std::move(command));
    }

    bool try_overload_change(std::array<std::int64_t, 7> fields) {
        Command command;
        command.type = CommandType::OverloadChange;
        command.overload_change = fields;
        command.bytes = sizeof(Command);
        return try_push(std::move(command));
    }

    bool try_begin_segment(std::uint64_t segment, std::int64_t origin_camera_us,
                           std::int64_t session_start_us,
                           std::uint64_t first_source_index) {
        Command command;
        command.type = CommandType::BeginSegment;
        command.segment = segment;
        command.first_time = origin_camera_us;
        command.second_time = session_start_us;
        command.first_source = first_source_index;
        command.bytes = sizeof(Command);
        return try_push(std::move(command));
    }

    bool try_candidate(const detection::Candidate &candidate) {
        Command command;
        command.type = CommandType::Candidate;
        command.candidate = candidate;
        command.bytes = sizeof(Command);
        return try_push(std::move(command));
    }

    bool try_external_trigger(std::int64_t segment_hint, std::int64_t camera_us,
                               std::int64_t channel, std::int64_t polarity,
                               std::int64_t receipt_monotonic_ns) {
        Command command;
        command.type = CommandType::ExternalTrigger;
        command.trigger = {segment_hint, camera_us, channel, polarity, receipt_monotonic_ns};
        command.bytes = sizeof(Command);
        return try_push(std::move(command));
    }

    bool try_profile_revision(ProfileRevision revision) {
        Command command;
        command.type = CommandType::ProfileRevision;
        command.bytes = sizeof(Command) + revision.json.capacity();
        command.profile_revision = std::move(revision);
        return try_push(std::move(command));
    }

    bool try_lunar_flash(detection::LunarFlash flash) {
        Command command;
        command.type = CommandType::LunarFlash;
        command.bytes = sizeof(Command) + flash.profile_id.capacity() +
            flash.on_counts_by_window.capacity() * sizeof(std::size_t) +
            flash.trial_windows_us.capacity() * sizeof(std::int64_t);
        command.lunar_flash = std::move(flash);
        return try_push(std::move(command));
    }

    bool try_meteor_track(detection::MeteorTrack track) {
        Command command;
        command.type = CommandType::MeteorTrack;
        command.bytes = sizeof(Command) + track.profile_id.capacity();
        command.meteor_track = std::move(track);
        return try_push(std::move(command));
    }

    bool try_window(MaterializedTriggerWindow window) {
        Command command;
        command.type = CommandType::Window;
        command.event_count = window.event_count();
        command.window = std::move(window);
        command.bytes = referenced_bytes(command.window);
        return try_push(std::move(command));
    }

    // Continuous recordings already contain every source event. Preserve the
    // detection-window audit row without appending duplicate event payloads or
    // retaining ring-buffer blocks in the writer queue.
    bool try_window_metadata(MaterializedTriggerWindow window) {
        Command command;
        command.type = CommandType::WindowMetadata;
        window.slices.clear();
        window.pins.clear();
        command.window = std::move(window);
        command.bytes = referenced_bytes(command.window);
        return try_push(std::move(command));
    }

    bool try_block(acquisition::EventBlockRef block, bool include_timing_receipt = false) {
        if (!block) {
            return false;
        }
        Command command;
        command.type = CommandType::ContinuousBlock;
        command.event_count = block->events().size();
        command.bytes = block->storage_bytes();
        command.include_timing_receipt = include_timing_receipt;
        command.block = std::move(block);
        return try_push(std::move(command));
    }

    bool try_end_segment(std::uint64_t segment,
                         std::uint64_t last_source_index_exclusive) {
        Command command;
        command.type = CommandType::EndSegment;
        command.segment = segment;
        command.last_source = last_source_index_exclusive;
        command.bytes = sizeof(Command);
        return try_push(std::move(command));
    }

    bool try_system_receipt(const acquisition::EventBlockRef &block) {
        if (!block) {
            return false;
        }
        Command command;
        command.type = CommandType::SystemReceipt;
        const auto &meta = block->metadata();
        command.receipt = {meta.segment, meta.first_event_index, block->events().size(),
            block->last_camera_us(), meta.receipt_monotonic_ns, meta.receipt_system_utc_ns};
        command.bytes = sizeof(Command);
        return try_push(std::move(command));
    }

    bool try_gnss(ScientificGnssSample sample) {
        Command command;
        command.type = CommandType::Gnss;
        command.gnss = sample;
        command.bytes = sizeof(Command);
        return try_push(std::move(command));
    }

    bool try_pps(ScientificPpsAnchor anchor) {
        Command command;
        command.type = CommandType::Pps;
        command.pps = anchor;
        command.bytes = sizeof(Command);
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
        if (failed_ && !finalized_ && !failure_audit_attempted_) {
            failure_audit_attempted_ = true;
            try {
                persist_failure_locked();
            } catch (const std::exception &failure) {
                error_ += "; could not persist HDF5 failure audit: ";
                error_ += failure.what();
            }
        }
        return finalized_ && !failed_;
    }

    // Conservatively prevents publication after an upstream acquisition,
    // queue, processing, or disk-integrity failure. The partial file remains
    // available for forensic recovery and is never labelled complete.
    void abort(std::string reason) noexcept {
        std::lock_guard<std::mutex> guard(mutex_);
        if (finalized_ || failed_) {
            return;
        }
        reject_queued_locked(reason.empty() ? "scientific recording aborted"
                                            : reason.c_str());
        condition_.notify_all();
    }

    bool failed() const noexcept { return failed_.load(std::memory_order_acquire); }

    ScientificWriterMetrics metrics() const {
        std::lock_guard<std::mutex> guard(mutex_);
        return {queue_.size(), bytes_, high_water_commands_, high_water_bytes_,
                accepted_commands_, rejected_commands_, accepted_events_,
                rejected_events_, written_events_, closed_, failed_, finalized_,
                oldest_locked(), last_written_, in_flight_bytes_};
    }

    std::string error() const {
        std::lock_guard<std::mutex> guard(mutex_);
        return error_;
    }

private:
    enum class CommandType {
        DetectionGap,
        OverloadChange,
        BeginSegment,
        Candidate,
        Window,
        WindowMetadata,
        ContinuousBlock,
        EndSegment,
        SystemReceipt,
        Gnss,
        Pps,
        ProfileRevision,
        MeteorTrack,
        LunarFlash,
        ExternalTrigger,
    };

    struct SystemReceipt {
        std::uint64_t segment, first_source, count;
        std::int64_t last_camera_us, monotonic_ns, utc_ns;
    };

    // Grow a queued run of consecutive receipts without crossing any other
    // command. Keep the first row inline for the usual one-row dequeue.
    static constexpr std::size_t maximum_receipts = 64;
    using ReceiptTail = std::array<SystemReceipt, maximum_receipts - 1>;

    enum class AbandonedKind { Payload = 0, TriggerWindow = 1, SystemReceipt = 2 };
    static constexpr std::size_t maximum_abandoned_ranges = 64;

    struct AbandonedRange {
        AbandonedKind kind;
        std::uint64_t segment;
        std::optional<std::uint64_t> first_source, end_source;
        std::optional<std::int64_t> first_camera_us, last_camera_us;
    };

    struct Command {
        std::int64_t queued_ns{0};
        performance::DetectionGap detection_gap{};
        std::array<std::int64_t, 7> overload_change{};
        CommandType type{CommandType::BeginSegment};
        std::uint64_t segment{0};
        std::int64_t first_time{0};
        std::int64_t second_time{0};
        std::uint64_t first_source{0};
        std::uint64_t last_source{0};
        std::uint64_t event_count{0};
        SystemReceipt receipt{};
        std::unique_ptr<ReceiptTail> receipt_tail;
        std::size_t extra_receipts{0};
        bool include_timing_receipt{false};
        ScientificGnssSample gnss;
        ScientificPpsAnchor pps;
        std::array<std::int64_t, 5> trigger{};
        std::size_t bytes{0};
        std::optional<detection::Candidate> candidate;
        ProfileRevision profile_revision;
        std::optional<detection::MeteorTrack> meteor_track;
        std::optional<detection::LunarFlash> lunar_flash;
        MaterializedTriggerWindow window;
        acquisition::EventBlockRef block;
    };

    static std::unique_ptr<scientific::Writer>
    make_writer(const std::filesystem::path &path, std::uint16_t width,
                std::uint16_t height, std::size_t maximum_commands,
                std::size_t maximum_bytes, int compression,
                ScientificWriterInitialMetadata metadata) {
        if (maximum_commands == 0 || maximum_bytes == 0) {
            throw std::invalid_argument("invalid scientific writer queue limits");
        }
        auto writer = std::make_unique<scientific::Writer>(path, width, height,
                                                           compression);
        writer->set_camera_configuration(metadata.camera_configuration_json);
        writer->set_filter_configuration(metadata.filter_configuration_json);
        writer->set_observation_metadata(metadata.observation_json);
        return writer;
    }

    static std::size_t referenced_bytes(const MaterializedTriggerWindow &window) {
        std::unordered_set<const acquisition::EventBlock *> unique;
        std::size_t bytes = sizeof(Command) +
                            window.candidate_ids.capacity() * sizeof(std::uint64_t) +
                            window.slices.capacity() * sizeof(EventSlice) +
                            window.missing_coverage.capacity() * sizeof(MaterializedTriggerWindow::MissingCoverage) +
                            window.pins.capacity() * sizeof(acquisition::PinnedWindow);
        for (const auto &pin : window.pins) {
            bytes += pin.blocks.capacity() * sizeof(acquisition::EventBlockRef) +
                     pin.gaps.capacity() * sizeof(acquisition::RingGap);
            for (const auto &block : pin.blocks) {
                if (!unique.insert(block.get()).second) continue;
                if (block->storage_bytes() > std::numeric_limits<std::size_t>::max() - bytes)
                    return std::numeric_limits<std::size_t>::max();
                bytes += block->storage_bytes();
            }
        }
        for (const auto &slice : window.slices) {
            if (slice.block && unique.insert(slice.block.get()).second) {
                if (slice.block->storage_bytes() >
                    std::numeric_limits<std::size_t>::max() - bytes) {
                    return std::numeric_limits<std::size_t>::max();
                }
                bytes += slice.block->storage_bytes();
            }
        }
        return bytes;
    }

    static std::int64_t steady_ns() {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    std::optional<std::int64_t> oldest_locked() const {
        if (in_flight_ns_) return in_flight_ns_;
        if (!queue_.empty()) return queue_.front().queued_ns;
        return std::nullopt;
    }

    bool try_extend_receipts_locked(const Command &command) {
        if (queue_.empty() || command.type != CommandType::SystemReceipt) return false;
        auto &tail = queue_.back();
        if (tail.type != CommandType::SystemReceipt ||
            tail.extra_receipts == maximum_receipts - 1) return false;
        if (!tail.receipt_tail) {
            if (sizeof(ReceiptTail) > maximum_bytes_ - bytes_) return false;
            tail.receipt_tail = std::make_unique<ReceiptTail>();
            tail.bytes += sizeof(ReceiptTail);
            bytes_ += sizeof(ReceiptTail);
            high_water_bytes_ = std::max(high_water_bytes_, bytes_);
        }
        (*tail.receipt_tail)[tail.extra_receipts++] = command.receipt;
        ++accepted_commands_;
        return true;
    }

    bool try_push(Command command) {
        std::lock_guard<std::mutex> guard(mutex_);
        if (closed_) {
            ++rejected_commands_;
            rejected_events_ += command.event_count;
            if (!finalized_) {
                reject_queued_locked("scientific writer closed while producers remained active", &command);
            }
            return false;
        }
        if (!failed_ && try_extend_receipts_locked(command)) return true;
        if (failed_ || command.bytes > maximum_bytes_ ||
            queue_.size() >= maximum_commands_ ||
            command.bytes > maximum_bytes_ - bytes_) {
            ++rejected_commands_;
            rejected_events_ += command.event_count;
            reject_queued_locked("scientific writer queue capacity exceeded", &command);
            condition_.notify_all();
            return false;
        }
        command.queued_ns = steady_ns();
        bytes_ += command.bytes;
        accepted_events_ += command.event_count;
        ++accepted_commands_;
        queue_.push_back(std::move(command));
        high_water_commands_ = std::max(high_water_commands_, queue_.size());
        high_water_bytes_ = std::max(high_water_bytes_, bytes_);
        condition_.notify_one();
        return true;
    }

    void add_abandoned_locked(AbandonedRange range) {
        // Merge only exact, adjacent source-keyed commands. A window or
        // metadata command interleaved in FIFO order can break the run.
        if (abandoned_size_) {
            auto &last = abandoned_[abandoned_size_ - 1];
            if (range.kind != AbandonedKind::TriggerWindow &&
                last.kind == range.kind && last.segment == range.segment &&
                last.end_source && last.end_source == range.first_source) {
                last.end_source = range.end_source;
                last.last_camera_us = range.last_camera_us;
                return;
            }
        }
        if (abandoned_size_ == abandoned_.size()) {
            ++unlisted_abandoned_ranges_;
            return;
        }
        abandoned_[abandoned_size_++] = range;
    }

    void record_abandoned_locked(const Command &command) {
        if (command.type == CommandType::ContinuousBlock) {
            const auto &block = *command.block;
            add_abandoned_locked({AbandonedKind::Payload, block.metadata().segment,
                block.metadata().first_event_index, block.end_event_index(),
                block.first_camera_us(), block.last_camera_us()});
        } else if (command.type == CommandType::Window) {
            const auto &window = command.window;
            add_abandoned_locked({AbandonedKind::TriggerWindow, window.segment,
                window.source_range_known ? std::optional{window.first_source_index} : std::nullopt,
                window.source_range_known ? std::optional{window.last_source_index_exclusive} : std::nullopt,
                window.begin_camera_us, window.end_camera_us_exclusive - 1});
        } else if (command.type == CommandType::SystemReceipt) {
            const auto record = [this](const SystemReceipt &receipt) {
                add_abandoned_locked({AbandonedKind::SystemReceipt, receipt.segment,
                    receipt.first_source, receipt.first_source + receipt.count,
                    std::nullopt, receipt.last_camera_us});
            };
            record(command.receipt);
            for (std::size_t i = 0; i < command.extra_receipts; ++i) record((*command.receipt_tail)[i]);
        }
    }

    void reject_queued_locked(const char *reason, const Command *rejected = nullptr) {
        for (const auto &queued : queue_) {
            rejected_commands_ += 1 + queued.extra_receipts;
            rejected_events_ += queued.event_count;
            record_abandoned_locked(queued);
        }
        if (rejected) record_abandoned_locked(*rejected);
        queue_.clear();
        bytes_ = 0;
        failed_ = true;
        if (error_.empty()) {
            error_ = reason;
        }
    }

    void persist_failure_locked() {
        const auto signed_index = [](std::uint64_t value) {
            return value <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())
                ? static_cast<std::int64_t>(value) : -1;
        };
        std::array<scientific::Writer::FailureRange, maximum_abandoned_ranges> rows;
        for (std::size_t i = 0; i < abandoned_size_; ++i) {
            const auto &range = abandoned_[i];
            rows[i] = {static_cast<std::int64_t>(range.kind), signed_index(range.segment),
                range.first_source ? signed_index(*range.first_source) : -1,
                range.end_source ? signed_index(*range.end_source) : -1,
                range.first_camera_us.value_or(-1), range.last_camera_us.value_or(-1)};
        }
        writer_->record_failure(error_, {signed_index(rejected_commands_), signed_index(rejected_events_),
            signed_index(unlisted_abandoned_ranges_)}, rows.data(), abandoned_size_);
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
                    bytes_ -= command.bytes;
                    in_flight_bytes_ = command.bytes;
                    in_flight_ns_ = command.queued_ns;
                }
                if (writer_test_stall_.count() &&
                    (command.type == CommandType::ContinuousBlock || command.type == CommandType::Window)) {
                    std::this_thread::sleep_for(writer_test_stall_);
                    writer_test_stall_ = {};
                }
                if (command.type == CommandType::ContinuousBlock) {
                    write_continuous_batch(command);
                } else {
                    process(command);
                }
                std::lock_guard<std::mutex> guard(mutex_);
                in_flight_bytes_ = 0;
                in_flight_ns_.reset();
            }
            {
                std::lock_guard<std::mutex> guard(mutex_);
                if (failed_) {
                    return;
                }
            }
            writer_->finalize();
            std::lock_guard<std::mutex> guard(mutex_);
            finalized_ = true;
        } catch (const std::exception &failure) {
            std::lock_guard<std::mutex> guard(mutex_);
            in_flight_bytes_ = 0;
            in_flight_ns_.reset();
            reject_queued_locked(failure.what());
        }
    }

    void write_continuous_batch(Command &command) {
        constexpr std::size_t maximum_blocks = 64;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1);
        std::uint64_t events = 0;
        writer_->begin_event_batch();
        for (std::size_t block = 0; ; ++block) {
            writer_->append(command.block);
            const auto &meta = command.block->metadata();
            if (command.include_timing_receipt) {
                writer_->add_system_receipt(meta.segment, meta.first_event_index,
                    command.event_count, command.block->last_camera_us(),
                    meta.receipt_monotonic_ns, meta.receipt_system_utc_ns);
            }
            events += command.event_count;
            if (block + 1 == maximum_blocks) break;

            std::unique_lock<std::mutex> guard(mutex_);
            condition_.wait_until(guard, deadline, [this] {
                return closed_ || failed_ || !queue_.empty();
            });
            if (failed_ || queue_.empty() || queue_.front().type != CommandType::ContinuousBlock)
                break;
            if (std::chrono::steady_clock::now() >= deadline) break;
            command = std::move(queue_.front());
            queue_.pop_front();
            bytes_ -= command.bytes;
            in_flight_bytes_ = command.bytes;
        }
        writer_->end_event_batch();
        std::lock_guard<std::mutex> guard(mutex_);
        written_events_ += events;
        last_written_ = performance::StageSample{command.block->metadata().segment,
            command.block->last_camera_us(), steady_ns(), written_events_};
    }

    void process(const Command &command) {
        switch (command.type) {
        case CommandType::DetectionGap:
            writer_->add_detection_gap(command.detection_gap);
            break;
        case CommandType::OverloadChange:
            writer_->add_overload_change(command.overload_change);
            break;
        case CommandType::ExternalTrigger:
            writer_->add_external_trigger(command.trigger[0], command.trigger[1], command.trigger[2],
                                          command.trigger[3], command.trigger[4]);
            break;
        case CommandType::LunarFlash:
            writer_->add_lunar_flash(*command.lunar_flash);
            break;
        case CommandType::MeteorTrack:
            writer_->add_meteor_track(*command.meteor_track);
            break;
        case CommandType::ProfileRevision:
            writer_->add_profile_revision(command.profile_revision);
            break;
        case CommandType::BeginSegment:
            writer_->begin_segment(command.segment, command.first_time,
                                   command.second_time, command.first_source);
            break;
        case CommandType::Candidate: {
            const auto &candidate = *command.candidate;
            if (!std::isfinite(candidate.centroid_x) ||
                !std::isfinite(candidate.centroid_y) || candidate.centroid_x < 0 ||
                candidate.centroid_y < 0 ||
                candidate.centroid_x > std::numeric_limits<std::uint16_t>::max() - 0.5 ||
                candidate.centroid_y > std::numeric_limits<std::uint16_t>::max() - 0.5) {
                throw std::invalid_argument("invalid detection centroid");
            }
            writer_->add_candidate(
                candidate.segment, candidate.last_us,
                static_cast<std::uint16_t>(std::llround(candidate.centroid_x)),
                static_cast<std::uint16_t>(std::llround(candidate.centroid_y)),
                static_cast<std::int64_t>(candidate.supported_events),
                static_cast<std::int64_t>(candidate.unique_pixels),
                candidate.bin_end_us - candidate.bin_begin_us,
                static_cast<std::int64_t>(candidate.profile_revision));
            break;
        }
        case CommandType::Window:
            write_window(command.window, true);
            break;
        case CommandType::WindowMetadata:
            write_window(command.window, false);
            break;
        case CommandType::ContinuousBlock:
            throw std::logic_error("continuous block bypassed batch writer");
        case CommandType::EndSegment:
            writer_->end_segment(command.segment, command.last_source);
            break;
        case CommandType::SystemReceipt: {
            const auto write = [this](const SystemReceipt &receipt) {
                writer_->add_system_receipt(receipt.segment, receipt.first_source, receipt.count,
                    receipt.last_camera_us, receipt.monotonic_ns, receipt.utc_ns);
            };
            if (command.extra_receipts) writer_->begin_event_batch();
            write(command.receipt);
            for (std::size_t i = 0; i < command.extra_receipts; ++i) write((*command.receipt_tail)[i]);
            if (command.extra_receipts) writer_->end_event_batch();
            break;
        }
        case CommandType::Gnss:
            writer_->add_gnss(
                command.gnss.receipt_monotonic_ns, command.gnss.utc_ns,
                command.gnss.uncertainty_ns, command.gnss.mode,
                command.gnss.latitude_nanodeg, command.gnss.longitude_nanodeg,
                command.gnss.altitude_mm);
            break;
        case CommandType::Pps:
            writer_->add_pps(
                command.pps.segment, command.pps.camera_us,
                command.pps.utc_ns, command.pps.uncertainty_ns,
                command.pps.interval_us, command.pps.jitter_us,
                command.pps.quality_code);
            break;
        }
    }

    void write_window(const MaterializedTriggerWindow &window,
                      bool include_events) {
        if (window.source_range_known &&
            (window.first_source_index >
                 static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) ||
             window.last_source_index_exclusive >
                 static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))) {
            throw std::overflow_error("trigger window source index overflow");
        }
        std::int64_t integrity_flags = 0;
        integrity_flags |= window.software_coverage_complete ? 1 : 0;
        integrity_flags |= window.known_gap ? 2 : 0;
        integrity_flags |= window.prehistory_truncated ? 4 : 0;
        integrity_flags |= window.end_truncated ? 8 : 0;
        integrity_flags |= window.source_range_known ? 16 : 0;
        const auto first_source = window.source_range_known
                                      ? static_cast<std::int64_t>(window.first_source_index)
                                      : -1;
        const auto last_source =
            window.source_range_known
                ? static_cast<std::int64_t>(window.last_source_index_exclusive)
                : -1;
        const auto window_row = writer_->add_trigger_window(
            window.segment, window.begin_camera_us,
            window.end_camera_us_exclusive,
            window.available_end_camera_us_exclusive, first_source, last_source,
            integrity_flags, static_cast<std::int64_t>(window.termination),
            static_cast<std::int64_t>(window.candidate_ids.size()));
        for (const auto id : window.candidate_ids) writer_->add_window_candidate(window_row, id);
        const auto signed_source = [](const auto &index) -> std::int64_t {
            if (!index) return -1;
            if (*index > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
                throw std::overflow_error("missing source index exceeds HDF5 representation");
            return static_cast<std::int64_t>(*index);
        };
        for (const auto &missing : window.missing_coverage)
            writer_->add_missing_coverage(window_row, missing.begin_us, missing.end_us,
                signed_source(missing.first_source), signed_source(missing.end_source));

        if (include_events) {
            for (const auto &slice : window.slices) {
                const auto coverage_begin = std::max(
                    window.begin_camera_us,
                    slice.block->metadata().software_coverage_begin_us);
                const auto coverage_end = std::min(
                    window.available_end_camera_us_exclusive - 1,
                    slice.block->metadata().software_coverage_end_us);
                writer_->append_slice(slice.block, slice.begin_offset,
                                      slice.end_offset, coverage_begin,
                                      coverage_end);
            }
            if (window.slices.empty() && window.software_coverage_complete &&
                window.source_range_known &&
                window.first_source_index ==
                    window.last_source_index_exclusive) {
                writer_->append_empty_coverage(
                    window.segment, window.first_source_index,
                    window.begin_camera_us,
                    window.available_end_camera_us_exclusive - 1);
            }
        }
        if (window.source_range_known) {
            writer_->add_event_range(
                window.segment, window.begin_camera_us,
                window.available_end_camera_us_exclusive,
                window.first_source_index, window.last_source_index_exclusive);
        }
        if (include_events) {
            std::lock_guard<std::mutex> guard(mutex_);
            written_events_ += window.event_count();
            if (!window.slices.empty()) {
                const auto &slice = window.slices.back();
                last_written_ = performance::StageSample{window.segment,
                    slice.block->events()[slice.end_offset - 1].camera_us, steady_ns(), written_events_};
            }
        }
    }

    const std::size_t maximum_commands_;
    const std::size_t maximum_bytes_;
    std::chrono::milliseconds writer_test_stall_;
    std::unique_ptr<scientific::Writer> writer_;
    mutable std::mutex mutex_;
    std::condition_variable condition_;
    std::deque<Command> queue_;
    std::thread worker_;
    std::size_t bytes_{0};
    std::size_t high_water_commands_{0};
    std::size_t high_water_bytes_{0};
    std::uint64_t accepted_commands_{0};
    std::uint64_t rejected_commands_{0};
    std::uint64_t accepted_events_{0};
    std::uint64_t rejected_events_{0};
    std::uint64_t written_events_{0};
    std::size_t in_flight_bytes_{0};
    std::optional<std::int64_t> in_flight_ns_;
    std::optional<performance::StageSample> last_written_;
    bool closed_{false};
    std::atomic<bool> failed_{false};
    bool finalized_{false};
    bool failure_audit_attempted_{false};
    std::array<AbandonedRange, maximum_abandoned_ranges> abandoned_{};
    std::size_t abandoned_size_{0};
    std::uint64_t unlisted_abandoned_ranges_{0};
    std::string error_;
};

} // namespace ebc::recording
