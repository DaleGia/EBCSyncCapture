#include "profiles/detection_profile.hpp"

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

} // namespace

int main() {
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

    return 0;
}
