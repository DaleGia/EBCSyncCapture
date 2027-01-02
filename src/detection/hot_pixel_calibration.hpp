#pragma once

#include "acquisition/event_block.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <map>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace ebc::detection {

struct HotPixelCalibration {
    static constexpr std::size_t max_pixels = 2 * 1024 * 1024;
    // Existing HDF5 profile revisions use compact string attributes. Keep a
    // sparse mask below their size limit even at worst-case count widths.
    static constexpr std::size_t max_masked = 1024;
    struct Pixel {
        std::uint16_t x, y;
        std::uint8_t polarities; // bit 0 OFF, bit 1 ON
        std::array<std::uint32_t, 2> minimum_counts;
    };

    std::string serial;
    std::uint16_t width{}, height{};
    std::map<std::string, int> biases;
    std::int64_t created_utc_ns{};
    std::int64_t window_us{10'000'000};
    double minimum_rate{50};
    std::vector<Pixel> pixels;
    // A transient display image, log-scaled across the capture windows.
    std::vector<std::uint8_t> heatmap;
};

inline nlohmann::json hot_pixel_json(const HotPixelCalibration &mask) {
    auto pixels = nlohmann::json::array();
    for (const auto &p : mask.pixels)
        pixels.push_back({p.x, p.y, p.polarities, p.minimum_counts[0], p.minimum_counts[1]});
    return {{"schema", "EBC-hot-pixels-1"}, {"serial", mask.serial}, {"width", mask.width},
            {"height", mask.height}, {"biases", mask.biases}, {"created_utc_ns", mask.created_utc_ns},
            {"window_us", mask.window_us}, {"windows", 3}, {"minimum_rate_eps", mask.minimum_rate},
            {"pixels", std::move(pixels)}};
}

