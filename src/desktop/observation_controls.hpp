#pragma once

#include <array>
#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

#include <opencv2/core/mat.hpp>

#include "performance/live_snapshot.hpp"

namespace ebc::bias { class LiveController; }
namespace ebc::profiles { class LiveProfiles; }
namespace ebc::detection { struct HotPixelCalibration; }

namespace ebc::desktop {

// The preview worker publishes one owned image. The UI consumes only the latest
// image, with no queued UI events and no work on the acquisition callback.
class PreviewMailbox {
public:
    void publish(const cv::Mat &frame) {
        auto owned = frame.clone();
        std::lock_guard<std::mutex> lock(mutex_);
        latest_ = std::move(owned);
    }

    cv::Mat take() {
        std::lock_guard<std::mutex> lock(mutex_);
        return std::exchange(latest_, {});
    }

private:
    std::mutex mutex_;
    cv::Mat latest_;
};

struct BiasControl {
    std::optional<int> readback;
    std::optional<std::pair<int, int>> limits;
    bool writable{false};
};

// Owned and updated by the observation control thread, which is also the UI
// thread for desktop sessions. Background workers never access these controls.
struct ObservationControls {
    std::string camera;
    std::string timing_quality{"Waiting for timing"};
    std::array<std::string, 6> timing{};
    bool streaming{false};
    bool preview{false};
    bool raw_recording{false};
    bool raw_finalizing{false};
    std::string raw_status{"RAW idle"};
    bool hdf5_recording{false};
    bool hdf5_busy{false};
    bool triggered_hdf5{false};
    std::string hdf5_status{"HDF5 idle"};
    std::string hdf5_details;
    std::array<BiasControl, 5> biases{};
    int bias_mode{0};
    std::string bias_status;
    bool bias_restore_available{false};
    int tab{0};
    int preview_window_us{100'000};
    int preview_fps{10};
    int launch_mode{0};
    int compression{1};
    int overload_policy{0};
    std::filesystem::path directory;
    std::string settings_status;
    std::string profile_status;
    std::string hot_pixel_status;
    std::string hot_pixel_inspection;
    std::shared_ptr<const ebc::detection::HotPixelCalibration> hot_pixels;
    bool dark_running{false};
    bool hot_pixels_enabled{false};
    bool hot_restore_available{false};
    int hot_pixel_view{0};
    std::uint16_t width{0}, height{0};
    std::int64_t history_us{0};
    ebc::performance::LiveSnapshot performance;
    PreviewMailbox frames;
    std::uint64_t preview_frames_presented{0};

    ebc::profiles::LiveProfiles *profiles{nullptr};
    ebc::bias::LiveController *pid{nullptr};
    std::array<double, 3> gains{};
    std::function<void()> tick;
    std::function<bool()> close_requested;
    std::function<void()> toggle_preview, toggle_raw, toggle_hdf5, save_settings;
    std::function<void(int)> change_preview_window, change_preview_rate, change_policy, change_bias_mode;
    std::function<void(std::size_t, int)> change_bias;
    std::function<void(bool)> pointing;
    std::function<void()> restore_biases;
    std::function<void(double)> calibrate_hot_pixels;
    std::function<void()> cancel_hot_pixels, clear_hot_pixels, restore_hot_pixels;
    std::function<void(const std::filesystem::path &)> load_hot_pixels;
};

using RunControls = std::function<void(ObservationControls &, std::chrono::milliseconds)>;

void run_qt(ObservationControls &controls, std::chrono::milliseconds auto_exit);

} // namespace ebc::desktop
