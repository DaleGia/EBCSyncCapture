#pragma once

#include "acquisition/event_block.hpp"
#include "bias/controller.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>

namespace ebc::bias {

inline std::int64_t monotonic_now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

struct Iteration {
    std::uint64_t segment{0};
    std::int64_t camera_us{-1};
    Mode requested_mode{Mode::Manual};
    Sample sample;
    Diagnostic decision;
    std::optional<int> actual_on;
    std::optional<int> actual_off;
    std::array<double, 3> gains{};
    std::uint64_t revision{0};
    std::int64_t last_adjustment_ns{0};
};

struct PlotPoint {
    std::int64_t time_ns;
    std::array<float, 13> values;
};

class LiveController final {
public:
    using Sink = std::function<void(const Iteration &)>;
    using RestoreSink = std::function<void(const RestoreResult &)>;
    using Connection = std::function<bool()>;

    LiveController(Hardware &hardware, std::mutex &camera_bias_mutex, Config config,
                   double overload_target, Connection connected,
                   Sink sink = {}, RestoreSink restore_sink = {})
        : hardware_(hardware), hardware_mutex_(camera_bias_mutex), config_(std::move(config)),
          controller_(hardware_, config_), overload_target_(overload_target),
          connected_(std::move(connected)), sink_(std::move(sink)),
          restore_sink_(std::move(restore_sink)), gains_{config_.kp, config_.ki, config_.kd} {
        if (controller_.automatic_eligible()) {
            original_.emplace(hardware_, config_.on_name, config_.off_name);
            const auto on = hardware_.capability(config_.on_name);
            const auto off = hardware_.capability(config_.off_name);
            const auto in_range = [&](const Capability &cap) {
                const auto value = original_->values().at(cap.name);
                return value >= cap.recommended_min && value <= cap.recommended_max;
            };
            eligible_ = in_range(*on) && in_range(*off);
        }
    }

    LiveController(const LiveController &) = delete;
    LiveController &operator=(const LiveController &) = delete;
    ~LiveController() { stop(); }

    bool eligible() const noexcept { return eligible_; }
    bool request_mode(Mode mode) noexcept {
        if (requires_calibration(mode) && !eligible_) return false;
        requested_mode_.store(mode);
        return true;
    }

    bool manual_edits_permitted() const noexcept {
        return requested_mode_.load() == Mode::Manual && applied_mode_.load() == Mode::Manual;
    }

    void request_restore() noexcept {
        requested_mode_.store(Mode::Manual);
        restore_requested_.store(true);
    }

    void pointing(bool moving) noexcept { pointing_.store(moving); }
    void overload(bool active) noexcept { overloaded_.store(active); }
    void transient() noexcept { last_transient_.store(monotonic_now_ns()); }
    void heartbeat() noexcept { heartbeat_.store(monotonic_now_ns(), std::memory_order_relaxed); }

    void observe(const acquisition::EventBlockRef &block) {
        std::uint64_t on = 0;
        for (const auto &event : block->events()) on += event.polarity;
        std::lock_guard<std::mutex> guard(count_mutex_);
        if (segment_ != block->metadata().segment) {
            on_ = off_ = 0;
            last_transient_.store(monotonic_now_ns());
        }
        segment_ = block->metadata().segment;
        camera_us_ = block->last_camera_us();
        on_ += on;
        off_ += block->events().size() - on;
    }

    bool request_gains(std::array<double, 3> gains) {
        if (std::any_of(gains.begin(), gains.end(), [](double gain) {
            return !std::isfinite(gain) || gain < 0 || gain > 100;
        })) return false;
        std::lock_guard<std::mutex> guard(status_mutex_);
        pending_gains_ = gains;
        return true;
    }

