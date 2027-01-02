#pragma once

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <nlohmann/json.hpp>

namespace ebc::profiles {

struct ApplicationSettings {
    int preview_window_us{100'000};
    int preview_fps{10};
    int selected_tab{0};
    int launch_recording_mode{0};
    bool triggered_hdf5{false};
    int compression{1};
    std::string raw_directory;
    std::string overload_policy{"preserve"};
    nlohmann::json detection_profile;
    std::string error;

    static std::filesystem::path path() {
        std::filesystem::path root;
        if (const auto *xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg) root = xdg;
        else if (const auto *home = std::getenv("HOME"); home && *home)
            root = std::filesystem::path(home) / ".config";
        else root = std::filesystem::current_path();
        return root / "EBCSyncCapture" / "settings.json";
    }

    static ApplicationSettings load() {
        ApplicationSettings result;
        try {
            const auto file = path();
            if (!std::filesystem::exists(file)) return result;
            std::ifstream input(file);
            const auto document = nlohmann::json::parse(input);
            if (document.at("version") != 1) throw std::runtime_error("unsupported settings version");
            result.preview_window_us = document.at("preview_window_us");
            result.preview_fps = document.at("preview_fps");
            result.selected_tab = document.at("selected_tab");
            result.launch_recording_mode = document.value("launch_recording_mode", 0);
            result.triggered_hdf5 = document.value("triggered_hdf5", result.launch_recording_mode >= 3);
            result.compression = document.value("compression", 1);
            result.raw_directory = document.at("raw_directory");
            result.overload_policy = document.at("overload_policy");
            result.detection_profile = document.value("detection_profile", nlohmann::json());
            if (result.preview_window_us < 1000 || result.preview_window_us > 1'000'000'000 ||
                result.preview_fps < 1 || result.preview_fps > 120 ||
                result.selected_tab < 0 || result.selected_tab > 5 ||
                result.launch_recording_mode < 0 || result.launch_recording_mode > 4 ||
                result.compression < -1 || result.compression > 9 ||
                (result.overload_policy != "preserve" && result.overload_policy != "realtime"))
                throw std::runtime_error("settings value outside its supported range");
        } catch (const std::exception &failure) {
            result = {};
            result.error = failure.what();
        }
        return result;
    }

    void save() const {
        const auto file = path();
        std::filesystem::create_directories(file.parent_path());
        const auto temporary = file.string() + ".tmp-" + std::to_string(::getpid());
        const nlohmann::json document{{"version", 1}, {"preview_window_us", preview_window_us},
            {"preview_fps", preview_fps}, {"selected_tab", selected_tab}, {"raw_directory", raw_directory},
            {"overload_policy", overload_policy}, {"detection_profile", detection_profile},
            {"launch_recording_mode", launch_recording_mode}, {"triggered_hdf5", triggered_hdf5},
            {"compression", compression}};
        std::ofstream output;
        output.exceptions(std::ios::failbit | std::ios::badbit);
        try {
            output.open(temporary, std::ios::out | std::ios::trunc);
            output << document.dump(2) << '\n';
            output.close();
            std::filesystem::rename(temporary, file);
        } catch (...) {
            std::error_code error_code;
            std::filesystem::remove(temporary, error_code);
            throw;
        }
    }
};

} // namespace ebc::profiles
