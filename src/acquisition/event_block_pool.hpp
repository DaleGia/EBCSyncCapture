#pragma once

#include "acquisition/event_block.hpp"

#include <algorithm>
#include <mutex>
#include <optional>

namespace ebc::acquisition {

struct PoolMetrics {
    std::size_t capacity_bytes{0};
    std::size_t used_bytes{0};
    std::size_t high_water_bytes{0};
};

// All consumers share these slots. A slot returns to the free list only after
// the last queue, history, selected-window or worker reference is released.
class EventBlockPool final {
    struct Slot {
        std::vector<Event> events;
        std::optional<EventBlock> block;
    };

    struct State {
        State(std::size_t maximum_bytes, std::size_t event_capacity)
            : capacity(event_capacity) {
            if (!capacity || capacity >
                    (std::numeric_limits<std::size_t>::max() - sizeof(Slot) -
                     sizeof(std::size_t)) / sizeof(Event)) {
                throw std::invalid_argument("invalid event pool slot capacity");
            }
            slot_bytes = sizeof(Slot) + sizeof(std::size_t) + capacity * sizeof(Event);
            const auto count = maximum_bytes / slot_bytes;
            if (!count) throw std::invalid_argument("event pool budget too small");
            slots.resize(count);
            free.reserve(count);
            for (std::size_t index = 0; index < count; ++index) {
                slots[index].events.reserve(capacity);
                free.push_back(index);
            }
        }

        void release(std::size_t index) noexcept {
            auto &slot = slots[index];
            if (slot.block) {
                slot.events = std::move(slot.block->events_);
                slot.block.reset();
            }
            slot.events.clear();
            std::lock_guard<std::mutex> guard(mutex);
            free.push_back(index);
        }

        const std::size_t capacity;
        std::vector<Slot> slots;
        std::vector<std::size_t> free;
        std::size_t slot_bytes{0};
        std::size_t maximum_in_use{0};
        std::mutex mutex;
    };

public:
    class Lease final {
    public:
        Lease() = default;
        Lease(Lease &&other) noexcept
            : state_(std::move(other.state_)), index_(other.index_) {}
        Lease &operator=(Lease &&other) noexcept {
            if (state_) state_->release(index_);
            state_ = std::move(other.state_);
            index_ = other.index_;
            return *this;
        }
        ~Lease() { if (state_) state_->release(index_); }

        explicit operator bool() const noexcept { return static_cast<bool>(state_); }
        void push(Event event) {
            auto &events = state_->slots[index_].events;
            if (events.size() == state_->capacity)
                throw std::length_error("event pool slot is full");
            events.push_back(event);
        }
        EventBlockRef publish(BlockMetadata metadata) {
            auto &slot = state_->slots[index_];
            slot.block.emplace(metadata, slot.events, EventBlock::PooledStorage{});
            auto state = std::move(state_);
            return EventBlockRef(&*slot.block, [state, index = index_](const EventBlock *) {
                state->release(index);
            });
        }

    private:
        friend class EventBlockPool;
        Lease(std::shared_ptr<State> state, std::size_t index)
            : state_(std::move(state)), index_(index) {}
        std::shared_ptr<State> state_;
        std::size_t index_{0};
    };

    EventBlockPool(std::size_t maximum_bytes, std::size_t events_per_slot)
        : state_(std::make_shared<State>(maximum_bytes, events_per_slot)) {}

    std::size_t events_per_slot() const noexcept { return state_->capacity; }

    Lease try_acquire() {
        std::lock_guard<std::mutex> guard(state_->mutex);
        if (state_->free.empty()) return {};
        const auto index = state_->free.back();
        state_->free.pop_back();
        state_->maximum_in_use = std::max(state_->maximum_in_use,
                                           state_->slots.size() - state_->free.size());
        return Lease(state_, index);
    }

    PoolMetrics metrics() const {
        std::lock_guard<std::mutex> guard(state_->mutex);
        return {state_->slots.size() * state_->slot_bytes,
                (state_->slots.size() - state_->free.size()) * state_->slot_bytes,
                state_->maximum_in_use * state_->slot_bytes};
    }

private:
    std::shared_ptr<State> state_;
};

} // namespace ebc::acquisition