    std::vector<PlotPoint> plot(std::chrono::seconds duration, std::size_t maximum) const {
        std::lock_guard<std::mutex> guard(status_mutex_);
        std::vector<PlotPoint> result;
        if (history_.empty() || maximum == 0) return result;
        const auto cutoff = history_.back().time_ns -
            std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count();
        const auto start = std::lower_bound(history_.begin(), history_.end(), cutoff,
            [](const PlotPoint &point, auto time) { return point.time_ns < time; });
        const auto count = static_cast<std::size_t>(history_.end() - start);
        const auto stride = std::max<std::size_t>(1, (count + maximum - 1) / maximum);
        for (std::size_t index = 0; index < count; index += stride) result.push_back(start[index]);
        return result;
    }

    void start() {
        std::int64_t opened;
        {
            std::lock_guard<std::mutex> guard(count_mutex_);
            on_ = off_ = 0;
            opened = monotonic_now_ns();
        }
        worker_ = std::thread([this, opened] { loop(opened); });
    }

    void stop() noexcept {
        {
            std::lock_guard<std::mutex> guard(wait_mutex_);
            stopping_ = true;
        }
        wake_.notify_one();
        if (worker_.joinable()) worker_.join();
    }

    Iteration latest() const {
        std::lock_guard<std::mutex> guard(status_mutex_);
        return latest_;
    }

    std::string error() const {
        std::lock_guard<std::mutex> guard(status_mutex_);
        return error_;
    }

private:
    void loop(std::int64_t last) noexcept {
        try {
            while (true) {
                {
                    std::unique_lock<std::mutex> guard(wait_mutex_);
                    if (wake_.wait_for(guard, std::chrono::milliseconds(100),
                                       [this] { return stopping_; })) break;
                }
                const auto now = monotonic_now_ns();
                iterate(last, now);
                last = now;
            }
        } catch (const std::exception &error) {
            std::lock_guard<std::mutex> guard(status_mutex_);
            error_ = error.what();
            requested_mode_.store(Mode::Manual);
        }
        if (modified_ && original_) {
            try {
                std::lock_guard<std::mutex> guard(hardware_mutex_);
                restore();
            } catch (const std::exception &error) {
                std::lock_guard<std::mutex> guard(status_mutex_);
                error_ = error.what();
            }
        }
        applied_mode_.store(Mode::Manual);
    }

