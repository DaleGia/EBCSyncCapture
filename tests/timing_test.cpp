#include "timing/clock_model.hpp"
#include "recording/raw_epoch.hpp"

#include <cstdlib>
#include <iostream>
#include <stdexcept>

using namespace ebc::timing;

namespace {

void require(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

} // namespace

int main() {
    const auto evt3_wrap = ebc::recording::evt3_wrap_us;
    require(ebc::recording::raw_epoch_offset("EVT3;height=720", 2 * evt3_wrap + 50, 50) == 2 * evt3_wrap &&
                ebc::recording::restore_raw_epoch(evt3_wrap + 51, 2 * evt3_wrap) == 3 * evt3_wrap + 51,
            "the file's initial EVT3 phase is restored across later wraps");
    for (const auto &bad : {std::pair<const char *, std::int64_t>{"EVT3", evt3_wrap - 1},
                             {"EVT2", evt3_wrap}, {"EVT3", -1}}) {
        bool rejected = false;
        try { (void)ebc::recording::raw_epoch_offset(bad.first, bad.second + 50, 50); }
        catch (const std::runtime_error &) { rejected = true; }
        require(rejected, "only a nonnegative integral EVT3 epoch is accepted");
    }
    require(utc_ns(1'700'000'000, 250'000'000) == 1'700'000'000'250'000'000LL,
            "UTC seconds/nanoseconds conversion");
    const auto maximum = std::numeric_limits<std::int64_t>::max();
    require(utc_ns(maximum / kNsPerSecond, maximum % kNsPerSecond) == maximum,
            "largest representable UTC epoch retains exact nanoseconds");
    for (const auto &parts : {std::pair<std::int64_t, std::int64_t>{-1, 0},
                              {0, -1}, {0, kNsPerSecond},
                              {maximum / kNsPerSecond, maximum % kNsPerSecond + 1}}) {
        bool rejected = false;
        try { (void)utc_ns(parts.first, parts.second); }
        catch (const std::invalid_argument &) { rejected = true; }
        require(rejected, "invalid or overflowing UTC sample is rejected");
    }

    PpsClockModel clock;
    clock.start_segment(0);
    const auto first = clock.observe_rising_edge(5'000'000);
    const auto second = clock.observe_rising_edge(6'000'003);
    const auto third = clock.observe_rising_edge(7'000'005);
    require(!first.jitter_us && second.jitter_us == 3 && third.jitter_us == 2,
            "consecutive PPS jitter");
    require(!clock.observe_rising_edge(7'000'005).accepted, "duplicate edge rejection");

    const std::int64_t epoch = 1'800'000'000'000'000'000LL;
    require(clock.add_anchor(5'000'000, epoch), "first PPS anchor");
    require(clock.add_anchor(6'000'003, epoch + kNsPerSecond), "second PPS anchor");
    require(clock.add_anchor(7'000'005, epoch + 2 * kNsPerSecond), "third PPS anchor");
    require(!clock.add_anchor(7'000'005, epoch + 2 * kNsPerSecond), "duplicate anchor rejection");
    const auto locked = clock.estimate(7'500'006);
    require(locked.utc_ns && locked.quality == Quality::Locked, "locked clock estimate");
    require(std::abs(*locked.utc_ns - (epoch + 2'500'000'000LL)) < 2'000,
            "clock frequency estimate");
    const auto holdover = clock.estimate(9'000'010);
    require(holdover.utc_ns && holdover.quality == Quality::Holdover, "bounded holdover");
    require(clock.estimate(30'000'000).quality == Quality::Invalid, "expired holdover");

    PpsAssociator associator({100'000'000, 800'000'000, 8});
    associator.start_segment(3);
    require(associator.observe_rising_edge(1'000'000, 10'000'000'000LL), "queue PPS edge");
    const auto matched = associator.associate(
        {1'800'000'000, 0, 10'250'000'000LL, 5'000, true, 10'000'000'000LL});
    require(matched.status == AssociationStatus::Matched && matched.anchor &&
                matched.anchor->segment == 3 && matched.anchor->camera_us == 1'000'000,
            "explicit PPS epoch association");
    require(associator.associate({1'800'000'000, 0, 10'300'000'000LL, 5'000, true, 10'000'000'000LL}).status ==
                AssociationStatus::DuplicateEpoch,
            "duplicate epoch rejection");
    require(associator.observe_rising_edge(2'000'000, 11'000'000'000LL), "first ambiguous edge");
    require(associator.observe_rising_edge(2'100'000, 11'100'000'000LL), "second ambiguous edge");
    require(associator.associate({1'800'000'001, 0, 11'300'000'000LL, 5'000, true, 11'050'000'000LL}).status ==
                AssociationStatus::Ambiguous,
            "ambiguous association rejection");

    SessionTimeline timeline;
    const auto a = timeline.observe_block(0, 3, 100, 300, 1'000'000'000, epoch);
    require(a.new_segment && a.segment == 0 && a.first_session_us == 0 && a.last_session_us == 200,
            "first timing segment");
    const auto b = timeline.observe_block(3, 2, 400, 500, 1'100'000'000, epoch + 100'000'000);
    require(!b.new_segment && b.segment == 0 && !b.host_clock_step,
            "continuous timing segment");
    const auto c = timeline.observe_block(5, 2, 10, 20, 1'300'000'000, epoch + 301'500'000);
    require(c.new_segment && c.segment == 1 && c.host_clock_step,
            "reset segment and host step");
    require(c.first_session_us >= b.last_session_us, "monotonic observation session time");
    require(timeline.session_time_us(1, 20) == c.last_session_us, "segment mapping");
    const auto host = timeline.estimate_host_utc_ns(timeline.receipts().back(), 10);
    require(host && *host == epoch + 301'490'000, "host receipt reconstruction");
    require(host_receipt_step(maximum, -maximum) &&
                host_receipt_step(200'000, -900'001) &&
                !host_receipt_step(200'000, -800'000),
            "backward host clock steps are detected without signed delta overflow");

    std::cout << "timing model tests passed\n";
    return EXIT_SUCCESS;
}
