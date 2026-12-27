#pragma once

#include "acquisition/event_block.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <vector>

namespace ebc::replay {

enum class InjectionKind : std::uint8_t {
    Background,
    Burst,
    StationaryFlash,
    MovingTrack,
};

struct TaggedEvent {
    std::int64_t session_us{0};
    acquisition::Event decoded;
    InjectionKind kind{InjectionKind::Background};

    bool operator==(const TaggedEvent &other) const noexcept {
        return session_us == other.session_us && kind == other.kind &&
               decoded.camera_us == other.decoded.camera_us &&
               decoded.x == other.decoded.x && decoded.y == other.decoded.y &&
               decoded.polarity == other.decoded.polarity;
    }
};

struct Pulse {
    std::int64_t session_us{0};
    std::int64_t decoded_camera_us{0};
    std::int64_t utc_ns{0};
    bool present{true};

    bool operator==(const Pulse &other) const noexcept {
        return session_us == other.session_us &&
               decoded_camera_us == other.decoded_camera_us &&
               utc_ns == other.utc_ns && present == other.present;
    }
};

struct ClockObservation {
    std::int64_t session_us{0};
    std::int64_t decoded_camera_us{0};
    std::int64_t host_utc_ns{0};
    bool gnss_available{false};

    bool operator==(const ClockObservation &other) const noexcept {
        return session_us == other.session_us &&
               decoded_camera_us == other.decoded_camera_us &&
               host_utc_ns == other.host_utc_ns &&
               gnss_available == other.gnss_available;
    }
};

struct WorkerDelay {
    std::int64_t begin_session_us{0};
    std::int64_t end_session_us{0};
    std::int64_t delay_us{0};

    bool operator==(const WorkerDelay &other) const noexcept {
        return begin_session_us == other.begin_session_us &&
               end_session_us == other.end_session_us && delay_us == other.delay_us;
    }
};

struct FaultScenario {
    std::uint64_t seed{0};
    std::vector<TaggedEvent> events;
    std::vector<Pulse> pps;
    std::vector<ClockObservation> clocks;
    std::vector<WorkerDelay> worker_delays;

    bool operator==(const FaultScenario &other) const noexcept {
        return seed == other.seed && events == other.events && pps == other.pps &&
               clocks == other.clocks && worker_delays == other.worker_delays;
    }
};

struct FaultScenarioConfig {
    std::uint64_t seed{0x45424353594e43ULL};
    std::uint16_t width{1280};
    std::uint16_t height{720};
    std::int64_t duration_us{3'000'000};
    std::int64_t reset_session_us{1'500'000};
    std::int64_t gnss_dropout_begin_us{1'000'000};
    std::int64_t gnss_dropout_end_us{2'000'000};
    std::int64_t host_step_session_us{2'000'000};
    std::int64_t host_step_ns{100'000'000};
    std::int64_t missing_pps_session_us{2'000'000};
};

namespace detail {

class XorShift64 final {
public:
    explicit XorShift64(std::uint64_t seed)
        : state_(seed == 0 ? 0x9e3779b97f4a7c15ULL : seed) {}

