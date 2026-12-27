#pragma once

#include <set>
#include <stdexcept>
#include <string>
#include <string_view>

namespace ebc::acquisition {

enum class State { Disconnected, Idle, Streaming, Error, ShuttingDown };

inline std::string_view to_string(State state) {
    switch (state) {
    case State::Disconnected:
        return "disconnected";
    case State::Idle:
        return "idle";
    case State::Streaming:
        return "streaming";
    case State::Error:
        return "error";
    case State::ShuttingDown:
        return "shutting_down";
    }
    return "error";
}

class Backend {
public:
    virtual ~Backend() = default;
    virtual bool start_stream() = 0;
    virtual bool stop_stream() = 0;
    virtual bool start_recording(const std::string &path) = 0;
    virtual bool stop_recording(const std::string &path) = 0;
};

struct Result {
    bool ok{false};
    std::string message;
};

class Lifecycle {
public:
    explicit Lifecycle(Backend &backend, bool keep_streaming_while_connected = true)
        : backend_(backend), keep_streaming_(keep_streaming_while_connected) {}

    Result connect() {
        if (state_ != State::Disconnected) {
            return {false, "camera is already connected"};
        }
        state_ = State::Idle;
        return {true, {}};
    }

    Result set_preview(bool enabled) {
        if (!connected()) {
            return {false, "camera is not available"};
        }
        if (enabled) {
            const auto started = ensure_streaming();
            if (!started.ok) {
                return started;
            }
            preview_enabled_ = true;
            return {true, {}};
        }

        preview_enabled_ = false;
        return stop_stream_if_unused();
    }

    Result start_recording(const std::string &path) {
        if (!connected()) {
            return {false, "camera is not available"};
        }
        if (path.empty()) {
            return {false, "recording path is empty"};
        }
        if (recordings_.count(path)) {
            return {false, "recording is already active"};
        }
        const auto started = ensure_streaming();
        if (!started.ok) {
            return started;
        }
        if (!backend_.start_recording(path)) {
            state_ = State::Error;
            return {false, "recording start failed"};
        }
        recordings_.insert(path);
        return {true, {}};
    }

    Result stop_recording(const std::string &path) {
        if (!recordings_.count(path)) {
            return {false, "recording is not active"};
        }
        if (!backend_.stop_recording(path)) {
            state_ = State::Error;
            return {false, "recording stop failed"};
        }
        recordings_.erase(path);
        return stop_stream_if_unused();
    }

    Result disconnect() { return shutdown_to(State::Disconnected); }

    Result shutdown() { return shutdown_to(State::Disconnected); }

    State state() const { return state_; }
    bool preview_enabled() const { return preview_enabled_; }
    bool stream_running() const { return stream_running_; }
    std::size_t recording_count() const { return recordings_.size(); }

private:
    bool connected() const {
        return state_ == State::Idle || state_ == State::Streaming;
    }

    Result ensure_streaming() {
        if (stream_running_) {
            state_ = State::Streaming;
            return {true, {}};
        }
        if (!backend_.start_stream()) {
            state_ = State::Error;
            return {false, "stream start failed"};
        }
        stream_running_ = true;
        state_ = State::Streaming;
        return {true, {}};
    }

    Result stop_stream_if_unused() {
        if (!stream_running_ || keep_streaming_ || preview_enabled_ || !recordings_.empty()) {
            return {true, {}};
        }
        if (!backend_.stop_stream()) {
            state_ = State::Error;
            return {false, "stream stop failed"};
        }
        stream_running_ = false;
        state_ = State::Idle;
        return {true, {}};
    }

    Result shutdown_to(State final_state) {
        if (state_ == State::Disconnected) {
            return {true, {}};
        }
        state_ = State::ShuttingDown;
        bool ok = true;
        std::string failures;
        for (auto iterator = recordings_.begin(); iterator != recordings_.end();) {
            const auto path = *iterator;
            if (backend_.stop_recording(path)) {
                iterator = recordings_.erase(iterator);
            } else {
                ok = false;
                failures += failures.empty() ? "recording stop failed" : "; recording stop failed";
                ++iterator;
            }
        }
        if (stream_running_) {
            if (backend_.stop_stream()) {
                stream_running_ = false;
            } else {
                ok = false;
                failures += failures.empty() ? "stream stop failed" : "; stream stop failed";
            }
        }
        preview_enabled_ = false;
        if (ok) {
            state_ = final_state;
        } else {
            state_ = State::Error;
        }
        return {ok, failures};
    }

    Backend &backend_;
    bool keep_streaming_{true};
    State state_{State::Disconnected};
    bool preview_enabled_{false};
    bool stream_running_{false};
    std::set<std::string> recordings_;
};

} // namespace ebc::acquisition
