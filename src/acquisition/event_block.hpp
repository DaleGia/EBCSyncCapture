#pragma once

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <memory>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace ebc::acquisition {

struct Event {
    std::int64_t camera_us{0};
    std::uint16_t x{0};
    std::uint16_t y{0};
    std::uint8_t polarity{0};
};

struct BlockMetadata {
    std::uint64_t segment{0};
    std::uint64_t sequence{0};
    std::uint64_t first_event_index{0};
    std::int64_t software_coverage_begin_us{0};
    std::int64_t software_coverage_end_us{0};
    std::int64_t receipt_monotonic_ns{0};
    std::uint16_t sensor_width{0};
    std::uint16_t sensor_height{0};
    // Host system clock sampled with the monotonic receipt clock, or -1 when
    // unavailable. This is not GNSS-synchronised UTC.
    std::int64_t receipt_system_utc_ns{-1};
};

class EventBlockPool;

class EventBlock final {
    friend class EventBlockPool;
    struct PooledStorage {};
public:
    EventBlock(BlockMetadata metadata, std::vector<Event> events)
        : metadata_(metadata), events_(std::move(events)) {
        if (events_.empty()) {
            throw std::invalid_argument("event block is empty");
        }
        if (metadata_.sensor_width == 0 || metadata_.sensor_height == 0 ||
            metadata_.software_coverage_begin_us < 0 ||
            metadata_.software_coverage_end_us < metadata_.software_coverage_begin_us ||
            metadata_.receipt_monotonic_ns < 0 ||
            metadata_.receipt_system_utc_ns < -1 ||
            events_.size() > std::numeric_limits<std::uint64_t>::max() -
                                 metadata_.first_event_index) {
            throw std::invalid_argument("invalid event block metadata");
        }

        std::int64_t previous = -1;
        for (const auto &event : events_) {
            if (event.camera_us < previous ||
                event.camera_us < metadata_.software_coverage_begin_us ||
                event.camera_us > metadata_.software_coverage_end_us ||
                event.x >= metadata_.sensor_width || event.y >= metadata_.sensor_height ||
                event.polarity > 1) {
                throw std::invalid_argument("invalid event in block");
            }
            previous = event.camera_us;
        }
    }

    // Used after DecodedEventSource has validated the metadata and each event.
    EventBlock(BlockMetadata metadata, std::vector<Event> &events, PooledStorage) noexcept
        : metadata_(metadata), events_(std::move(events)) {}

    const BlockMetadata &metadata() const noexcept { return metadata_; }
    const std::vector<Event> &events() const noexcept { return events_; }
    std::int64_t first_camera_us() const noexcept { return events_.front().camera_us; }
    std::int64_t last_camera_us() const noexcept { return events_.back().camera_us; }
    std::uint64_t end_event_index() const noexcept {
        return metadata_.first_event_index + events_.size();
    }
    std::size_t storage_bytes() const noexcept {
        return sizeof(EventBlock) + events_.capacity() * sizeof(Event);
    }

private:
    BlockMetadata metadata_;
    std::vector<Event> events_;
};

using EventBlockRef = std::shared_ptr<const EventBlock>;

template <typename Iterator, typename Converter>
EventBlockRef copy_event_block(BlockMetadata metadata, Iterator begin, Iterator end,
                               Converter converter) {
    using Category = typename std::iterator_traits<Iterator>::iterator_category;
    static_assert(std::is_base_of<std::forward_iterator_tag, Category>::value,
                  "event source must be a forward iterator");
    const auto count = std::distance(begin, end);
    if (count <= 0) {
        throw std::invalid_argument("cannot copy an empty event range");
    }
    std::vector<Event> events;
    events.reserve(static_cast<std::size_t>(count));
    for (auto iterator = begin; iterator != end; ++iterator) {
        events.push_back(converter(*iterator));
    }
    return std::make_shared<const EventBlock>(metadata, std::move(events));
}

inline EventBlockRef copy_event_block(BlockMetadata metadata, const Event *begin,
                                      const Event *end) {
    return copy_event_block(metadata, begin, end, [](const Event &event) { return event; });
}

} // namespace ebc::acquisition