    std::uint64_t next() noexcept {
        auto value = state_;
        value ^= value << 13;
        value ^= value >> 7;
        value ^= value << 17;
        state_ = value;
        return value;
    }

private:
    std::uint64_t state_;
};

inline std::int64_t decoded_time(const FaultScenarioConfig &config,
                                 std::int64_t session_us) {
    return session_us < config.reset_session_us
               ? 10'000 + session_us
               : 5'000 + session_us - config.reset_session_us;
}

} // namespace detail

inline FaultScenario generate_fault_scenario(const FaultScenarioConfig &config = {}) {
    if (config.width == 0 || config.height == 0 || config.duration_us <= 0 ||
        config.reset_session_us <= 0 ||
        config.reset_session_us >= config.duration_us ||
        config.gnss_dropout_begin_us < 0 ||
        config.gnss_dropout_end_us < config.gnss_dropout_begin_us ||
        config.gnss_dropout_end_us > config.duration_us ||
        config.host_step_session_us < 0 ||
        config.host_step_session_us > config.duration_us ||
        config.missing_pps_session_us < 0 ||
        config.missing_pps_session_us > config.duration_us ||
        config.missing_pps_session_us % 1'000'000 != 0) {
        throw std::invalid_argument("invalid deterministic fault scenario");
    }

    FaultScenario scenario;
    scenario.seed = config.seed;
    detail::XorShift64 random(config.seed);
    auto add = [&](std::int64_t session_us, std::uint16_t x, std::uint16_t y,
                   std::uint8_t polarity, InjectionKind kind) {
        if (session_us < 0 || session_us > config.duration_us || x >= config.width ||
            y >= config.height || polarity > 1) {
            throw std::logic_error("generated fault event is invalid");
        }
        scenario.events.push_back(
            {session_us,
             {detail::decoded_time(config, session_us), x, y, polarity},
             kind});
    };

    // Sparse deterministic background.
    for (std::int64_t time = 0; time <= config.duration_us; time += 10'000) {
        add(time, static_cast<std::uint16_t>(random.next() % config.width),
            static_cast<std::uint16_t>(random.next() % config.height),
            static_cast<std::uint8_t>(random.next() & 1), InjectionKind::Background);
    }

    // A 100 ms rate burst exercises queue and adaptive-threshold behaviour.
    for (std::int64_t time = 1'200'000;
         time < std::min<std::int64_t>(1'300'000, config.duration_us); time += 100) {
        add(time, static_cast<std::uint16_t>(random.next() % config.width),
            static_cast<std::uint16_t>(random.next() % config.height),
            static_cast<std::uint8_t>(random.next() & 1), InjectionKind::Burst);
    }

    const auto flash_x = static_cast<std::uint16_t>(config.width / 2);
    const auto flash_y = static_cast<std::uint16_t>(config.height / 2);
    for (std::int64_t index = 0; index < 64; ++index) {
        const auto time = 500'000 + index * 250;
        if (time <= config.duration_us) {
            const auto dx = static_cast<int>(index % 3) - 1;
            const auto dy = static_cast<int>((index / 3) % 3) - 1;
            const auto x = static_cast<std::uint16_t>(std::clamp<int>(flash_x + dx, 0,
                                                                       config.width - 1));
            const auto y = static_cast<std::uint16_t>(std::clamp<int>(flash_y + dy, 0,
                                                                       config.height - 1));
            add(time, x, y, static_cast<std::uint8_t>(index & 1),
                InjectionKind::StationaryFlash);
        }
    }

    for (std::int64_t point = 0; point < 40; ++point) {
        const auto time = 2'200'000 + point * 2'000;
        if (time <= config.duration_us) {
            const auto x = static_cast<std::uint16_t>(
                std::min<std::int64_t>(config.width - 1, config.width / 4 + point * 3));
            const auto y = static_cast<std::uint16_t>(
                std::min<std::int64_t>(config.height - 1, config.height / 4 + point));
            for (unsigned event = 0; event < 4; ++event) {
                const auto event_time = time + event * 20;
                if (event_time <= config.duration_us) {
                    add(event_time, x, y, static_cast<std::uint8_t>(event & 1),
                        InjectionKind::MovingTrack);
                }
            }
        }
    }

    std::stable_sort(scenario.events.begin(), scenario.events.end(),
                     [](const TaggedEvent &left, const TaggedEvent &right) {
                         return left.session_us < right.session_us;
                     });

    constexpr std::int64_t epoch_ns = 1'800'000'000'000'000'000LL;
    for (std::int64_t time = 0; time <= config.duration_us; time += 1'000'000) {
        scenario.pps.push_back({time, detail::decoded_time(config, time),
                                epoch_ns + time * 1000,
                                time != config.missing_pps_session_us});
    }
    for (std::int64_t time = 0; time <= config.duration_us; time += 500'000) {
        const bool gnss_available = time < config.gnss_dropout_begin_us ||
                                    time >= config.gnss_dropout_end_us;
        const auto step = time >= config.host_step_session_us ? config.host_step_ns : 0;
        scenario.clocks.push_back({time, detail::decoded_time(config, time),
                                   epoch_ns + time * 1000 + step, gnss_available});
    }
    if (config.duration_us >= 1'200'000) {
        scenario.worker_delays.push_back(
            {1'200'000, std::min<std::int64_t>(1'300'000, config.duration_us),
             2'000});
    }
    return scenario;
}

} // namespace ebc::replay
