#include "acquisition/bounded_queue.hpp"
#include "acquisition/decoded_source.hpp"
#include "acquisition/ring_buffer.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <string_view>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace ebc::acquisition;

namespace {

void require(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

EventBlockRef make_block(std::uint64_t segment, std::uint64_t sequence,
                         std::uint64_t first_index, std::int64_t begin_us,
                         std::int64_t end_us, std::size_t count = 4) {
    std::vector<Event> source;
    source.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
        const auto timestamp = begin_us + static_cast<std::int64_t>(
                                              index * (end_us - begin_us) /
                                              std::max<std::size_t>(1, count - 1));
        source.push_back({timestamp, static_cast<std::uint16_t>(index % 1280),
                          static_cast<std::uint16_t>(index % 720),
                          static_cast<std::uint8_t>(index % 2)});
    }
    const BlockMetadata metadata{segment, sequence, first_index, begin_us, end_us,
                                 1'000'000'000 + static_cast<std::int64_t>(sequence),
                                 1280, 720};
    const auto block = copy_event_block(metadata, source.data(), source.data() + source.size());
    source[0].camera_us = end_us;
    require(block->events().front().camera_us == begin_us,
            "block owns a copy of callback storage");
    return block;
}

void benchmark() {
    using Clock = std::chrono::steady_clock;
    const auto clock_ns = [] {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
            Clock::now().time_since_epoch()).count();
    };
    EventBlockPool pool(1024ULL << 20, 512);
    BoundedEventQueue queue(4096, 512ULL << 20);
    UnfilteredRingBuffer ring(2'000'000, 768ULL << 20);
    DecodedEventSource source(1280, 720, [&](const auto &block) {
        require(queue.try_push(block) == PushResult::Accepted, "benchmark queue exhausted");
    }, &pool, [](const auto &) { throw std::runtime_error("benchmark pool exhausted"); });
    std::vector<Event> batch(512);
    std::uint64_t source_index = 0;
    std::int64_t camera_start = 0;
    for (const auto events_per_us : {10, 20}) {
        constexpr std::int64_t span_us = 2'100'000;
        const auto count = span_us * events_per_us;
        std::int64_t maximum_queue_age_ns = 0;
        const auto start_ns = clock_ns();
        for (std::int64_t i = 0; i < count;) {
            const auto chunk = std::min<std::int64_t>(batch.size(), count - i);
            for (std::int64_t offset = 0; offset < chunk; ++offset) {
                batch[offset] = {camera_start + (i + offset) / events_per_us,
                    static_cast<std::uint16_t>((i + offset) % 1280), 0,
                    static_cast<std::uint8_t>(offset % 2)};
            }
            const auto receipt = clock_ns();
            source.submit(batch.begin(), batch.begin() + chunk, receipt,
                          [](const Event &event) { return event; });
            const auto block = queue.try_pop();
            maximum_queue_age_ns = std::max(maximum_queue_age_ns, clock_ns() - receipt);
            require(block && block->metadata().first_event_index == source_index &&
                        block->events().size() == static_cast<std::size_t>(chunk),
                    "benchmark transport changes source indices");
            require(ring.append(block), "benchmark ring rejected input");
            i += chunk;
            source_index += chunk;
        }
        const auto elapsed = clock_ns() - start_ns;
        const auto history = ring.metrics();
        require(history.retained_history_us >= 2'000'000, "insufficient full-rate history");
        std::cout << "transport replay input_MEv_s=" << events_per_us
                  << " throughput_MEv_s=" << 1000.0 * count / elapsed
                  << " max_handoff_ns=" << maximum_queue_age_ns
                  << " pool_high_water_bytes=" << pool.metrics().high_water_bytes
                  << " retained_history_us=" << history.retained_history_us << '\n';
        camera_start += span_us;
    }
}

} // namespace

