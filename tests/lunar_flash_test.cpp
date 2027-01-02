#include "detection/lunar_flash.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <optional>
#include <stdexcept>
#include <vector>

using ebc::acquisition::BlockMetadata;
using ebc::acquisition::Event;
using ebc::acquisition::EventBlock;
using ebc::acquisition::EventBlockRef;
using ebc::detection::Candidate;
using ebc::detection::LunarConfirmationConfig;
using ebc::detection::LunarFlash;
using ebc::detection::LunarFlashConfirmer;

namespace {

void require(bool condition, const char *message) {
    if (!condition) throw std::runtime_error(message);
}

EventBlockRef block(std::uint64_t segment, std::uint64_t sequence,
                    std::uint64_t source, std::int64_t coverage_begin,
                    std::int64_t coverage_end, std::vector<Event> events) {
    return std::make_shared<const EventBlock>(
        BlockMetadata{segment, sequence, source, coverage_begin, coverage_end,
                      1'000'000 + static_cast<std::int64_t>(sequence), 32, 24},
        std::move(events));
}

Candidate seed(std::uint64_t segment = 0) {
    Candidate value;
    value.segment = segment;
    value.bin_number = 1;
    value.bin_begin_us = 1'000;
    value.bin_end_us = 2'000;
    value.onset_us = 1'000;
    value.last_us = 1'400;
    value.first_source_index = 0;
    value.centroid_x = 10.5;
    value.centroid_y = 10.5;
    value.supported_events = 8;
    value.unique_pixels = 4;
    value.on_events = 8;
    value.profile_id = "lunar-night";
    value.profile_revision = 12;
    return value;
}

LunarConfirmationConfig config(bool require_off = true) {
    LunarConfirmationConfig value;
    value.integration_windows_us = {500, 2'000, 10'000, 20'000};
    value.radius_px = 5;
    value.minimum_on_events = 6;
    value.minimum_unique_on_pixels = 3;
    value.off_support_us = 4'000;
    value.minimum_off_events = 2;
    value.require_off_support = require_off;
    value.maximum_history_events = 1'000;
    return value;
}

std::vector<Event> rise() {
    return {{1'000, 10, 10, 1}, {1'050, 11, 10, 1},
            {1'100, 10, 11, 1}, {1'150, 11, 11, 1},
            {1'200, 10, 10, 1}, {1'250, 11, 10, 1},
            {1'300, 10, 11, 1}, {1'400, 11, 11, 1}};
}

std::vector<Event> tail() {
    return {{3'000, 10, 10, 0}, {4'000, 11, 11, 0},
            {5'500, 0, 0, 1}};
}

} // namespace

int main() {
    std::vector<LunarFlash> flashes;
    LunarFlashConfirmer confirmer(config(), [&](const LunarFlash &flash) {
        flashes.push_back(flash);
    });
    const auto on = rise();
    confirmer.consume(block(0, 0, 0, 0, 1'999, on));
    const auto id = confirmer.seed(seed());
    require(id && confirmer.detection_active() && flashes.empty(),
            "initial seed starts pending confirmation and bias inhibition");
    auto later_seed = seed();
    later_seed.last_us = 1'500;
    const auto repeated = confirmer.seed(later_seed);
    require(repeated == id && confirmer.metrics().merged_seeds == 1,
            "duplicate stationary seed extends one candidate");
    confirmer.consume(block(0, 1, on.size(), 2'000, 5'999, tail()));
    require(!confirmer.detection_active() && flashes.size() == 1 &&
                flashes[0].confirmed && flashes[0].id == *id &&
                flashes[0].integration_window_us == 500 &&
                flashes[0].on_counts_by_window ==
                    std::vector<std::size_t>({8, 8, 8, 8}) &&
                flashes[0].on_events == 8 && flashes[0].off_events == 2 &&
                flashes[0].unique_pixels == 4 && flashes[0].unique_on_pixels == 4 &&
                flashes[0].onset_us == 1'000 && flashes[0].last_us == 4'000 &&
                flashes[0].centroid_x == 10.5 && flashes[0].centroid_y == 10.5 &&
                flashes[0].profile_id == "lunar-night" &&
                flashes[0].profile_revision == 12,
            "night flash retains multiscale counts, ON rise, OFF tail and profile");
    require(flashes[0].initial_trigger_us == 1'400 &&
                flashes[0].confirmation_us == 5'500,
            "duplicate extension preserves the first trigger and separate confirmation latency");

    std::vector<LunarFlash> chunked;
    LunarFlashConfirmer chunked_confirmer(config(), [&](const LunarFlash &flash) {
        chunked.push_back(flash);
    });
    chunked_confirmer.consume(block(
        0, 0, 0, 0, 1'199,
        std::vector<Event>(on.begin(), on.begin() + 4)));
    chunked_confirmer.consume(block(
        0, 1, 4, 1'200, 1'999,
        std::vector<Event>(on.begin() + 4, on.end())));
    require(chunked_confirmer.seed(seed()).has_value(), "chunked seed accepted");
    chunked_confirmer.consume(block(0, 2, 8, 2'000, 5'999, tail()));
    require(chunked.size() == 1 && chunked[0].confirmed &&
                chunked[0].on_counts_by_window == flashes[0].on_counts_by_window &&
                chunked[0].on_events == flashes[0].on_events &&
                chunked[0].off_events == flashes[0].off_events &&
                chunked[0].onset_us == flashes[0].onset_us &&
                chunked[0].centroid_x == flashes[0].centroid_x &&
                chunked[0].centroid_y == flashes[0].centroid_y,
            "confirmation is invariant to acquisition callback boundaries");

    // Daylight confirmation does not require a strong OFF tail.
    std::vector<LunarFlash> daylight;
    LunarFlashConfirmer day(config(false), [&](const LunarFlash &flash) {
        daylight.push_back(flash);
    });
    day.consume(block(0, 0, 0, 0, 1'999, rise()));
    require(day.seed(seed()).has_value(), "day seed accepted");
    day.consume(block(0, 1, 8, 2'000, 5'999, {{5'500, 0, 0, 1}}));
    require(daylight.size() == 1 && daylight[0].confirmed &&
                daylight[0].off_events == 0,
            "short daylight flash remains eligible without OFF support");

    // The same no-OFF event is not confirmed by a nighttime policy.
    std::vector<LunarFlash> no_off;
    LunarFlashConfirmer night(config(true), [&](const LunarFlash &flash) {
        no_off.push_back(flash);
    });
    night.consume(block(0, 0, 0, 0, 1'999, rise()));
    require(night.seed(seed()).has_value(), "night seed accepted before OFF check");
    night.consume(block(0, 1, 8, 2'000, 5'999, {{5'500, 0, 0, 1}}));
    require(no_off.size() == 1 && !no_off[0].confirmed &&
                !no_off[0].coverage_truncated,
            "night confirmation distinguishes absent OFF support from missing coverage");

    // Insufficient original ON activity rejects a supported-event seed rather
    // than treating detector summary counts as recorded science events.
    LunarFlashConfirmer weak(config(false));
    weak.consume(block(0, 0, 0, 0, 1'999,
                       {{1'000, 10, 10, 1}, {1'100, 11, 10, 1}}));
    require(!weak.seed(seed()).has_value() && weak.metrics().rejected_seeds == 1,
            "confirmation recounts original events independently");

    // Reset before the OFF window finishes emits an explicitly truncated,
    // unconfirmed result and clears bias inhibition.
    std::vector<LunarFlash> reset;
    LunarFlashConfirmer reset_confirmer(config(false), [&](const LunarFlash &flash) {
        reset.push_back(flash);
    });
    reset_confirmer.consume(block(0, 0, 0, 0, 1'999, rise()));
    require(reset_confirmer.seed(seed()).has_value(), "prepare reset candidate");
    reset_confirmer.consume(block(1, 0, 8, 0, 99, {{50, 1, 1, 0}}));
    require(reset.size() == 1 && reset[0].coverage_truncated &&
                !reset[0].confirmed && !reset_confirmer.detection_active(),
            "timing reset terminates pending confirmation explicitly");

    // A source or temporal gap conservatively prevents scientific confirmation.
    std::vector<LunarFlash> gap;
    LunarFlashConfirmer gapped(config(false), [&](const LunarFlash &flash) {
        gap.push_back(flash);
    });
    gapped.consume(block(0, 0, 0, 0, 1'999, rise()));
    require(gapped.seed(seed()).has_value(), "prepare gapped candidate");
    gapped.consume(block(0, 2, 10, 3'000, 5'999, {{5'500, 0, 0, 1}}));
    require(gap.size() == 1 && gap[0].coverage_truncated && !gap[0].confirmed &&
                gapped.metrics().input_gaps == 1,
            "input discontinuity cannot yield a confirmed flash");

    // Under a confirmation-only memory limit, the held seed still gets an
    // explicit truncated outcome. The caller's original ring is independent.
    auto tight_cfg = config(false);
    tight_cfg.maximum_history_events = 8;
    std::vector<LunarFlash> tight_results;
    LunarFlashConfirmer tight(tight_cfg, [&](const auto &result) { tight_results.push_back(result); });
    tight.consume(block(0, 0, 0, 0, 1'999, rise()));
    require(tight.seed(seed()).has_value(), "budget fixture seeds before pressure");
    tight.consume(block(0, 1, 8, 2'000, 5'999, tail()));
    require(tight.metrics().history_budget_evictions == 3 &&
                tight_results.size() == 1 && tight_results[0].coverage_truncated &&
                !tight_results[0].confirmed, "confirmation memory pressure has an explicit coverage result");

    // The index borrows from immutable event blocks and releases the last
    // reference when it has evicted every event from a block.
    tight_cfg.maximum_history_events = 3;
    LunarFlashConfirmer borrowed(tight_cfg);
    auto input = block(0, 0, 0, 0, 1'999, rise());
    std::weak_ptr<const EventBlock> retained = input;
    borrowed.consume(input);
    input.reset();
    require(!retained.expired() && borrowed.metrics().history_budget_evictions == 5,
            "partially retained block is still owned by lunar history");
    borrowed.consume(block(0, 1, 8, 2'000, 5'999, tail()));
    require(retained.expired() && borrowed.metrics().history_budget_evictions == 8,
            "completed block retention releases the final reference");

    return EXIT_SUCCESS;
}