    void iterate(std::int64_t last, std::int64_t now) {
        Iteration iteration;
        {
            std::lock_guard<std::mutex> guard(count_mutex_);
            iteration.segment = segment_;
            iteration.camera_us = camera_us_;
            iteration.sample.on_events = std::exchange(on_, 0);
            iteration.sample.off_events = std::exchange(off_, 0);
        }
        auto &sample = iteration.sample;
        sample.monotonic_ns = now;
        sample.interval_s = (now - last) / 1e9;
        sample.connected = connected_();
        sample.pointing_motion = pointing_.load();
        const auto heartbeat_age = now - heartbeat_.load(std::memory_order_relaxed);
        sample.detection_active = now - last_transient_.load() < 1'000'000'000;
        const auto rate = (sample.on_events + sample.off_events) / sample.interval_s;
        if (background_ > 0 && rate > 3 * background_ && rate - background_ > 25'000)
            burst_until_ = now + 1'000'000'000;
        sample.astronomical_transient = now < burst_until_;
        if (!sample.astronomical_transient && !sample.pointing_motion && !sample.detection_active)
            background_ = background_ > 0 ? background_ * 0.98 + rate * 0.02 : rate;
        if (heartbeat_age > 500'000'000) sample.connected = false;
        sample.overload_target_active = config_.allow_overload_target && overloaded_.load();
        sample.overload_total_target_eps = overload_target_;
        {
            std::lock_guard<std::mutex> guard(status_mutex_);
            if (pending_gains_) {
                gains_ = *pending_gains_;
                pending_gains_.reset();
                controller_.set_gains(gains_[0], gains_[1], gains_[2]);
                ++gain_revision_;
            }
            iteration.gains = gains_;
            iteration.revision = gain_revision_;
        }
        {
            std::lock_guard<std::mutex> guard(hardware_mutex_);
            iteration.requested_mode = requested_mode_.load();
            if (restore_requested_.exchange(false)) {
                iteration.requested_mode = Mode::Manual;
                requested_mode_.store(Mode::Manual);
                controller_.set_mode(Mode::Manual);
                restore();
            }
            if (iteration.requested_mode != controller_.mode())
                controller_.set_mode(iteration.requested_mode);
            iteration.decision = controller_.update(sample);
            if (iteration.decision.write_attempted) modified_ = true;
            if (iteration.decision.write_succeeded) last_adjustment_ns_ = now;
            iteration.last_adjustment_ns = last_adjustment_ns_;
            applied_mode_.store(controller_.mode());
            auto expected = iteration.requested_mode;
            requested_mode_.compare_exchange_strong(expected, controller_.mode());
            if (sample.connected) {
                iteration.actual_on = hardware_.read(config_.on_name);
                iteration.actual_off = hardware_.read(config_.off_name);
            }
        }
        if (sink_) sink_(iteration);
        std::lock_guard<std::mutex> guard(status_mutex_);
        const auto &decision = iteration.decision;
        history_.push_back({now, {
            static_cast<float>((decision.raw_on_eps + decision.raw_off_eps) / 1e6),
            static_cast<float>((decision.robust_on_eps + decision.robust_off_eps) / 1e6),
            static_cast<float>(decision.effective_total_target_eps / 1e6),
            iteration.actual_on ? static_cast<float>(*iteration.actual_on) : NAN,
            iteration.actual_off ? static_cast<float>(*iteration.actual_off) : NAN,
            static_cast<float>(decision.p_on), static_cast<float>(decision.i_on),
            static_cast<float>(decision.d_on), static_cast<float>(decision.error_on),
            static_cast<float>(decision.error_off), static_cast<float>(decision.p_off),
            static_cast<float>(decision.i_off), static_cast<float>(decision.d_off)}});
        while (history_.size() > 18'000) history_.pop_front();
        latest_ = std::move(iteration);
    }

    void restore() {
        if (!original_) return;
        const auto result = original_->restore();
        modified_ = !result.succeeded;
        if (restore_sink_) restore_sink_(result);
        if (!result.succeeded) throw std::runtime_error("original contrast bias restoration failed");
    }

    Hardware &hardware_;
    std::mutex &hardware_mutex_;
    const Config config_;
    Controller controller_;
    const double overload_target_;
    Connection connected_;
    Sink sink_;
    RestoreSink restore_sink_;
    std::optional<OriginalBiasSnapshot> original_;
    bool eligible_{false};
    bool modified_{false};
    double background_{0};
    std::int64_t burst_until_{0};
    std::int64_t last_adjustment_ns_{0};
    std::atomic<Mode> requested_mode_{Mode::Manual};
    std::atomic<Mode> applied_mode_{Mode::Manual};
    std::atomic<bool> pointing_{false};
    std::atomic<bool> overloaded_{false};
    std::atomic<bool> restore_requested_{false};
    std::atomic<std::int64_t> last_transient_{0};
    std::atomic<std::int64_t> heartbeat_{0};
    std::mutex count_mutex_;
    std::uint64_t segment_{0};
    std::int64_t camera_us_{-1};
    std::uint64_t on_{0};
    std::uint64_t off_{0};
    mutable std::mutex status_mutex_;
    Iteration latest_;
    std::deque<PlotPoint> history_;
    std::optional<std::array<double, 3>> pending_gains_;
    std::array<double, 3> gains_;
    std::uint64_t gain_revision_{0};
    std::string error_;
    std::mutex wait_mutex_;
    std::condition_variable wake_;
    bool stopping_{false};
    std::thread worker_;
};

} // namespace ebc::bias