int main(int argc, char **argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--benchmark") {
        benchmark();
        return EXIT_SUCCESS;
    }
    struct Decoded {
        std::int64_t timestamp;
        std::uint16_t x;
        std::uint16_t y;
        std::uint8_t polarity;
    };
    const std::vector<Decoded> decoded{{100, 1, 2, 0}, {100, 1, 2, 1},
                                       {250, 3, 4, 1}, {400, 5, 6, 0},
                                       {5, 7, 8, 1},   {10, 9, 10, 0}};
    BoundedEventQueue preview_queue(8, 1 << 20);
    BoundedEventQueue science_queue(8, 1 << 20);
    DecodedEventSource source(1280, 720, [&](const EventBlockRef &block) {
        require(preview_queue.try_push(block) == PushResult::Accepted &&
                    science_queue.try_push(block) == PushResult::Accepted,
                "decoded source fans out by shared immutable reference");
    });
    source.submit(decoded.begin(), decoded.begin() + 2, 1'000'000'000,
                  1'800'000'000'000'000'000LL,
                  [](const Decoded &event) {
                      return Event{event.timestamp, event.x, event.y, event.polarity};
                  });
    source.submit(decoded.begin() + 2, decoded.end(), 1'000'000'001,
                  [](const Decoded &event) {
                      return Event{event.timestamp, event.x, event.y, event.polarity};
                  });
    const auto source_snapshot = source.snapshot();
    const auto source_segments = source.segments();
    require(source_snapshot.events == decoded.size() && source_snapshot.blocks == 3 &&
                source_snapshot.segments == 2 && source_segments.size() == 2 &&
                source_segments[0].first_event_index == 0 &&
                source_segments[0].last_event_index_exclusive == 4 &&
                source_segments[1].first_event_index == 4 &&
                source_segments[1].last_event_index_exclusive == 6,
            "decoded source indexes events and creates a segment on reset");
    const auto preview_first = preview_queue.try_pop();
    const auto science_first = science_queue.try_pop();
    const auto preview_second = preview_queue.try_pop();
    const auto science_second = science_queue.try_pop();
    const auto preview_reset = preview_queue.try_pop();
    const auto science_reset = science_queue.try_pop();
    require(preview_first == science_first && preview_second == science_second &&
                preview_reset == science_reset &&
                preview_first->metadata().software_coverage_begin_us == 100 &&
                preview_first->metadata().software_coverage_end_us == 100 &&
                preview_first->metadata().receipt_system_utc_ns ==
                    1'800'000'000'000'000'000LL &&
                preview_second->metadata().software_coverage_begin_us == 100 &&
                preview_second->metadata().software_coverage_end_us == 400 &&
                preview_reset->metadata().segment == 1 &&
                preview_reset->metadata().sequence == 0 &&
                preview_reset->metadata().first_event_index == 4,
            "decoded blocks preserve multiplicity, continuous coverage and reset metadata");

    source.begin_new_stream();
    const std::vector<Event> reopened{{500, 5, 6, 1}, {500, 5, 6, 1}};
    source.submit(reopened.begin(), reopened.end(), 1'000'000'002,
                  [](const Event &event) { return event; });
    const auto replacement = science_queue.try_pop();
    require(replacement && replacement->metadata().segment == 2 &&
                replacement->metadata().sequence == 0 &&
                replacement->metadata().first_event_index == decoded.size() &&
                replacement->metadata().software_coverage_begin_us == 500 &&
                replacement->events().size() == 2,
            "reopen begins a new segment at a higher clock value without resetting source indices");

    const auto first = make_block(0, 0, 0, 100, 100);
    require(first->events().size() == 4 && first->events()[0].camera_us == 100 &&
                first->events()[3].camera_us == 100,
            "identical timestamps and multiplicity retained");

    const auto bytes = first->storage_bytes();
    BoundedEventQueue queue(2, bytes * 2);
    const auto second = make_block(0, 1, 4, 101, 104);
    const auto third = make_block(0, 2, 8, 105, 108);
    const auto fourth = make_block(0, 3, 12, 109, 112);
    require(queue.try_push(first) == PushResult::Accepted &&
                queue.try_push(second) == PushResult::Accepted &&
                queue.try_push(third) == PushResult::QueueFull &&
                queue.try_push(fourth) == PushResult::QueueFull,
            "bounded queue rejects instead of silently dropping");
    require(queue.oldest_receipt_monotonic_ns() ==
                first->metadata().receipt_monotonic_ns,
            "queue exposes the oldest accepted receipt for age monitoring");
    require(queue.try_pop() == first && queue.try_pop() == second && !queue.try_pop(),
            "queue retains input order");
    require(!queue.oldest_receipt_monotonic_ns(),
            "empty queue has no oldest receipt timestamp");
    const auto losses = queue.take_loss_intervals();
    require(losses.size() == 1 && losses[0].first_sequence == 2 &&
                losses[0].last_sequence == 3 && losses[0].event_count == 8,
            "contiguous overflow is merged into an exact loss interval");
    const auto queue_metrics = queue.metrics();
    require(queue_metrics.high_water_blocks == 2 && queue_metrics.rejected_events == 8 &&
                queue_metrics.popped_events == 8,
            "queue counters and high-water marks are exact");

    BoundedEventQueue shutdown_queue(1, bytes);
    std::atomic<bool> unblocked{false};
    std::thread waiter([&] {
        require(!shutdown_queue.wait_pop(), "closed empty queue returns end-of-stream");
        unblocked.store(true);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    shutdown_queue.close();
    waiter.join();
    require(unblocked.load() &&
                shutdown_queue.try_push(first) == PushResult::QueueClosed,
            "shutdown unblocks readers and records late producers");

    BoundedEventQueue slow_reader_queue(8, bytes * 12);
    std::vector<std::uint64_t> accepted_sequences;
    std::vector<std::uint64_t> consumed_sequences;
    std::thread slow_reader([&] {
        while (const auto block = slow_reader_queue.wait_pop()) {
            consumed_sequences.push_back(block->metadata().sequence);
            std::this_thread::sleep_for(std::chrono::microseconds(20));
        }
    });
    std::uint64_t next_event_index = 0;
    constexpr std::uint64_t stress_blocks = 20'000;
    for (std::uint64_t sequence = 0; sequence < stress_blocks; ++sequence) {
        const auto count = static_cast<std::size_t>(sequence % 7 + 1);
        const auto block = make_block(0, sequence, next_event_index,
                                      static_cast<std::int64_t>(sequence) * 10,
                                      static_cast<std::int64_t>(sequence) * 10 + 9,
                                      count);
        next_event_index += count;
        if (slow_reader_queue.try_push(block) == PushResult::Accepted) {
            accepted_sequences.push_back(sequence);
        }
    }
    slow_reader_queue.close();
    slow_reader.join();
    const auto stress_metrics = slow_reader_queue.metrics();
    require(consumed_sequences == accepted_sequences,
            "slow-reader stress preserves every accepted block in exact order");
    require(stress_metrics.accepted_blocks + stress_metrics.rejected_blocks == stress_blocks &&
                stress_metrics.rejected_blocks > 0 && stress_metrics.blocks == 0,
            "slow-reader overload is bounded and fully accounted");

    UnfilteredRingBuffer history(2'000'000, bytes * 8);
    for (std::uint64_t index = 0; index < 5; ++index) {
        require(history.append(make_block(0, index, index * 4,
                                          static_cast<std::int64_t>(index) * 1'000'000,
                                          static_cast<std::int64_t>(index + 1) * 1'000'000 - 1)),
                "append time-ordered block");
    }
    const auto history_metrics = history.metrics();
    require(history_metrics.blocks == 3 && history_metrics.evicted_blocks == 2 &&
                history_metrics.retained_history_us >= 2'000'000,
            "time ring retains at least the configured history with bounded memory");
    auto complete = history.select(0, 2'100'000, 4'500'000);
    require(complete.software_coverage_complete && !complete.known_gap &&
                complete.blocks.size() == 3,
            "full unfiltered pre-trigger interval is pinned");
    auto unavailable = history.select(0, 1'000'000, 2'500'000);
    require(!unavailable.software_coverage_complete,
            "expired pre-trigger coverage is never reported complete");

    UnfilteredRingBuffer pin_limited(10'000'000, bytes * 4);
    require(pin_limited.append(make_block(0, 0, 0, 0, 99)) &&
                pin_limited.append(make_block(0, 1, 4, 100, 199)) &&
                pin_limited.append(make_block(0, 2, 8, 200, 299)),
            "prepare pin budget");
    {
        auto pin = pin_limited.select(0, 100, 199);
        require(!pin.pin_limit_exceeded && pin.blocks.size() == 1 &&
                    pin_limited.metrics().pinned_bytes == bytes,
                "selected window is accounted as pinned memory");
        auto overlapping_pin = pin_limited.select(0, 0, 199);
        require(!overlapping_pin.pin_limit_exceeded && overlapping_pin.blocks.size() == 2,
                "pinning retained blocks does not double-count physical memory");
        require(pin_limited.append(make_block(0, 3, 12, 300, 399)) &&
                    pin_limited.metrics().total_unique_bytes <= bytes * 4,
                "new input evicts ring history before violating pinned memory cap");
        require(pin_limited.append(make_block(0, 4, 16, 400, 499)) &&
                    pin_limited.metrics().off_ring_pinned_bytes == bytes * 2 &&
                    pin_limited.metrics().total_unique_bytes <= bytes * 4,
                "off-ring pinned blocks remain accounted while new data arrives");
    }
    require(pin_limited.metrics().pinned_bytes == 0, "pin accounting releases by RAII");

    UnfilteredRingBuffer discontinuous(10'000'000, bytes * 8);
    require(discontinuous.append(make_block(0, 0, 0, 0, 99)) &&
                discontinuous.append(make_block(0, 1, 8, 100, 199)),
            "ring accepts an explicitly recorded upstream discontinuity");
    const auto gap = discontinuous.gaps();
    require(gap.size() == 1 && gap[0].first_event_index == 4 && gap[0].event_count == 4,
            "missing source indices become an auditable gap");
    const auto gapped = discontinuous.select(0, 0, 199);
    require(gapped.known_gap && !gapped.software_coverage_complete,
            "known gaps invalidate complete-coverage claims");

    {
        EventBlockPool pool(600, 4);
        std::vector<EventBlockRef> pending;
        std::vector<PoolLoss> rejected;
        DecodedEventSource source(32, 32, [&](const auto &block) { pending.push_back(block); },
                                  &pool, [&](const auto &gap) { rejected.push_back(gap); });
        const std::vector<Event> events{{10, 0, 0, 0}, {10, 0, 0, 0}, {10, 1, 0, 1},
            {11, 0, 0, 0}, {12, 0, 0, 0}, {12, 1, 0, 0}, {12, 2, 0, 0}, {13, 0, 0, 0}};
        const auto identity = [](const Event &event) { return event; };
        source.submit(events.begin(), events.end(), 1, identity);
        require(pending.size() == 2 && pending[0]->events().size() == 4 &&
                    pending[1]->metadata().first_event_index == 4,
                "long callback splits into fixed pool slots with exact source indices");
        while (pool.metrics().used_bytes < pool.metrics().capacity_bytes)
            source.submit(events.end() - 1, events.end(), 2, identity);
        auto external_reference = pending.front();
        const auto old_address = external_reference.get();
        const auto before = source.snapshot().events;
        const std::vector<Event> missing{{13, 0, 0, 1}, {15, 0, 0, 0}, {16, 0, 0, 1}};
        source.submit(missing.begin(), missing.end(), 3, identity);
        require(rejected.size() == 1 &&
                    rejected[0].metadata.first_event_index == before &&
                    rejected[0].event_count == 3 && rejected[0].first_camera_us == 13 &&
                    rejected[0].last_camera_us == 16,
                "pool exhaustion produces an exact loss interval");
        pending.erase(pending.begin());
        source.submit(missing.end() - 1, missing.end(), 4, identity);
        require(rejected.size() == 2 && external_reference->events()[1].camera_us == 10,
                "external pin prevents reuse after queue releases its reference");
        external_reference.reset();
        source.submit(missing.end() - 1, missing.end(), 5, identity);
        require(pending.back().get() == old_address &&
                    pending.back()->metadata().first_event_index == before + 4 &&
                    pending.back()->events().size() == 1 &&
                    pool.metrics().high_water_bytes == pool.metrics().capacity_bytes,
                "last release permits exact slot reuse and preserves indices after gaps");
        require(source.snapshot().pool_rejected_events == 4,
                "all pool-rejected events are counted");
    }

    {
        UnfilteredRingBuffer capacity_limited(2'000'000, bytes * 2);
        capacity_limited.append(first);
        capacity_limited.append(make_block(0, 1, 4, 100, 199));
        capacity_limited.append(make_block(0, 2, 8, 200, 299));
        const auto losses = capacity_limited.take_loss_intervals();
        require(losses.size() == 1 && losses.front().reason == RejectionReason::HistoryCapacity &&
                    losses.front().first_event_index == 0 && losses.front().event_count == 4 &&
                    !capacity_limited.select(0, 0, 299).software_coverage_complete,
                "memory eviction inside requested history reports exact lost coverage");
    }

    return EXIT_SUCCESS;
}