inline std::shared_ptr<const HotPixelCalibration> read_hot_pixels(const nlohmann::json &json) {
    const auto width = json.at("width").get<int>();
    const auto height = json.at("height").get<int>();
    const auto &rows = json.at("pixels");
    if (json.at("schema") != "EBC-hot-pixels-1" || json.at("windows") != 3 ||
        width < 1 || height < 1 || width > 65535 || height > 65535 ||
        static_cast<std::size_t>(width) * height > HotPixelCalibration::max_pixels ||
        !rows.is_array() || rows.size() > HotPixelCalibration::max_masked)
        throw std::invalid_argument("invalid hot-pixel mask schema, size or geometry");
    auto mask = std::make_shared<HotPixelCalibration>();
    mask->width = static_cast<std::uint16_t>(width);
    mask->height = static_cast<std::uint16_t>(height);
    mask->serial = json.at("serial").get<std::string>();
    mask->biases = json.at("biases").get<std::map<std::string, int>>();
    mask->created_utc_ns = json.at("created_utc_ns").get<std::int64_t>();
    mask->window_us = json.at("window_us").get<std::int64_t>();
    mask->minimum_rate = json.at("minimum_rate_eps").get<double>();
    if (mask->serial.empty() || mask->serial.size() > 256 || mask->biases.size() > 32 ||
        std::any_of(mask->biases.begin(), mask->biases.end(), [](const auto &item) { return item.first.size() > 64; }) ||
        mask->created_utc_ns < 0 || mask->window_us < 1 ||
        mask->window_us > 60'000'000 || !std::isfinite(mask->minimum_rate) ||
        mask->minimum_rate < 1 || mask->minimum_rate > 100'000)
        throw std::invalid_argument("invalid hot-pixel calibration metadata");
    std::int64_t last = -1;
    for (const auto &row : rows) {
        if (!row.is_array() || row.size() != 5 ||
            !std::all_of(row.begin(), row.end(), [](const auto &v) { return v.is_number_integer(); }))
            throw std::invalid_argument("invalid hot-pixel row");
        const auto x = row[0].get<std::int64_t>(), y = row[1].get<std::int64_t>();
        const auto bits = row[2].get<int>();
        const auto off = row[3].get<std::int64_t>(), on = row[4].get<std::int64_t>();
        if (x < 0 || x >= width || y < 0 || y >= height || bits < 1 || bits > 3 ||
            off < 0 || on < 0 || off > UINT32_MAX || on > UINT32_MAX)
            throw std::invalid_argument("invalid hot-pixel coordinate");
        const auto index = y * width + x;
        if (index <= last) throw std::invalid_argument("duplicate or unsorted hot-pixel coordinate");
        last = index;
        mask->pixels.push_back({static_cast<std::uint16_t>(x), static_cast<std::uint16_t>(y),
            static_cast<std::uint8_t>(bits), {static_cast<std::uint32_t>(off), static_cast<std::uint32_t>(on)}});
    }
    return mask;
}

class DarkPixelSurvey {
public:
    explicit DarkPixelSurvey(HotPixelCalibration configuration) : result_(std::move(configuration)) {
        const auto pixels = static_cast<std::size_t>(result_.width) * result_.height;
        if (pixels == 0 || pixels > HotPixelCalibration::max_pixels || result_.window_us < 1 ||
            result_.window_us > 60'000'000 || !std::isfinite(result_.minimum_rate) ||
            result_.minimum_rate < 1 || result_.minimum_rate > 100'000)
            throw std::invalid_argument("unsupported dark capture geometry or settings");
        counts_.resize(pixels);
        minimum_.resize(pixels);
        survivors_.assign(pixels, 3);
        result_.heatmap.resize(pixels);
    }

    // Feed accepted, unfiltered blocks from the science worker, never the SDK callback.
    bool consume(const acquisition::EventBlock &block) {
        const auto &m = block.metadata();
        if (m.sensor_width != result_.width || m.sensor_height != result_.height ||
            (started_ && (m.segment != segment_ || m.sequence != next_sequence_ ||
                          m.first_event_index != next_source_ || block.first_camera_us() < last_us_)))
            throw std::runtime_error("Dark capture interrupted by a timing reset or event gap");
        if (!started_) {
            origin_ = block.first_camera_us();
            if (origin_ > std::numeric_limits<std::int64_t>::max() - 3 * result_.window_us)
                throw std::runtime_error("Dark capture timestamp outside supported range");
            segment_ = m.segment;
            started_ = true;
        }
        for (const auto &event : block.events()) {
            const auto bin = (event.camera_us - origin_) / result_.window_us;
            while (window_ < bin) {
                complete_window();
                if (++window_ == 3) return true;
            }
            const auto within_window = event.camera_us - origin_ - window_ * result_.window_us;
            const auto slice = within_window * slice_counts_.size() / result_.window_us;
            ++slice_counts_[slice];
            auto &count = counts_[static_cast<std::size_t>(event.y) * result_.width + event.x][event.polarity];
            if (count != UINT32_MAX) ++count;
        }
        last_us_ = block.last_camera_us();
        next_sequence_ = m.sequence + 1;
        next_source_ = block.end_event_index();
        return false;
    }

    int windows() const { return window_; }
    HotPixelCalibration take() && {
        if (window_ != 3) throw std::logic_error("Dark capture is incomplete");
        for (std::size_t index = 0; index < survivors_.size(); ++index) {
            if (!survivors_[index]) continue;
            if (result_.pixels.size() == HotPixelCalibration::max_masked)
                throw std::runtime_error("Dark capture found more than 1024 hot pixels; check that the lens is fully covered");
            result_.pixels.push_back({static_cast<std::uint16_t>(index % result_.width),
                static_cast<std::uint16_t>(index / result_.width), survivors_[index], minimum_[index]});
        }
        return std::move(result_);
    }

private:
    void complete_window() {
        // Histograms find the upper background quantile with bounded work even in
        // the zero-heavy case. Cap the median search at the quality gate.
        constexpr std::size_t buckets = 256;
        std::array<std::array<std::size_t, buckets>, 2> hist{};
        const auto activity_floor = std::max(3.0, result_.minimum_rate * result_.window_us * 0.01 / 1e6);
        const auto strong_floor = result_.minimum_rate * result_.window_us / 1e6;
        std::size_t active = 0, strongly_active = 0;
        for (const auto &count : counts_) {
            const auto total = static_cast<double>(count[0]) + count[1];
            active += total >= activity_floor;
            strongly_active += total >= strong_floor;
            for (int p = 0; p < 2; ++p) ++hist[p][std::min<std::size_t>(count[p], buckets - 1)];
        }
        auto ordered_slices = slice_counts_;
        std::sort(ordered_slices.begin(), ordered_slices.end());
        const auto typical_slice = ordered_slices[ordered_slices.size() / 2];
        // A covered sensor can produce broad, steady background. Reject a
        // widespread burst or activity large enough to crowd the mask limit.
        if (strongly_active > counts_.size() / 4 ||
            (active > counts_.size() / 4 && ordered_slices.back() > 3.0 * typical_slice))
            throw std::runtime_error("Widespread events in dark capture; cover the lens fully and retry");
        std::array<double, 2> threshold{};
        for (int p = 0; p < 2; ++p) {
            std::size_t background = 0, seen = hist[p][0];
            while (seen < counts_.size() * 9 / 10 && background + 1 < buckets)
                seen += hist[p][++background];
            threshold[p] = std::max(result_.minimum_rate * result_.window_us / 1e6,
                                    background + 8.0 * std::sqrt(background + 1.0));
        }
        std::array<std::uint8_t, 4096> colors{};
        for (std::size_t i = 0; i < colors.size(); ++i)
            colors[i] = static_cast<std::uint8_t>(std::min(255.0, 24.0 * std::log1p(i * 1e6 / result_.window_us)));
        for (std::size_t i = 0; i < counts_.size(); ++i) {
            const auto total = static_cast<std::uint64_t>(counts_[i][0]) + counts_[i][1];
            result_.heatmap[i] = std::max(result_.heatmap[i],
                colors[std::min<std::uint64_t>(total, colors.size() - 1)]);
            for (int p = 0; p < 2; ++p) {
                if (counts_[i][p] < threshold[p]) survivors_[i] &= ~(1 << p);
                if (window_ == 0 || counts_[i][p] < minimum_[i][p]) minimum_[i][p] = counts_[i][p];
            }
            counts_[i] = {};
        }
        slice_counts_.fill(0);
    }

    HotPixelCalibration result_;
    std::vector<std::array<std::uint32_t, 2>> counts_, minimum_;
    std::vector<std::uint8_t> survivors_;
    std::array<std::uint64_t, 5> slice_counts_{};
    bool started_{false};
    int window_{0};
    std::int64_t origin_{0}, last_us_{0};
    std::uint64_t segment_{0}, next_sequence_{0}, next_source_{0};
};

} // namespace ebc::detection
