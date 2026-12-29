#include "acquisition/lifecycle.hpp"

#include <cstdlib>
#include <iostream>
#include <set>
#include <stdexcept>
#include <string>

using namespace ebc::acquisition;

namespace {

void require(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

struct MockBackend : Backend {
    bool fail_start_stream{false};
    bool fail_stop_stream{false};
    bool fail_start_recording{false};
    bool fail_stop_recording{false};
    int stream_starts{0};
    int stream_stops{0};
    std::set<std::string> active;

    bool start_stream() override {
        ++stream_starts;
        return !fail_start_stream;
    }
    bool stop_stream() override {
        ++stream_stops;
        return !fail_stop_stream;
    }
    bool start_recording(const std::string &path) override {
        if (fail_start_recording) {
            return false;
        }
        active.insert(path);
        return true;
    }
    bool stop_recording(const std::string &path) override {
        if (fail_stop_recording) {
            return false;
        }
        active.erase(path);
        return true;
    }
};

} // namespace

int main() {
    MockBackend backend;
    Lifecycle lifecycle(backend, true);
    require(!lifecycle.set_preview(true).ok, "preview without camera");
    require(lifecycle.connect().ok, "connect");
    require(lifecycle.start_streaming().ok, "connection starts continuous stream");
    require(lifecycle.set_preview(true).ok, "preview uses existing stream");
    require(lifecycle.set_preview(false).ok && lifecycle.stream_running(),
            "preview toggle preserves continuous stream");

    for (int cycle = 0; cycle < 100; ++cycle) {
        const auto path = "cycle-" + std::to_string(cycle) + ".raw";
        require(lifecycle.start_recording(path).ok, "recording start cycle");
        require(lifecycle.recording_count() == 1, "recording active cycle");
        require(lifecycle.stop_recording(path).ok, "recording stop cycle");
    }
    require(backend.stream_starts == 1, "one continuous stream across cycles");
    require(lifecycle.disconnect().ok, "disconnect");
    require(backend.stream_stops == 1 && lifecycle.state() == State::Disconnected,
            "stream stopped once on disconnect");

    MockBackend failed_start;
    failed_start.fail_start_stream = true;
    Lifecycle start_failure(failed_start);
    require(start_failure.connect().ok && !start_failure.start_recording("x.raw").ok &&
                start_failure.state() == State::Error,
            "failed stream start is visible");

    MockBackend failed_recording;
    failed_recording.fail_start_recording = true;
    Lifecycle recording_failure(failed_recording);
    require(recording_failure.connect().ok && !recording_failure.start_recording("x.raw").ok &&
                recording_failure.state() == State::Error,
            "failed recording start is visible");

    MockBackend shutdown_backend;
    Lifecycle shutdown(shutdown_backend);
    require(shutdown.connect().ok && shutdown.start_recording("a.raw").ok &&
                shutdown.start_recording("b.raw").ok,
            "multiple recordings for shutdown");
    require(shutdown.shutdown().ok && shutdown_backend.active.empty() &&
                shutdown.state() == State::Disconnected,
            "shutdown drains writers before stream");

    MockBackend synchronized_backend;
    Lifecycle synchronized(synchronized_backend);
    require(synchronized.connect().ok && synchronized.start_recording("paired.raw").ok &&
                synchronized.quiesce_for_shutdown().ok && !synchronized.stream_running() &&
                synchronized_backend.active.count("paired.raw") == 1 &&
                synchronized.stop_recording("paired.raw").ok && synchronized.shutdown().ok,
            "quiescing the stream retains attached writers through the last capture buffer");

    MockBackend stop_failure;
    Lifecycle failed_shutdown(stop_failure);
    require(failed_shutdown.connect().ok && failed_shutdown.start_recording("x.raw").ok,
            "prepare failed shutdown");
    stop_failure.fail_stop_recording = true;
    require(!failed_shutdown.shutdown().ok && failed_shutdown.state() == State::Error &&
                failed_shutdown.recording_count() == 1,
            "failed writer stop remains visible");

    stop_failure.fail_stop_recording = false;
    require(failed_shutdown.shutdown().ok &&
                failed_shutdown.state() == State::Disconnected,
            "failed orderly shutdown can be retried without false success");

    MockBackend unplug_backend;
    Lifecycle unplugged(unplug_backend);
    require(unplugged.connect().ok && unplugged.start_streaming().ok &&
                unplugged.set_preview(true).ok &&
                unplugged.start_recording("interrupted.raw").ok,
            "prepare active acquisition for transport loss");
    unplug_backend.fail_stop_recording = true;
    unplug_backend.fail_stop_stream = true;
    const auto unplug_result = unplugged.transport_lost();
    require(!unplug_result.ok && unplugged.state() == State::Disconnected &&
                !unplugged.stream_running() && !unplugged.preview_enabled() &&
                unplugged.recording_count() == 0,
            "unplug clears false active state while reporting cleanup failures");
    unplug_backend.fail_stop_recording = false;
    unplug_backend.fail_stop_stream = false;
    require(unplugged.connect().ok && unplugged.start_streaming().ok &&
                unplugged.disconnect().ok,
            "reconnect succeeds after transport loss cleanup");

    MockBackend failed_stop_stream_backend;
    Lifecycle failed_stop_stream(failed_stop_stream_backend, false);
    require(failed_stop_stream.connect().ok && failed_stop_stream.set_preview(true).ok,
            "prepare preview stop failure");
    failed_stop_stream_backend.fail_stop_stream = true;
    require(!failed_stop_stream.set_preview(false).ok &&
                failed_stop_stream.state() == State::Error &&
                failed_stop_stream.stream_running(),
            "failed stream stop is visible and does not claim the stream stopped");

    std::cout << "acquisition lifecycle tests passed\n";
    return EXIT_SUCCESS;
}
