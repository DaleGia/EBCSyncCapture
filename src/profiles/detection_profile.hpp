#pragma once
#include "detection/hot_pixel_calibration.hpp"

#include "detection/spatiotemporal.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace ebc::profiles {

enum class ObservationKind { LunarNight, LunarDay, Meteor, Custom };

struct AdaptiveThreshold {
    bool enabled{false};
    double sigma{6.0};
    std::size_t minimum_extra_events{0};
    std::size_t maximum_extra_events{100'000};

    bool operator==(const AdaptiveThreshold &other) const noexcept {
        return enabled == other.enabled && sigma == other.sigma &&
               minimum_extra_events == other.minimum_extra_events &&
               maximum_extra_events == other.maximum_extra_events;
    }
};

struct HotPixelPolicy {
    bool enabled{true};
    double maximum_pixel_rate_eps{5'000.0};
    std::int64_t evaluation_window_us{5'000'000};

    bool operator==(const HotPixelPolicy &other) const noexcept {
        return enabled == other.enabled &&
               maximum_pixel_rate_eps == other.maximum_pixel_rate_eps &&
               evaluation_window_us == other.evaluation_window_us;
    }
};

struct DetectionProfile {
    static constexpr int schema_version = 1;
    std::string id;
    std::string name;
    ObservationKind kind{ObservationKind::Custom};
    bool builtin{false};
    detection::Profile detector;
    std::int64_t pre_trigger_us{100'000};
    std::int64_t post_trigger_us{250'000};
    std::vector<std::int64_t> integration_windows_us{500, 2'000, 10'000, 20'000};
    AdaptiveThreshold adaptive;
    HotPixelPolicy hot_pixels;
    std::shared_ptr<const detection::HotPixelCalibration> calibrated_mask;

    bool operator==(const DetectionProfile &other) const {
        return id == other.id && name == other.name && kind == other.kind &&
               builtin == other.builtin && detector.id == other.detector.id &&
               detector.revision == other.detector.revision &&
               detector.support_radius_px == other.detector.support_radius_px &&
               detector.support_lookback_us == other.detector.support_lookback_us &&
               detector.minimum_neighbours == other.detector.minimum_neighbours &&
               detector.cluster_radius_px == other.detector.cluster_radius_px &&
               detector.minimum_unique_pixels == other.detector.minimum_unique_pixels &&
               detector.minimum_cluster_events == other.detector.minimum_cluster_events &&
               detector.bin_us == other.detector.bin_us &&
               detector.bin_origin_us == other.detector.bin_origin_us &&
               detector.polarity == other.detector.polarity &&
               detector.maximum_supported_events_per_bin ==
                   other.detector.maximum_supported_events_per_bin &&
               pre_trigger_us == other.pre_trigger_us &&
               post_trigger_us == other.post_trigger_us &&
               integration_windows_us == other.integration_windows_us &&
               adaptive == other.adaptive && hot_pixels == other.hot_pixels &&
               (calibrated_mask == other.calibrated_mask ||
                (calibrated_mask && other.calibrated_mask &&
                 detection::hot_pixel_json(*calibrated_mask) ==
                 detection::hot_pixel_json(*other.calibrated_mask)));
    }
};

inline const char *kind_name(ObservationKind kind) {
    switch (kind) {
    case ObservationKind::LunarNight:
        return "lunar_night";
    case ObservationKind::LunarDay:
        return "lunar_day";
    case ObservationKind::Meteor:
        return "meteor";
    case ObservationKind::Custom:
        return "custom";
    }
    throw std::invalid_argument("invalid observation kind");
}

inline ObservationKind parse_kind(const std::string &value) {
    if (value == "lunar_night") return ObservationKind::LunarNight;
    if (value == "lunar_day") return ObservationKind::LunarDay;
    if (value == "meteor") return ObservationKind::Meteor;
    if (value == "custom") return ObservationKind::Custom;
    throw std::invalid_argument("unsupported observation kind: " + value);
}

inline const char *polarity_name(detection::Polarity polarity) {
    switch (polarity) {
    case detection::Polarity::Both:
        return "both";
    case detection::Polarity::Off:
        return "off";
    case detection::Polarity::On:
        return "on";
    }
    throw std::invalid_argument("invalid detection polarity");
}

inline detection::Polarity parse_polarity(const std::string &value) {
    if (value == "both") return detection::Polarity::Both;
    if (value == "off") return detection::Polarity::Off;
    if (value == "on") return detection::Polarity::On;
    throw std::invalid_argument("unsupported detection polarity: " + value);
}

inline void validate(const DetectionProfile &profile, std::uint16_t width,
                     std::uint16_t height, std::int64_t available_history_us) {
    const auto &d = profile.detector;
    if (d.support_radius_px < 1 || d.support_radius_px > 64)
        throw std::invalid_argument("spatial_radius_px must be in 1..64 px");
    if (d.cluster_radius_px < 1 || d.cluster_radius_px > 64)
        throw std::invalid_argument("cluster_radius_px must be in 1..64 px");
    if (d.bin_us < 1 || d.bin_us > 60'000'000 || d.bin_origin_us < 0)
        throw std::invalid_argument("bin_us must be in 1..60000000 us and bin_origin_us must be nonnegative");
    if (profile.kind == ObservationKind::Meteor && (d.bin_us < 1'000 || d.bin_us > 20'000))
        throw std::invalid_argument("meteor bin_us must be in 1000..20000 us");
    if (d.support_lookback_us < 1 || d.support_lookback_us > 60'000'000)
        throw std::invalid_argument("temporal_radius_us must be in 1..60000000 us");
    if (profile.pre_trigger_us < 0 || profile.pre_trigger_us > available_history_us ||
        (profile.pre_trigger_us > 0 && profile.detector.bin_us > 0 &&
         1 + (profile.pre_trigger_us - 1) / profile.detector.bin_us >
             available_history_us / profile.detector.bin_us))
        throw std::invalid_argument("pre_trigger_us rounded to whole bins exceeds retained history budget (" +
                                    std::to_string(available_history_us) + " us)");
    if (profile.id.empty() || profile.id.size() > 128 || profile.name.empty() ||
        profile.name.size() > 256 || profile.detector.id != profile.id ||
        profile.pre_trigger_us < 0 || profile.post_trigger_us < 0 ||
        profile.post_trigger_us > 3'600'000'000LL ||
        available_history_us < 0 || profile.pre_trigger_us > available_history_us ||
        profile.integration_windows_us.empty() ||
        !std::isfinite(profile.adaptive.sigma) || profile.adaptive.sigma < 0.0 ||
        profile.adaptive.minimum_extra_events > profile.adaptive.maximum_extra_events ||
        profile.adaptive.maximum_extra_events >
            profile.detector.maximum_supported_events_per_bin ||
        !std::isfinite(profile.hot_pixels.maximum_pixel_rate_eps) ||
        profile.hot_pixels.maximum_pixel_rate_eps <= 0.0 ||
        profile.hot_pixels.maximum_pixel_rate_eps > 1e9 ||
        profile.hot_pixels.evaluation_window_us <= 0 ||
        profile.hot_pixels.evaluation_window_us > 3'600'000'000LL ||
        profile.detector.support_lookback_us > 60'000'000 ||
        profile.detector.bin_us > 60'000'000 ||
        profile.detector.maximum_supported_events_per_bin > 100'000'000 ||
        profile.detector.minimum_cluster_events >
            profile.detector.maximum_supported_events_per_bin) {
        throw std::invalid_argument("check profile identity, post_trigger_us, detector budget, and optional threshold policies");
    }
    detection::validate_profile(profile.detector);
    if (width == 0 || height == 0 ||
        profile.detector.minimum_unique_pixels >
            static_cast<std::size_t>(width) * height) {
        throw std::invalid_argument("detection profile incompatible with sensor geometry");
    }
    if (!std::is_sorted(profile.integration_windows_us.begin(),
                        profile.integration_windows_us.end()) ||
        std::adjacent_find(profile.integration_windows_us.begin(),
                           profile.integration_windows_us.end()) !=
            profile.integration_windows_us.end() ||
        profile.integration_windows_us.front() <= 0) {
        throw std::invalid_argument("integration windows must be positive, sorted and unique");
    }
    if (profile.integration_windows_us.back() > 60'000'000) {
        throw std::invalid_argument("integration window exceeds supported limit");
    }
    if (profile.calibrated_mask && (profile.calibrated_mask->width != width ||
                                    profile.calibrated_mask->height != height))
        throw std::invalid_argument("calibrated hot-pixel mask does not match sensor geometry");
    // Construction performs the exact geometry-dependent neighbour check.
    detection::TimestampSurface geometry_check(width, height, profile.detector);
    (void)geometry_check;
}

inline nlohmann::json to_json(const DetectionProfile &profile) {
    nlohmann::json result = {
        {"schema", "EBCSyncCapture-detection-profile"},
        {"version", DetectionProfile::schema_version},
        {"id", profile.id},
        {"name", profile.name},
        {"kind", kind_name(profile.kind)},
        {"builtin", profile.builtin},
        {"configuration_revision", profile.detector.revision},
        {"detection", {
            {"spatial_radius_px", profile.detector.support_radius_px},
            {"temporal_radius_us", profile.detector.support_lookback_us},
            {"minimum_neighbours", profile.detector.minimum_neighbours},
            {"cluster_radius_px", profile.detector.cluster_radius_px},
            {"minimum_unique_pixels", profile.detector.minimum_unique_pixels},
            {"minimum_cluster_events", profile.detector.minimum_cluster_events},
            {"bin_us", profile.detector.bin_us},
            {"bin_origin_us", profile.detector.bin_origin_us},
            {"polarity", polarity_name(profile.detector.polarity)},
            {"maximum_supported_events_per_bin",
             profile.detector.maximum_supported_events_per_bin},
        }},
        {"recording", {
            {"pre_trigger_us", profile.pre_trigger_us},
            {"post_trigger_us", profile.post_trigger_us},
        }},
        {"integration_windows_us", profile.integration_windows_us},
        {"adaptive_threshold", {
            {"enabled", profile.adaptive.enabled},
            {"sigma", profile.adaptive.sigma},
            {"minimum_extra_events", profile.adaptive.minimum_extra_events},
            {"maximum_extra_events", profile.adaptive.maximum_extra_events},
        }},
        {"hot_pixels", {
            {"enabled", profile.hot_pixels.enabled},
            {"maximum_pixel_rate_eps", profile.hot_pixels.maximum_pixel_rate_eps},
            {"evaluation_window_us", profile.hot_pixels.evaluation_window_us},
        }},
    };
    if (profile.calibrated_mask)
        result["hot_pixels"]["mask"] = detection::hot_pixel_json(*profile.calibrated_mask);
    return result;
}

inline void require_keys(const nlohmann::json &object,
                         std::initializer_list<const char *> expected,
                         const char *context) {
    if (!object.is_object()) {
        throw std::invalid_argument(std::string(context) + " must be an object");
    }
    std::set<std::string> actual;
    for (const auto &item : object.items()) actual.insert(item.key());
    std::set<std::string> wanted;
    for (const auto *key : expected) wanted.emplace(key);
    if (actual != wanted) {
        throw std::invalid_argument(std::string(context) + " has missing or unknown fields");
    }
}

inline void require_string(const nlohmann::json &object, const char *key) {
    if (!object.at(key).is_string()) {
        throw std::invalid_argument(std::string(key) + " must be a string");
    }
}

inline void require_boolean(const nlohmann::json &object, const char *key) {
    if (!object.at(key).is_boolean()) {
        throw std::invalid_argument(std::string(key) + " must be a boolean");
    }
}

inline void require_integer(const nlohmann::json &object, const char *key) {
    if (!object.at(key).is_number_integer()) {
        throw std::invalid_argument(std::string(key) + " must be an integer");
    }
}

inline void require_nonnegative_integer(const nlohmann::json &object,
                                        const char *key) {
    require_integer(object, key);
    if (object.at(key).is_number_integer() && !object.at(key).is_number_unsigned() &&
        object.at(key).get<std::int64_t>() < 0) {
        throw std::invalid_argument(std::string(key) + " must be nonnegative");
    }
}

inline void require_number(const nlohmann::json &object, const char *key) {
    if (!object.at(key).is_number()) {
        throw std::invalid_argument(std::string(key) + " must be numeric");
    }
}

inline DetectionProfile from_json(const nlohmann::json &document) {
    require_keys(document,
                 {"schema", "version", "id", "name", "kind", "builtin",
                  "configuration_revision", "detection", "recording", "integration_windows_us",
                  "adaptive_threshold", "hot_pixels"},
                 "profile");
    if (document.at("schema").get<std::string>() !=
            "EBCSyncCapture-detection-profile" ||
        document.at("version").get<int>() != DetectionProfile::schema_version) {
        throw std::invalid_argument("unsupported detection profile schema or version");
    }
    const auto &detection = document.at("detection");
    const auto &recording = document.at("recording");
    const auto &adaptive = document.at("adaptive_threshold");
    auto hot_pixels = document.at("hot_pixels");
    const auto mask = hot_pixels.contains("mask") ? detection::read_hot_pixels(hot_pixels.at("mask")) : nullptr;
    if (mask) hot_pixels.erase("mask");
    require_keys(detection,
                 {"spatial_radius_px", "temporal_radius_us", "minimum_neighbours",
                  "cluster_radius_px", "minimum_unique_pixels",
                  "minimum_cluster_events", "bin_us", "polarity",
                  "bin_origin_us", "maximum_supported_events_per_bin"},
                 "detection");
    require_keys(recording, {"pre_trigger_us", "post_trigger_us"}, "recording");
    require_keys(adaptive,
                 {"enabled", "sigma", "minimum_extra_events",
                  "maximum_extra_events"},
                 "adaptive_threshold");
    require_keys(hot_pixels,
                 {"enabled", "maximum_pixel_rate_eps", "evaluation_window_us"},
                 "hot_pixels");
    require_string(document, "schema");
    require_integer(document, "version");
    require_string(document, "id");
    require_string(document, "name");
    require_string(document, "kind");
    require_boolean(document, "builtin");
    require_nonnegative_integer(document, "configuration_revision");
    for (const auto *key : {"spatial_radius_px", "temporal_radius_us",
                            "minimum_neighbours", "cluster_radius_px",
                            "minimum_unique_pixels", "minimum_cluster_events",
                            "bin_us", "bin_origin_us",
                            "maximum_supported_events_per_bin"}) {
        require_nonnegative_integer(detection, key);
    }
    require_string(detection, "polarity");
    require_nonnegative_integer(recording, "pre_trigger_us");
    require_nonnegative_integer(recording, "post_trigger_us");
    if (!document.at("integration_windows_us").is_array()) {
        throw std::invalid_argument("integration_windows_us must be an array");
    }
    for (const auto &window : document.at("integration_windows_us")) {
        if (!window.is_number_integer() ||
            (!window.is_number_unsigned() && window.get<std::int64_t>() < 0)) {
            throw std::invalid_argument("integration windows must be nonnegative integers");
        }
    }
    require_boolean(adaptive, "enabled");
    require_number(adaptive, "sigma");
    require_nonnegative_integer(adaptive, "minimum_extra_events");
    require_nonnegative_integer(adaptive, "maximum_extra_events");
    require_boolean(hot_pixels, "enabled");
    require_number(hot_pixels, "maximum_pixel_rate_eps");
    require_nonnegative_integer(hot_pixels, "evaluation_window_us");

    DetectionProfile profile;
    profile.id = document.at("id").get<std::string>();
    profile.name = document.at("name").get<std::string>();
    profile.kind = parse_kind(document.at("kind").get<std::string>());
    profile.builtin = document.at("builtin").get<bool>();
    profile.detector.id = profile.id;
    profile.detector.revision =
        document.at("configuration_revision").get<std::uint64_t>();
    profile.detector.support_radius_px = detection.at("spatial_radius_px").get<std::int32_t>();
    profile.detector.support_lookback_us = detection.at("temporal_radius_us").get<std::int64_t>();
    profile.detector.minimum_neighbours = detection.at("minimum_neighbours").get<std::size_t>();
    profile.detector.cluster_radius_px = detection.at("cluster_radius_px").get<std::int32_t>();
    profile.detector.minimum_unique_pixels = detection.at("minimum_unique_pixels").get<std::size_t>();
    profile.detector.minimum_cluster_events = detection.at("minimum_cluster_events").get<std::size_t>();
    profile.detector.bin_us = detection.at("bin_us").get<std::int64_t>();
    profile.detector.bin_origin_us =
        detection.at("bin_origin_us").get<std::int64_t>();
    profile.detector.polarity = parse_polarity(detection.at("polarity").get<std::string>());
    profile.detector.maximum_supported_events_per_bin =
        detection.at("maximum_supported_events_per_bin").get<std::size_t>();
    profile.pre_trigger_us = recording.at("pre_trigger_us").get<std::int64_t>();
    profile.post_trigger_us = recording.at("post_trigger_us").get<std::int64_t>();
    profile.integration_windows_us =
        document.at("integration_windows_us").get<std::vector<std::int64_t>>();
    profile.adaptive = {
        adaptive.at("enabled").get<bool>(), adaptive.at("sigma").get<double>(),
        adaptive.at("minimum_extra_events").get<std::size_t>(),
        adaptive.at("maximum_extra_events").get<std::size_t>()};
    profile.hot_pixels = {
        hot_pixels.at("enabled").get<bool>(),
        hot_pixels.at("maximum_pixel_rate_eps").get<double>(),
        hot_pixels.at("evaluation_window_us").get<std::int64_t>()};
    profile.calibrated_mask = mask;
    return profile;
}

inline DetectionProfile load(const std::filesystem::path &path,
                             std::uint16_t width, std::uint16_t height,
                             std::int64_t available_history_us) {
    std::ifstream input(path);
    if (!input) throw std::runtime_error("cannot open detection profile: " + path.string());
    try {
        auto profile = from_json(nlohmann::json::parse(input));
        validate(profile, width, height, available_history_us);
        return profile;
    } catch (const nlohmann::json::exception &error) {
        throw std::invalid_argument(std::string("invalid detection profile JSON: ") + error.what());
    }
}

inline void save(const std::filesystem::path &path, const DetectionProfile &profile,
                 bool overwrite, std::uint16_t width, std::uint16_t height,
                 std::int64_t available_history_us) {
    validate(profile, width, height, available_history_us);
    if (path.empty()) throw std::invalid_argument("empty detection profile path");
    const auto temporary = path.string() + ".tmp";
    if (std::filesystem::exists(temporary)) {
        throw std::runtime_error("stale detection profile temporary file exists");
    }
    if (!overwrite && std::filesystem::exists(path)) {
        throw std::runtime_error("detection profile already exists");
    }
    {
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        if (!output) throw std::runtime_error("cannot create detection profile temporary file");
        output << to_json(profile).dump(2) << '\n';
        output.flush();
        if (!output) {
            std::error_code ignored;
            std::filesystem::remove(temporary, ignored);
            throw std::runtime_error("failed writing detection profile");
        }
    }
    std::error_code error;
    if (overwrite) {
        std::filesystem::rename(temporary, path, error);
    } else {
        std::filesystem::create_hard_link(temporary, path, error);
        if (!error) {
            std::error_code cleanup;
            std::filesystem::remove(temporary, cleanup);
            if (cleanup) error = cleanup;
        }
    }
    if (error) {
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        throw std::runtime_error("failed to publish detection profile: " + error.message());
    }
}

inline DetectionProfile duplicate(const DetectionProfile &source, std::string id,
                                  std::string name) {
    auto result = source;
    result.id = std::move(id);
    result.name = std::move(name);
    result.builtin = false;
    result.detector.id = result.id;
    result.detector.revision = 0;
    return result;
}

inline void remove_custom_file(const std::filesystem::path &path,
                               std::uint16_t width, std::uint16_t height,
                               std::int64_t available_history_us) {
    const auto profile = load(path, width, height, available_history_us);
    if (profile.builtin) {
        throw std::invalid_argument("built-in detection profiles cannot be deleted");
    }
    std::error_code error;
    if (!std::filesystem::remove(path, error) || error) {
        throw std::runtime_error("failed to delete custom detection profile: " +
                                 (error ? error.message() : std::string("file missing")));
    }
}

inline std::vector<DetectionProfile> defaults() {
    DetectionProfile night;
    night.id = night.detector.id = "lunar-night";
    night.name = "Lunar night";
    night.kind = ObservationKind::LunarNight;
    night.builtin = true;
    night.detector.revision = 1;

    auto day = night;
    day.id = day.detector.id = "lunar-day";
    day.name = "Lunar daytime";
    day.kind = ObservationKind::LunarDay;
    day.detector.support_lookback_us = 500;
    day.detector.minimum_unique_pixels = 3;
    day.detector.minimum_cluster_events = 5;
    day.detector.bin_us = 2'000;
    day.pre_trigger_us = 50'000;
    day.post_trigger_us = 150'000;

    auto meteor = night;
    meteor.id = meteor.detector.id = "meteor-fireball";
    meteor.name = "Meteor and fireball";
    meteor.kind = ObservationKind::Meteor;
    meteor.detector.support_radius_px = 4;
    meteor.detector.support_lookback_us = 5'000;
    meteor.detector.minimum_neighbours = 3;
    meteor.detector.cluster_radius_px = 4;
    meteor.detector.minimum_unique_pixels = 5;
    meteor.detector.minimum_cluster_events = 10;
    meteor.detector.bin_us = 20'000;
    meteor.detector.polarity = detection::Polarity::Both;
    meteor.pre_trigger_us = 1'000'000;
    meteor.post_trigger_us = 2'000'000;
    return {night, day, meteor};
}

struct Activation {
    std::uint64_t segment{0};
    std::int64_t bin_number{0};
    std::optional<DetectionProfile> previous;
    DetectionProfile current;
    std::string resolved_json;
};

class AtomicProfile final {
public:
    void stage(DetectionProfile profile, std::uint16_t width, std::uint16_t height,
               std::int64_t available_history_us) {
        validate(profile, width, height, available_history_us);
        pending_ = std::move(profile);
    }

    bool has_pending() const noexcept { return pending_.has_value(); }
    const std::optional<DetectionProfile> &pending() const noexcept { return pending_; }
    const std::optional<DetectionProfile> &active() const noexcept { return active_; }

    std::optional<Activation> activate_at(std::uint64_t segment,
                                          std::int64_t bin_number) {
        if (!pending_) return std::nullopt;
        if (bin_number < 0) throw std::invalid_argument("negative profile activation bin");
        if (active_ && segment < active_segment_) {
            throw std::invalid_argument("profile activation segment moved backwards");
        }
        if (active_ && segment == active_segment_ && bin_number <= active_bin_) {
            throw std::invalid_argument("profile activation bin did not advance");
        }
        if (next_revision_ == 0) {
            throw std::overflow_error("profile configuration revision overflow");
        }
        auto next = *pending_;
        next.detector.revision = next_revision_++;
        Activation activation{segment, bin_number, active_, next,
                              to_json(next).dump()};
        active_ = next;
        pending_.reset();
        active_segment_ = segment;
        active_bin_ = bin_number;
        return activation;
    }

private:
    std::optional<DetectionProfile> active_;
    std::optional<DetectionProfile> pending_;
    std::uint64_t next_revision_{1};
    std::uint64_t active_segment_{0};
    std::int64_t active_bin_{-1};
};

} // namespace ebc::profiles
