#pragma once

#include "acquisition/event_block.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <unordered_map>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace ebc::detection {

enum class Polarity : int { Both = -1, Off = 0, On = 1 };

struct Profile {
    std::string id{"custom"};
    std::uint64_t revision{0};
    std::int32_t support_radius_px{2};
    std::int64_t support_lookback_us{2'000};
    std::size_t minimum_neighbours{2};
    std::int32_t cluster_radius_px{2};
    std::size_t minimum_unique_pixels{4};
    std::size_t minimum_cluster_events{6};
    std::int64_t bin_us{10'000};
    std::int64_t bin_origin_us{0};
    Polarity polarity{Polarity::On};
    std::size_t maximum_supported_events_per_bin{1'000'000};
};

inline void validate_profile(const Profile &profile) {
    const auto polarity = static_cast<int>(profile.polarity);
    if (profile.id.empty() || profile.support_radius_px < 1 ||
        profile.support_radius_px > 64 || profile.support_lookback_us < 1 ||
        profile.minimum_neighbours < 1 || profile.cluster_radius_px < 1 ||
        profile.cluster_radius_px > 64 || profile.minimum_unique_pixels < 1 ||
        profile.minimum_cluster_events < 1 || profile.bin_us < 1 ||
        profile.bin_origin_us < 0 || profile.maximum_supported_events_per_bin < 1 ||
        polarity < -1 || polarity > 1) {
        throw std::invalid_argument("invalid spatiotemporal detection profile");
    }
}

class HotPixelMask final {
public:
    HotPixelMask(std::uint16_t width, std::uint16_t height)
        : width_(width), height_(height), masked_(checked_pixels(width, height), 0) {}

    void set(std::uint16_t x, std::uint16_t y, bool masked = true) {
        set_polarities(x, y, masked ? 3 : 0);
    }

    bool contains(std::uint16_t x, std::uint16_t y) const {
        return masked_.at(index(x, y)) != 0;
    }

    void set_polarities(std::uint16_t x, std::uint16_t y, std::uint8_t bits) {
        masked_.at(index(x, y)) = bits;
    }

    bool contains(std::uint16_t x, std::uint16_t y, std::uint8_t polarity) const noexcept {
        return masked_[static_cast<std::size_t>(y) * width_ + x] & (1 << polarity);
    }

    std::uint16_t width() const noexcept { return width_; }
    std::uint16_t height() const noexcept { return height_; }

private:
    static std::size_t checked_pixels(std::uint16_t width, std::uint16_t height) {
        if (width == 0 || height == 0) {
            throw std::invalid_argument("invalid hot-pixel mask geometry");
        }
        return static_cast<std::size_t>(width) * height;
    }

    std::size_t index(std::uint16_t x, std::uint16_t y) const {
        if (x >= width_ || y >= height_) {
            throw std::out_of_range("hot-pixel coordinate outside sensor");
        }
        return static_cast<std::size_t>(y) * width_ + x;
    }

    std::uint16_t width_;
    std::uint16_t height_;
    std::vector<std::uint8_t> masked_;
};

// Latest time per pixel is sufficient because support counts distinct pixels,
// not events. The current pixel is never included in its own neighbourhood.
class TimestampSurface final {
public:
    TimestampSurface(std::uint16_t width, std::uint16_t height,
                     const Profile &profile, const HotPixelMask *hot_pixels = nullptr)
        : width_(width), height_(height), radius_(profile.support_radius_px),
          lookback_us_(profile.support_lookback_us),
          minimum_neighbours_(profile.minimum_neighbours), polarity_(profile.polarity),
          hot_pixels_(hot_pixels) {
        validate_profile(profile);
        if (width_ == 0 || height_ == 0 ||
            (hot_pixels_ && (hot_pixels_->width() != width_ ||
                             hot_pixels_->height() != height_))) {
            throw std::invalid_argument("invalid timestamp-surface geometry");
        }
        stride_ = static_cast<std::size_t>(width_) + 2 * radius_;
        const auto rows = static_cast<std::size_t>(height_) + 2 * radius_;
        timestamps_.assign(stride_ * rows, unavailable_time());
        for (int dy = -radius_; dy <= radius_; ++dy) {
            for (int dx = -radius_; dx <= radius_; ++dx) {
                if ((dx != 0 || dy != 0) && dx * dx + dy * dy <= radius_ * radius_) {
                    offsets_.push_back(static_cast<std::ptrdiff_t>(dy) *
                                           static_cast<std::ptrdiff_t>(stride_) +
                                       dx);
                }
            }
        }
        const auto sensor_neighbour_limit =
            static_cast<std::size_t>(width_) * height_ - 1;
        if (minimum_neighbours_ > std::min(offsets_.size(), sensor_neighbour_limit)) {
            throw std::invalid_argument("impossible distinct-neighbour requirement");
        }
    }

    bool accept(const acquisition::Event &event) {
        if (event.x >= width_ || event.y >= height_ || event.polarity > 1 ||
            event.camera_us < 0 || (have_time_ && event.camera_us < last_time_us_)) {
            throw std::invalid_argument("invalid event or timestamp discontinuity");
        }
        have_time_ = true;
        last_time_us_ = event.camera_us;
        if (!polarity_matches(event.polarity) ||
            (hot_pixels_ && hot_pixels_->contains(event.x, event.y, event.polarity))) {
            return false;
        }
        auto *center = timestamps_.data() +
                       (static_cast<std::size_t>(event.y) + radius_) * stride_ +
                       event.x + radius_;
        *center = event.camera_us;
        const auto cutoff = std::max<std::int64_t>(0, event.camera_us - lookback_us_);
        std::size_t neighbours = 0;
        for (const auto offset : offsets_) {
            if (center[offset] >= cutoff && ++neighbours >= minimum_neighbours_) {
                return true;
            }
        }
        return false;
    }

    void reset() {
        std::fill(timestamps_.begin(), timestamps_.end(), unavailable_time());
        have_time_ = false;
        last_time_us_ = 0;
    }

private:
    static constexpr std::int64_t unavailable_time() noexcept { return -1; }

    bool polarity_matches(std::uint8_t polarity) const noexcept {
        return polarity_ == Polarity::Both || static_cast<int>(polarity_) == polarity;
    }

    std::uint16_t width_;
    std::uint16_t height_;
    int radius_;
    std::int64_t lookback_us_;
    std::size_t minimum_neighbours_;
    Polarity polarity_;
    const HotPixelMask *hot_pixels_;
    std::size_t stride_{0};
    std::vector<std::int64_t> timestamps_;
    std::vector<std::ptrdiff_t> offsets_;
    std::int64_t last_time_us_{0};
    bool have_time_{false};
};

struct Candidate {
    std::uint64_t segment{0};
    std::int64_t bin_number{0};
    std::int64_t bin_begin_us{0};
    std::int64_t bin_end_us{0};
    std::int64_t onset_us{0};
    std::int64_t last_us{0};
    std::uint64_t first_source_index{0};
    double centroid_x{0.0};
    double centroid_y{0.0};
    std::size_t supported_events{0};
    std::size_t unique_pixels{0};
    std::size_t on_events{0};
    std::size_t off_events{0};
    double score{0.0};
    std::string profile_id;
    std::uint64_t profile_revision{0};
    bool segment_edge_truncated{false};

    bool operator==(const Candidate &other) const noexcept {
        return segment == other.segment && bin_number == other.bin_number &&
               bin_begin_us == other.bin_begin_us && bin_end_us == other.bin_end_us &&
               onset_us == other.onset_us && last_us == other.last_us &&
               first_source_index == other.first_source_index &&
               centroid_x == other.centroid_x && centroid_y == other.centroid_y &&
               supported_events == other.supported_events &&
               unique_pixels == other.unique_pixels && on_events == other.on_events &&
               off_events == other.off_events && score == other.score &&
               profile_id == other.profile_id &&
               profile_revision == other.profile_revision &&
               segment_edge_truncated == other.segment_edge_truncated;
    }
};

struct Metrics {
    std::uint64_t input_blocks{0};
    std::uint64_t input_events{0};
    std::uint64_t supported_events{0};
    std::uint64_t candidates{0};
    std::uint64_t input_gaps{0};
    std::uint64_t discarded_partial_bins{0};
};

class SpatiotemporalDetector final {
public:
    using Sink = std::function<void(const Candidate &)>;
    using BoundarySink = std::function<std::optional<Profile>(
        std::uint64_t, std::int64_t, std::uint64_t, std::int64_t)>;
    using BinSink = std::function<void(std::uint64_t, std::int64_t, std::int64_t)>;

    explicit SpatiotemporalDetector(Profile profile, Sink sink = {},
                                    std::optional<HotPixelMask> hot_pixels = std::nullopt,
                                    BoundarySink boundary_sink = {}, BinSink bin_sink = {})
        : profile_(std::move(profile)), sink_(std::move(sink)),
          hot_pixels_(hot_pixels ? std::make_shared<HotPixelMask>(std::move(*hot_pixels)) : nullptr),
          boundary_sink_(std::move(boundary_sink)),
          bin_sink_(std::move(bin_sink)) {
        validate_profile(profile_);
    }

    SpatiotemporalDetector(const SpatiotemporalDetector &) = delete;
    SpatiotemporalDetector &operator=(const SpatiotemporalDetector &) = delete;
    SpatiotemporalDetector(SpatiotemporalDetector &&) = delete;
    SpatiotemporalDetector &operator=(SpatiotemporalDetector &&) = delete;

    // Called before the first block or by the worker's boundary callback.
    void set_hot_pixels(std::shared_ptr<const HotPixelMask> mask) {
        hot_pixels_ = std::move(mask);
    }

    void consume(const acquisition::EventBlockRef &block) {
        skipping_ = false;
        observe_block(block);
        const auto &metadata = block->metadata();

        for (std::size_t index = 0; index < block->events().size(); ++index) {
            const auto &event = block->events()[index];
            if (event.camera_us < profile_.bin_origin_us) continue;
            const bool in_current_bin = have_bin_ && event.camera_us >= active_bin_begin_us_ &&
                                        event.camera_us < active_bin_end_us_;
            auto bin = in_current_bin ? bin_number_ : bin_for(event.camera_us);
            if (rejected_bin_ && rejected_bin_->first == segment_) {
                if (bin <= rejected_bin_->second) continue;
                rejected_bin_.reset();
            } else if (rejected_bin_) {
                rejected_bin_.reset();
            }
            if (!have_bin_ || bin != bin_number_) {
                if (have_bin_ && bin < bin_number_) {
                    throw std::invalid_argument("detection bin moved backwards");
                }
                const auto boundary = have_bin_ ? active_bin_end_us_ : bin_begin(bin);
                finalize_bin(false);
                if (boundary_sink_) {
                    auto next = boundary_sink_(segment_, boundary, metadata.first_event_index + index,
                                               event.camera_us);
                    if (next) {
                        TimestampSurface replacement(width_, height_, *next, hot_pixels_.get());
                        profile_ = std::move(*next);
                        surface_ = std::move(replacement);
                        surface_mask_ = hot_pixels_;
                        activation_boundary_us_ = boundary;
                        bin = bin_for(event.camera_us);
                    }
                }
                bin_number_ = bin;
                active_bin_begin_us_ = bin_begin(bin);
                active_bin_end_us_ = active_bin_begin_us_ + profile_.bin_us;
                have_bin_ = true;
            }
            if (surface_->accept(event)) {
                if (supported_.size() >= profile_.maximum_supported_events_per_bin) {
                    // The callback remainder will not be consumed. Keep the
                    // failed bin suppressed and discard its incomplete support.
                    const auto last_bin = (block->last_camera_us() - profile_.bin_origin_us) /
                                          profile_.bin_us;
                    rejected_bin_ = std::make_pair(segment_, last_bin);
                    discard_partial_bin();
                    surface_->reset();
                    throw std::overflow_error("supported-event detection budget exceeded");
                }
                supported_.push_back({event, metadata.first_event_index + index});
                ++metrics_.supported_events;
            }
        }
    }

    // Invalidate any touched bin, including a partial prefix accumulated
    // before the skip. The next normal block may start at the same camera
    // timestamp, so retain the rejected bin across callback boundaries.
    std::optional<std::pair<std::int64_t, std::int64_t>>
    skip(const acquisition::EventBlockRef &block) {
        observe_block(block);
        if (block->last_camera_us() < profile_.bin_origin_us) return std::nullopt;
        auto first = bin_for(std::max(block->first_camera_us(), profile_.bin_origin_us));
        const auto last = bin_for(block->last_camera_us());
        if (have_bin_ && bin_number_ < first) finalize_bin(false);
        discard_partial_bin();
        if (!skipping_) surface_->reset();
        skipping_ = true;
        if (rejected_bin_ && rejected_bin_->first == segment_)
            first = std::max(first, rejected_bin_->second + 1);
        rejected_bin_ = std::make_pair(segment_, last);
        if (first > last) return std::nullopt;
        return std::make_pair(bin_begin(first), bin_begin(last) + profile_.bin_us);
    }

    void flush() { finalize_bin(true); }

    const Metrics &metrics() const noexcept { return metrics_; }
    const Profile &profile() const noexcept { return profile_; }

private:
    void observe_block(const acquisition::EventBlockRef &block) {
        if (!block) {
            throw std::invalid_argument("null detection block");
        }
        const auto &metadata = block->metadata();
        ensure_geometry(metadata.sensor_width, metadata.sensor_height);
        if (have_block_) {
            if (metadata.segment < segment_) {
                throw std::invalid_argument("detection timing segment moved backwards");
            }
            if (metadata.segment == segment_ &&
                (metadata.sequence != expected_sequence_ ||
                 metadata.first_event_index != expected_source_index_)) {
                ++metrics_.input_gaps;
                discard_partial_bin();
                surface_->reset();
            } else if (metadata.segment != segment_) {
                finalize_bin(true);
                surface_->reset();
                if (metadata.first_event_index != expected_source_index_) {
                    ++metrics_.input_gaps;
                }
            }
        }
        if (!have_block_ || metadata.segment != segment_) {
            segment_ = metadata.segment;
            activation_boundary_us_ = 0;
        }
        have_block_ = true;
        if (metadata.sequence == std::numeric_limits<std::uint64_t>::max()) {
            throw std::overflow_error("detection block sequence overflow");
        }
        expected_sequence_ = metadata.sequence + 1;
        expected_source_index_ = block->end_event_index();
        ++metrics_.input_blocks;
        metrics_.input_events += block->events().size();

    }

    std::int64_t bin_begin(std::int64_t bin) const {
        return profile_.bin_origin_us + bin * profile_.bin_us;
    }

    std::int64_t bin_for(std::int64_t camera_us) const {
        if (camera_us < profile_.bin_origin_us)
            throw std::invalid_argument("profile origin follows the first active event");
        const auto bin = (camera_us - profile_.bin_origin_us) / profile_.bin_us;
        if (bin >= (std::numeric_limits<std::int64_t>::max() - profile_.bin_origin_us) / profile_.bin_us)
            throw std::overflow_error("exclusive detection bin endpoint is unrepresentable");
        return bin;
    }
    struct Supported {
        acquisition::Event event;
        std::uint64_t source_index;
    };

    struct PixelStats {
        std::size_t count{0};
        std::size_t on{0};
        std::size_t off{0};
        std::int64_t first_us{std::numeric_limits<std::int64_t>::max()};
        std::int64_t last_us{0};
        std::uint64_t first_source{std::numeric_limits<std::uint64_t>::max()};
        bool visited{false};
    };

    void ensure_geometry(std::uint16_t width, std::uint16_t height) {
        if (!surface_) {
            if (hot_pixels_ &&
                (hot_pixels_->width() != width || hot_pixels_->height() != height)) {
                throw std::invalid_argument("hot-pixel mask and block geometry differ");
            }
            if (profile_.minimum_unique_pixels >
                static_cast<std::size_t>(width) * height) {
                throw std::invalid_argument("impossible cluster unique-pixel requirement");
            }
            surface_.emplace(width, height, profile_,
                             hot_pixels_.get());
            surface_mask_ = hot_pixels_;
            width_ = width;
            height_ = height;
            const auto pixels = static_cast<std::size_t>(width) * height;
            // Ordinary sensors can use direct lookup with a fixed 8 MiB
            // ceiling. Larger geometries keep sparse lookup.
            if (pixels <= 2 * 1024 * 1024) point_slots_.resize(pixels);
        } else if (width != width_ || height != height_) {
            throw std::invalid_argument("sensor geometry changed during detection");
        }
    }

    void discard_partial_bin() {
        if (have_bin_) {
            ++metrics_.discarded_partial_bins;
        }
        supported_.clear();
        have_bin_ = false;
    }

    std::uint32_t point_slot(std::size_t pixel) const {
        if (!point_slots_.empty()) return point_slots_[pixel];
        const auto found = sparse_slots_.find(pixel);
        return found == sparse_slots_.end() ? 0 : found->second;
    }

    void finalize_bin(bool segment_edge_truncated) {
        if (!have_bin_) {
            return;
        }
        if (point_slots_.empty()) {
            sparse_slots_.clear();
        } else {
            for (const auto pixel : ordered_pixels_) point_slots_[pixel] = 0;
        }
        points_.clear();
        ordered_pixels_.clear();
        pending_pixels_.clear();
        for (const auto &supported : supported_) {
            const auto key = static_cast<std::size_t>(supported.event.y) * width_ +
                             supported.event.x;
            auto slot = point_slot(key);
            if (slot == 0) {
                ordered_pixels_.push_back(key);
                points_.emplace_back();
                // Sensor dimensions are uint16_t, so every nonzero slot
                // fits in uint32_t even for the sparse representation.
                slot = static_cast<std::uint32_t>(points_.size());
                if (point_slots_.empty()) sparse_slots_.emplace(key, slot);
                else point_slots_[key] = slot;
            }
            auto &point = points_[slot - 1];
            ++point.count;
            supported.event.polarity ? ++point.on : ++point.off;
            point.first_us = std::min(point.first_us, supported.event.camera_us);
            point.last_us = std::max(point.last_us, supported.event.camera_us);
            point.first_source = std::min(point.first_source, supported.source_index);
        }

        // The first pixel of each component still determines emission order.
        // Neighbour traversal follows the original dy/dx order.
        std::sort(ordered_pixels_.begin(), ordered_pixels_.end());
        if (offset_radius_ != profile_.cluster_radius_px) {
            offset_radius_ = profile_.cluster_radius_px;
            cluster_offsets_.clear();
            for (int dy = -offset_radius_; dy <= offset_radius_; ++dy) {
                for (int dx = -offset_radius_; dx <= offset_radius_; ++dx) {
                    if ((dx != 0 || dy != 0) && dx * dx + dy * dy <= offset_radius_ * offset_radius_)
                        cluster_offsets_.emplace_back(dx, dy);
                }
            }
        }
        for (const auto first_key : ordered_pixels_) {
            auto &first = points_[point_slot(first_key) - 1];
            if (first.visited) continue;
            pending_pixels_.push_back(first_key);
            first.visited = true;
            std::size_t count = 0;
            std::size_t unique = 0;
            std::size_t on = 0;
            std::size_t off = 0;
            long double weighted_x = 0.0;
            long double weighted_y = 0.0;
            auto onset = std::numeric_limits<std::int64_t>::max();
            std::int64_t last = 0;
            auto first_source = std::numeric_limits<std::uint64_t>::max();
            while (!pending_pixels_.empty()) {
                const auto key = pending_pixels_.back();
                pending_pixels_.pop_back();
                const auto &point = points_[point_slot(key) - 1];
                const auto x = static_cast<int>(key % width_);
                const auto y = static_cast<int>(key / width_);
                count += point.count;
                ++unique;
                on += point.on;
                off += point.off;
                weighted_x += static_cast<long double>(x) * point.count;
                weighted_y += static_cast<long double>(y) * point.count;
                onset = std::min(onset, point.first_us);
                last = std::max(last, point.last_us);
                first_source = std::min(first_source, point.first_source);
                for (const auto &[dx, dy] : cluster_offsets_) {
                    const auto nx = x + dx;
                    const auto ny = y + dy;
                    if (nx < 0 || ny < 0 || nx >= width_ || ny >= height_) continue;
                    const auto neighbour = static_cast<std::size_t>(ny) * width_ + nx;
                    const auto slot = point_slot(neighbour);
                    if (slot != 0 && !points_[slot - 1].visited) {
                        points_[slot - 1].visited = true;
                        pending_pixels_.push_back(neighbour);
                    }
                }
            }
            if (count >= profile_.minimum_cluster_events &&
                unique >= profile_.minimum_unique_pixels) {
                Candidate candidate;
                candidate.segment = segment_;
                candidate.bin_number = bin_number_;
                candidate.bin_begin_us = std::max(activation_boundary_us_, bin_begin(bin_number_));
                candidate.bin_end_us = bin_begin(bin_number_) + profile_.bin_us;
                candidate.onset_us = onset;
                candidate.last_us = last;
                candidate.first_source_index = first_source;
                candidate.centroid_x = static_cast<double>(weighted_x / count);
                candidate.centroid_y = static_cast<double>(weighted_y / count);
                candidate.supported_events = count;
                candidate.unique_pixels = unique;
                candidate.on_events = on;
                candidate.off_events = off;
                candidate.score = static_cast<double>(count);
                candidate.profile_id = profile_.id;
                candidate.profile_revision = profile_.revision;
                candidate.segment_edge_truncated = segment_edge_truncated;
                ++metrics_.candidates;
                if (sink_) {
                    sink_(candidate);
                }
            }
        }
        supported_.clear();
        have_bin_ = false;
        if (bin_sink_) bin_sink_(segment_, bin_number_, bin_begin(bin_number_) + profile_.bin_us);
    }

    Profile profile_;
    Sink sink_;
    std::shared_ptr<const HotPixelMask> hot_pixels_;
    std::shared_ptr<const HotPixelMask> surface_mask_;
    BoundarySink boundary_sink_;
    BinSink bin_sink_;
    std::int64_t activation_boundary_us_{0};
    std::optional<TimestampSurface> surface_;
    bool skipping_{false};
    std::optional<std::pair<std::uint64_t, std::int64_t>> rejected_bin_;
    std::vector<Supported> supported_;
    std::vector<PixelStats> points_;
    std::vector<std::uint32_t> point_slots_;
    std::unordered_map<std::size_t, std::uint32_t> sparse_slots_;
    std::vector<std::size_t> ordered_pixels_;
    std::vector<std::size_t> pending_pixels_;
    std::vector<std::pair<int, int>> cluster_offsets_;
    int offset_radius_{0};
    Metrics metrics_;
    std::uint16_t width_{0};
    std::uint16_t height_{0};
    std::uint64_t segment_{0};
    std::uint64_t expected_sequence_{0};
    std::uint64_t expected_source_index_{0};
    std::int64_t bin_number_{0};
    std::int64_t active_bin_begin_us_{0};
    std::int64_t active_bin_end_us_{0};
    bool have_block_{false};
    bool have_bin_{false};
};

} // namespace ebc::detection
