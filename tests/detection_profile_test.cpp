#include "profiles/live_profiles.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <vector>

namespace {

void require(bool condition, const char *message) {
    if (!condition) throw std::runtime_error(message);
}

std::vector<ebc::detection::Candidate> replay(
    const ebc::profiles::DetectionProfile &profile) {
    const std::vector<ebc::acquisition::Event> events{
        {0, 0, 0, 1}, {1, 1, 0, 1}, {2, 0, 1, 1}, {3, 1, 1, 1},
        {4, 0, 1, 1}, {5, 7, 7, 0},
    };
    auto detector_profile = profile.detector;
    detector_profile.minimum_unique_pixels = 2;
    detector_profile.minimum_cluster_events = 2;
    std::vector<ebc::detection::Candidate> candidates;
    ebc::detection::SpatiotemporalDetector detector(
        detector_profile, [&](const auto &candidate) { candidates.push_back(candidate); });
    detector.consume(std::make_shared<const ebc::acquisition::EventBlock>(
        ebc::acquisition::BlockMetadata{0, 0, 0, 0, 5, 1'000'000'000, 8, 8},
        events));
    detector.flush();
    return candidates;
}

class TemporaryDirectory final {
public:
    TemporaryDirectory() {
        const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() /
               ("ebc-profile-test-" + std::to_string(nonce));
        if (!std::filesystem::create_directory(path)) {
            throw std::runtime_error("could not create profile test directory");
        }
    }
    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
    std::filesystem::path path;
};

void dark_pixel_calibration() {
    using namespace ebc;
    detection::HotPixelCalibration configuration;
    configuration.width = configuration.height = 16;
    configuration.serial = "dark-test";
    detection::DarkPixelSurvey survey(configuration);
    std::uint64_t index = 0;
    auto block = [&](std::uint64_t segment, std::uint64_t sequence, std::vector<acquisition::Event> events) {
        const auto metadata = acquisition::BlockMetadata{segment, sequence, index,
            events.front().camera_us, events.back().camera_us, 1, 16, 16};
        index += events.size();
        return acquisition::EventBlock(metadata, std::move(events));
    };
    for (int window = 0; window < 3; ++window) {
        const auto base = window * configuration.window_us;
        std::vector<acquisition::Event> events;
        for (int i = 0; i < 600; ++i) {
            events.insert(events.end(), {{base+i, 0,0,0}, {base+i, 1,0,1},
                                         {base+i, 2,0,0}, {base+i, 2,0,1}});
            if (window == 0) events.push_back({base+i, 3,0,1});
        }
        require(!survey.consume(block(0, window, std::move(events))), "only complete after the final boundary");
    }
    require(survey.consume(block(0, 3, {{30'000'000, 5, 5, 0}})), "dark exposure reached final boundary");
    const auto mask = std::make_shared<detection::HotPixelCalibration>(std::move(survey).take());
    require(mask->pixels.size() == 3 && mask->pixels[0].polarities == 1 &&
            mask->pixels[1].polarities == 2 && mask->pixels[2].polarities == 3,
            "persistent same-polarity defects survive and one-window bursts do not");
    const auto restored = detection::read_hot_pixels(detection::hot_pixel_json(*mask));
    require(restored->pixels.size() == 3 && restored->pixels.back().minimum_counts[1] == 600,
            "polarity and rates survive mask export");
    auto profile = profiles::defaults().front();
    profiles::LiveProfiles live(profile, 16, 16, 2'000'000, "dark-test");
    live.stage_mask(restored);
    require(!live.active(), "mask is staged until a boundary");
    const auto settings = live.apply_at(0, 1000, 120, 1001, -1, [&](const auto &record) {
        require(record.boundary_us == 1000 && record.first_source == 120 &&
                profiles::from_json(nlohmann::json::parse(record.json)).calibrated_mask->pixels.size() == 3,
                "resolved mask history contains source and camera boundaries");
    });
    require(settings && settings->hot_pixels->contains(0, 0, 0) &&
            !settings->hot_pixels->contains(0, 0, 1), "detector lookup respects polarity");

    for (const bool reset : {false, true}) {
        detection::DarkPixelSurvey invalid(configuration);
        invalid.consume(block(0, 0, {{0, 0, 0, 0}}));
        bool rejected = false;
        try {
            invalid.consume(block(reset ? 1 : 0, reset ? 1 : 2, {{1, 0, 0, 0}}));
        } catch (const std::runtime_error &) { rejected = true; }
        require(rejected && live.active()->calibrated_mask == restored,
                "interrupted calibration leaves the previous mask active");
    }
    detection::DarkPixelSurvey light(configuration);
    std::vector<acquisition::Event> lit;
    for (std::uint16_t x = 0; x < 16; ++x)
        for (std::uint16_t y = 0; y < 16; ++y)
            for (int i = 0; i < 5; ++i) lit.push_back({0, x, y, 0});
    light.consume(block(0, 0, std::move(lit)));
    bool rejected = false;
    try { light.consume(block(0, 1, {{10'000'000, 0, 0, 0}})); }
    catch (const std::runtime_error &) { rejected = true; }
    require(rejected && live.active()->calibrated_mask == restored,
            "widespread illumination leaves the previous mask active");

    detection::DarkPixelSurvey stable(configuration);
    for (int window = 0; window < 3; ++window) {
        std::vector<acquisition::Event> background;
        for (int slice = 0; slice < 5; ++slice) {
            const auto time = window * configuration.window_us + slice * 2'000'000;
            for (std::uint16_t x = 0; x < 16; ++x)
                for (std::uint16_t y = 0; y < 16; ++y)
                    background.push_back({time, x, y, 0});
            for (int i = 0; i < 120; ++i) background.push_back({time, 3, 4, 1});
        }
        require(!stable.consume(block(0, window, std::move(background))),
                "widespread steady dark noise can be measured");
    }
    require(stable.consume(block(0, 3, {{30'000'000, 5, 5, 0}})), "stable survey completed");
    const auto stable_mask = std::move(stable).take();
    require(stable_mask.pixels.size() == 1 && stable_mask.pixels.front().x == 3 &&
                stable_mask.pixels.front().y == 4 && stable_mask.pixels.front().polarities == 2,
            "broad steady background does not prevent selecting a persistent hot pixel");

    live.stage_mask({});
    require(live.active()->calibrated_mask != nullptr, "clearing is staged as a revision");
    live.apply_at(0, 10'000, 140, 10'001, -1, [](const auto &) {});
    require(!live.active()->calibrated_mask, "clear applies at the next boundary");
}

} // namespace

int main() {
    dark_pixel_calibration();
    constexpr std::uint16_t width = 1280;
    constexpr std::uint16_t height = 720;
    constexpr std::int64_t history_us = 2'000'000;
    const auto builtins = ebc::profiles::defaults();
    require(builtins.size() == 3 && builtins[0].kind == ebc::profiles::ObservationKind::LunarNight &&
                builtins[1].detector.bin_us == 2'000 &&
                builtins[2].detector.polarity == ebc::detection::Polarity::Both &&
                builtins[2].pre_trigger_us == 1'000'000,
            "night, daytime and meteor defaults match the trial configurations");
    for (const auto &profile : builtins) {
        ebc::profiles::validate(profile, width, height, history_us);
    }

    TemporaryDirectory temporary;
    const auto path = temporary.path / "night.json";
    ebc::profiles::save(path, builtins[0], false, width, height, history_us);
    const auto loaded = ebc::profiles::load(path, width, height, history_us);
    require(loaded == builtins[0], "saved profile reloads with identical resolved values");
    require(replay(loaded) == replay(builtins[0]),
            "saved and loaded profiles produce identical replay candidates");

    bool collision = false;
    try {
        ebc::profiles::save(path, builtins[0], false, width, height, history_us);
    } catch (const std::runtime_error &) {
        collision = true;
    }
    require(collision, "save-as never overwrites an existing profile");

    auto custom = ebc::profiles::duplicate(builtins[0], "my-night", "My night");
    custom.detector.support_lookback_us = 1'500;
    ebc::profiles::save(path, custom, true, width, height, history_us);
    require(ebc::profiles::load(path, width, height, history_us) == custom &&
                !custom.builtin && custom.detector.revision == 0,
            "duplicate and explicit overwrite preserve custom overrides");
    const auto removable_path = temporary.path / "removable.json";
    ebc::profiles::save(removable_path, custom, false, width, height, history_us);
    ebc::profiles::remove_custom_file(removable_path, width, height, history_us);
    require(!std::filesystem::exists(removable_path),
            "validated custom profiles can be deleted");
    const auto builtin_path = temporary.path / "builtin.json";
    ebc::profiles::save(builtin_path, builtins[0], false, width, height, history_us);
    bool builtin_delete_rejected = false;
    try {
        ebc::profiles::remove_custom_file(builtin_path, width, height, history_us);
    } catch (const std::invalid_argument &) {
        builtin_delete_rejected = true;
    }
    require(builtin_delete_rejected && std::filesystem::exists(builtin_path),
            "built-in profile deletion is refused without changing the file");

    ebc::profiles::AtomicProfile active;
    active.stage(builtins[0], width, height, history_us);
    const auto first = active.activate_at(0, 10);
    require(first && first->current.detector.revision == 1 &&
                first->resolved_json.find("configuration_revision") != std::string::npos,
            "profile activates atomically at an explicit bin with resolved JSON");

    auto malformed = ebc::profiles::to_json(custom);
    malformed["version"] = 99;
    const auto invalid_path = temporary.path / "invalid.json";
    {
        std::ofstream output(invalid_path);
        output << malformed.dump();
    }
    bool invalid = false;
    try {
        active.stage(ebc::profiles::load(invalid_path, width, height, history_us),
                     width, height, history_us);
    } catch (const std::exception &) {
        invalid = true;
    }
    require(invalid && active.active() && active.active()->id == "lunar-night" &&
                !active.has_pending(),
            "invalid or unsupported file preserves the last active profile");

    malformed = ebc::profiles::to_json(custom);
    malformed["detection"]["unknown"] = 1;
    bool unknown = false;
    try {
        (void)ebc::profiles::from_json(malformed);
    } catch (const std::invalid_argument &) {
        unknown = true;
    }
    require(unknown, "unknown fields are rejected with strict schema validation");

    malformed = ebc::profiles::to_json(custom);
    malformed["detection"]["maximum_supported_events_per_bin"] = -1;
    bool negative_budget = false;
    try {
        (void)ebc::profiles::from_json(malformed);
    } catch (const std::invalid_argument &) {
        negative_budget = true;
    }
    malformed = ebc::profiles::to_json(custom);
    malformed["detection"]["bin_us"] = 2.5;
    bool fractional_units = false;
    try {
        (void)ebc::profiles::from_json(malformed);
    } catch (const std::invalid_argument &) {
        fractional_units = true;
    }
    require(negative_budget && fractional_units,
            "negative unsigned budgets and fractional integer units are rejected");

    auto impossible = custom;
    impossible.pre_trigger_us = history_us + 1;
    bool history_rejected = false;
    try {
        active.stage(impossible, width, height, history_us);
    } catch (const std::invalid_argument &) {
        history_rejected = true;
    }
    require(history_rejected && !active.has_pending(),
            "profile requiring unavailable pre-trigger history is rejected atomically");

    active.stage(custom, width, height, history_us);
    const auto second = active.activate_at(0, 11);
    require(second && second->previous && second->previous->id == "lunar-night" &&
                second->current.id == "my-night" &&
                second->current.detector.revision == 2,
            "profile changes retain previous and current configurations with revisions");

    auto old = custom;
    old.detector.bin_us = 100;
    old.detector.minimum_neighbours = 1;
    old.detector.minimum_unique_pixels = 2;
    old.detector.minimum_cluster_events = 2;
    old.pre_trigger_us = 0;
    old.post_trigger_us = 100;
    auto next = old;
    next.detector.polarity = ebc::detection::Polarity::Off;
    next.detector.bin_us = 80;
    ebc::profiles::LiveProfiles live(old, 8, 8, history_us);
    std::vector<ebc::recording::ProfileRevision> changes;
    std::vector<ebc::detection::Candidate> candidates;
    std::vector<ebc::recording::MaterializedTriggerWindow> windows;
    ebc::processing::LiveSciencePipeline pipeline(history_us, 1 << 20,
        old.detector, old.pre_trigger_us, old.post_trigger_us,
        [&](auto, const auto &candidate) { candidates.push_back(candidate); },
        [&](auto &&window) { windows.push_back(std::move(window)); }, {}, {},
        [&](auto segment, auto boundary, auto source, auto time, auto serialized_end) {
            return live.apply_at(segment, boundary, source, time, serialized_end,
                [&](auto change) { changes.push_back(std::move(change)); });
        });
    const auto feed = [&](auto sequence, auto source, auto begin, auto end,
                          std::vector<ebc::acquisition::Event> events) {
        pipeline.consume(std::make_shared<const ebc::acquisition::EventBlock>(
            ebc::acquisition::BlockMetadata{0, sequence, source, begin, end, 0, 8, 8},
            std::move(events)));
    };
    feed(0U, 0U, 0, 60, {{0, 1, 1, 1}, {1, 1, 2, 1}, {2, 2, 2, 1}});
    live.stage(next);
    auto invalid_draft = next;
    invalid_draft.pre_trigger_us = history_us + 1;
    bool rejected_edit = false;
    try { live.stage(invalid_draft); }
    catch (const std::invalid_argument &) { rejected_edit = true; }
    feed(1U, 3U, 60, 300, {{70, 2, 1, 1}, {100, 1, 1, 0}, {101, 1, 2, 0},
                             {102, 2, 2, 0}, {200, 7, 7, 1}, {300, 7, 7, 1}});
    pipeline.finish();
    require(rejected_edit && changes.size() == 2 && changes[1].boundary_us == 100 &&
                changes[1].first_source == 4 && changes[1].revision == 2,
            "invalid edit preserves the valid pending change and exact in-block boundary");
    require(candidates.size() == 2 && candidates[0].profile_revision == 1 &&
                candidates[0].on_events == 3 && candidates[0].bin_end_us == 100 &&
                candidates[1].profile_revision == 2 && candidates[1].off_events == 2 &&
                candidates[1].bin_begin_us == 100 && candidates[1].bin_end_us == 160,
            "old and new events use separate resolved settings in one callback");
    auto recorded = ebc::profiles::from_json(nlohmann::json::parse(changes[1].json));
    next.detector.revision = 2;
    require(recorded == next && windows.size() == 1 && windows[0].event_count() == 9 &&
                windows[0].end_camera_us_exclusive == 320,
            "recorded overrides round-trip and merged trigger window retains original events");

    auto long_history = next;
    long_history.pre_trigger_us = 160;
    live.stage(long_history);
    const auto log = [&](auto change) { changes.push_back(std::move(change)); };
    require(!live.apply_at(0, 320, 9, 320, 320, log) && changes.size() == 2,
            "a longer pre-trigger window waits while it would precede emitted data");
    require(live.apply_at(0, 480, 20, 480, 320, log).has_value() &&
                changes.back().revision == 3 && changes.back().boundary_us == 480,
            "deferred activation applies at the first tested safe boundary");

    return 0;
}
