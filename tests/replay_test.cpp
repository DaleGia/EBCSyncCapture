#include "acquisition/bounded_queue.hpp"
#include "acquisition/ring_buffer.hpp"
#include "replay/fault_scenario.hpp"
#include "replay/replay.hpp"

#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <vector>

using ebc::acquisition::BoundedEventQueue;
using ebc::acquisition::Event;
using ebc::acquisition::EventBlockRef;
using ebc::acquisition::PushResult;
using ebc::acquisition::UnfilteredRingBuffer;
using ebc::replay::LogicalBin;
using ebc::replay::LogicalBinner;
using ebc::replay::PaceMode;
using ebc::replay::Pacer;
using ebc::replay::ReplayOptions;
using ebc::replay::Source;
using ebc::replay::TimestampShiftPolicy;

namespace {

void require(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

const std::vector<Event> events{
    {100, 1, 2, 0},    {100, 1, 2, 1},  {999, 3, 4, 1},
    {1000, 5, 6, 0},   {1001, 7, 8, 1}, {2500, 9, 10, 0},
    {5, 11, 12, 1},    {5, 11, 12, 0},  {1005, 13, 14, 1},
};

struct Run {
    std::vector<EventBlockRef> blocks;
    std::vector<LogicalBin> bins;
    std::vector<ebc::replay::Segment> segments;
};

Run run(const std::vector<std::size_t> &callback_sizes,
        TimestampShiftPolicy policy = TimestampShiftPolicy::PreserveDecoded) {
    Run result;
    LogicalBinner binner(1000, [&](LogicalBin bin) {
        result.bins.push_back(std::move(bin));
    });
    Source source(ReplayOptions{1280, 720, policy, true},
                  [&](const EventBlockRef &block) {
                      result.blocks.push_back(block);
                      binner.consume(block);
                  });
    std::size_t begin = 0;
    std::size_t callback = 0;
    while (begin < events.size()) {
        const auto count = std::min(callback_sizes[callback % callback_sizes.size()],
                                    events.size() - begin);
        source.submit(events.data() + begin, events.data() + begin + count,
                      1'000'000'000 + static_cast<std::int64_t>(callback));
        begin += count;
        ++callback;
    }
    source.submit_trigger(1005, 1, 0);
    binner.flush();
    result.segments = source.segments();
    require(source.triggers().size() == 1 && source.triggers()[0].segment == 1,
            "external trigger retains current replay segment");
    return result;
}

std::vector<Event> flatten(const std::vector<EventBlockRef> &blocks) {
    std::vector<Event> output;
    for (const auto &block : blocks) {
        output.insert(output.end(), block->events().begin(), block->events().end());
    }
    return output;
}

bool same_events(const std::vector<Event> &left, const std::vector<Event> &right) {
    if (left.size() != right.size()) {
        return false;
    }
    for (std::size_t index = 0; index < left.size(); ++index) {
        if (left[index].camera_us != right[index].camera_us ||
            left[index].x != right[index].x || left[index].y != right[index].y ||
            left[index].polarity != right[index].polarity) {
            return false;
        }
    }
    return true;
}

} // namespace

int main() {
    const auto scenario = ebc::replay::generate_fault_scenario();
    const auto repeated = ebc::replay::generate_fault_scenario();
    auto alternate_config = ebc::replay::FaultScenarioConfig{};
    ++alternate_config.seed;
    const auto alternate = ebc::replay::generate_fault_scenario(alternate_config);
    require(scenario == repeated && !(scenario == alternate),
            "fault scenarios are seed-reproducible and seed-sensitive");
    require(std::count_if(scenario.pps.begin(), scenario.pps.end(),
                          [](const auto &pulse) { return !pulse.present; }) == 1 &&
                std::count_if(scenario.clocks.begin(), scenario.clocks.end(),
                              [](const auto &clock) {
                                  return !clock.gnss_available;
                              }) == 2 &&
                scenario.worker_delays.size() == 1,
            "missing PPS, GNSS dropout and worker delay are explicit");
    const auto before_step = std::find_if(
        scenario.clocks.begin(), scenario.clocks.end(),
        [](const auto &clock) { return clock.session_us == 1'500'000; });
    const auto after_step = std::find_if(
        scenario.clocks.begin(), scenario.clocks.end(),
        [](const auto &clock) { return clock.session_us == 2'000'000; });
    require(before_step != scenario.clocks.end() && after_step != scenario.clocks.end() &&
                after_step->host_utc_ns - before_step->host_utc_ns == 600'000'000,
            "host clock step is deterministic and distinguishable from elapsed time");
    require(std::any_of(scenario.events.begin(), scenario.events.end(),
                        [](const auto &event) {
                            return event.kind == ebc::replay::InjectionKind::Burst;
                        }) &&
                std::any_of(scenario.events.begin(), scenario.events.end(),
                            [](const auto &event) {
                                return event.kind ==
                                       ebc::replay::InjectionKind::StationaryFlash;
                            }) &&
                std::any_of(scenario.events.begin(), scenario.events.end(),
                            [](const auto &event) {
                                return event.kind ==
                                       ebc::replay::InjectionKind::MovingTrack;
                            }),
            "burst, stationary flash and moving track injections are labelled");
    std::vector<Event> scenario_events;
    scenario_events.reserve(scenario.events.size());
    for (const auto &event : scenario.events) {
        scenario_events.push_back(event.decoded);
    }
    std::vector<EventBlockRef> scenario_blocks;
    Source scenario_source(ReplayOptions{1280, 720,
                                         TimestampShiftPolicy::PreserveDecoded, true},
                           [&](const EventBlockRef &block) {
                               scenario_blocks.push_back(block);
                           });
    for (std::size_t begin = 0; begin < scenario_events.size(); begin += 17) {
        const auto end = std::min(begin + 17, scenario_events.size());
        scenario_source.submit(scenario_events.data() + begin,
                               scenario_events.data() + end,
                               900'000'000 + static_cast<std::int64_t>(begin));
    }
    require(scenario_source.segments().size() == 2 &&
                scenario_source.event_count() == scenario.events.size() &&
                same_events(flatten(scenario_blocks), scenario_events),
            "generated timestamp reset replays without changing any event");

    const auto one_callback = run({events.size()});
    const auto one_event_callbacks = run({1});
    const auto irregular_callbacks = run({2, 4, 1, 2});

    require(same_events(flatten(one_callback.blocks), events) &&
                same_events(flatten(one_event_callbacks.blocks), events) &&
                same_events(flatten(irregular_callbacks.blocks), events),
            "callback boundaries preserve event order, timestamps and multiplicity");
    require(one_callback.bins == one_event_callbacks.bins &&
                one_callback.bins == irregular_callbacks.bins,
            "logical bins are invariant to replay callback boundaries");
    UnfilteredRingBuffer one_event_ring(10'000, 1 << 20);
    for (const auto &block : one_event_callbacks.blocks) {
        if (block->metadata().segment == 0) {
            one_event_ring.append(block);
        }
    }
    const auto callback_independent_window =
        one_event_ring.select_half_open(0, 100, 2501);
    require(callback_independent_window.software_coverage_complete &&
                !callback_independent_window.known_gap &&
                callback_independent_window.blocks.size() == 6,
            "decoder callback boundaries do not create false coverage gaps");
    require(one_callback.segments.size() == 2 &&
                one_callback.segments[0].decoded_origin_us == 100 &&
                one_callback.segments[0].first_source_index == 0 &&
                one_callback.segments[0].last_source_index_exclusive == 6 &&
                one_callback.segments[1].decoded_origin_us == 5 &&
                one_callback.segments[1].first_source_index == 6 &&
                one_callback.segments[1].last_source_index_exclusive == 9,
            "backward decoded timestamp creates an auditable segment");
    require(one_callback.bins.size() == 4 &&
                one_callback.bins[0].events.size() == 5 &&
                one_callback.bins[1].events.size() == 1 &&
                one_callback.bins[2].events.size() == 2 &&
                one_callback.bins[3].events.size() == 1,
            "boundary and reset logical bins are exact");

    const auto shifted = run({3, 3, 3}, TimestampShiftPolicy::ShiftEachSegmentToZero);
    const auto shifted_events = flatten(shifted.blocks);
    require(shifted_events[0].camera_us == 0 && shifted_events[5].camera_us == 2400 &&
                shifted_events[6].camera_us == 0 && shifted_events[8].camera_us == 1000 &&
                shifted.segments[0].output_origin_us == 0 &&
                shifted.segments[1].output_origin_us == 0,
            "decoder shift policy is explicit and segment-local");
    require(!Source::hardware_control_allowed(),
            "replay cannot issue hardware bias writes");

    std::size_t steps = 0;
    Pacer stepped(PaceMode::Stepped, 1.0, [&] { ++steps; });
    stepped.wait(1);
    stepped.wait(2);
    require(steps == 2, "stepped replay delegates every advance");
    Pacer unpaced(PaceMode::Unpaced, 100.0);
    unpaced.wait(0);
    unpaced.wait(1'000'000);

    const auto sample = one_event_callbacks.blocks.front();
    BoundedEventQueue pressure(2, sample->storage_bytes() * 2);
    Source pressure_source(ReplayOptions{1280, 720,
                                         TimestampShiftPolicy::PreserveDecoded, true},
                           [&](const EventBlockRef &block) {
                               pressure.try_push(block);
                           });
    for (std::size_t index = 0; index < events.size(); ++index) {
        pressure_source.submit(&events[index], &events[index] + 1,
                               2'000'000'000 + static_cast<std::int64_t>(index));
    }
    const auto pressure_metrics = pressure.metrics();
    require(pressure_metrics.accepted_blocks == 2 &&
                pressure_metrics.rejected_blocks == events.size() - 2 &&
                pressure_metrics.accepted_events + pressure_metrics.rejected_events ==
                    events.size() &&
                !pressure.take_loss_intervals().empty(),
            "replay deterministically reproduces bounded queue pressure and loss accounting");

    return 0;
}
