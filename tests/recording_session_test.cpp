#include "recording/session.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>

#include <signal.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace ebc::recording;

namespace {

void require(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

std::string read_file(const std::filesystem::path &path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

struct TemporaryDirectory {
    std::filesystem::path path;

    TemporaryDirectory() {
        path = std::filesystem::temp_directory_path() /
               ("ebc-recording-session-test-" + std::to_string(::getpid()));
        std::error_code error;
        std::filesystem::remove_all(path, error);
        if (!std::filesystem::create_directory(path)) {
            throw std::runtime_error("cannot create test directory");
        }
    }
    ~TemporaryDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
};

} // namespace

int main() {
    TemporaryDirectory temporary;
    ObservationMetadata metadata;
    metadata.camera_serial = "SERIAL\"42";
    metadata.camera_firmware = "firmware-1";
    metadata.event_encoding = "EVT3";
    metadata.sensor_width = 1280;
    metadata.sensor_height = 720;
    metadata.software_version = "0.2.0";
    metadata.git_commit = "deadbeef";
    metadata.target = "Moon";
    metadata.telescope = "Telescope";
    metadata.filter = "IR";
    metadata.roi_width = 1280;
    metadata.roi_height = 720;
    metadata.initial_biases = {{"bias_diff_off", -3}, {"bias_diff_on", 4}};
    metadata.trigger_inputs = {{"channel_0", true}};
    metadata.timing_quality = "LOCKED";
    metadata.timing_uncertainty_ns = 42'000;
    metadata.gnss_time_valid = true;
    metadata.gnss_position_valid = true;
    metadata.latitude_deg = -31.95;
    metadata.longitude_deg = 115.86;
    constexpr std::int64_t start = 1'800'000'000'123'456'789LL;

    bool rejected_empty = false;
    try {
        ObservationSession session({}, start, metadata);
    } catch (const std::invalid_argument &) {
        rejected_empty = true;
    }
    require(rejected_empty, "cancelled/empty recording selection is rejected");

    const auto ordinary_file = temporary.path / "not-a-directory";
    std::ofstream(ordinary_file) << "x";
    bool rejected_file = false;
    try {
        ObservationSession session(ordinary_file, start, metadata);
    } catch (const std::runtime_error &) {
        rejected_file = true;
    }
    require(rejected_file, "non-directory recording root is rejected");

    const auto read_only = temporary.path / "read-only";
    require(std::filesystem::create_directory(read_only),
            "create read-only recording root");
    require(::chmod(read_only.c_str(), 0500) == 0,
            "remove recording-root write permission");
    bool rejected_read_only = false;
    try {
        ObservationSession session(read_only, start, metadata);
    } catch (const std::runtime_error &) {
        rejected_read_only = true;
    }
    require(::chmod(read_only.c_str(), 0700) == 0,
            "restore temporary recording-root permission");
    require(rejected_read_only, "read-only recording root is rejected");

    // Exercise a real kernel write failure without consuming the user's disk.
    // The child gets a tiny per-file limit and a private temporary directory;
    // SIGXFSZ is ignored so iostream observes and reports the failed write.
    const auto limited_root = temporary.path / "limited";
    require(std::filesystem::create_directory(limited_root),
            "create file-limit fault root");
    const pid_t limited_child = ::fork();
    require(limited_child >= 0, "fork file-limit fault child");
    if (limited_child == 0) {
        ::signal(SIGXFSZ, SIG_IGN);
        const rlimit limit{64, 64};
        if (::setrlimit(RLIMIT_FSIZE, &limit) != 0) {
            _exit(2);
        }
        try {
            ObservationSession session(limited_root, start, metadata);
        } catch (const std::exception &) {
            _exit(0);
        }
        _exit(3);
    }
    int limited_status = 0;
    require(::waitpid(limited_child, &limited_status, 0) == limited_child &&
                WIFEXITED(limited_status) && WEXITSTATUS(limited_status) == 0,
            "kernel write-limit failure is detected without filling disk");

    bool rejected_space = false;
    try {
        ObservationSession session(temporary.path, start, metadata,
                                   std::numeric_limits<std::uintmax_t>::max());
    } catch (const std::runtime_error &) {
        rejected_space = true;
    }
    require(rejected_space, "disk admission threshold is enforced");

    std::filesystem::path first_final;
    std::string first_name;
    {
        ObservationSession first(temporary.path, start, metadata);
        first_name = first.name();
        first_final = first.final_directory();
        require(first_name == "20270115T080000.123456789Z",
                "UTC nanosecond observation name");
        require(first.working_directory().extension() == ".partial" &&
                    std::filesystem::is_directory(first.working_directory()),
                "active observation is visibly partial");
        require(first.raw_path().parent_path() == first.working_directory() &&
                    first.hdf5_path().parent_path() == first.working_directory(),
                "all writers are bound to the active session");
        const auto pps_header = read_file(first.log_path("pps"));
        require(pps_header.find("camera_us") != std::string::npos &&
                    pps_header.find("utc_ns") != std::string::npos &&
                    pps_header.find("uncertainty_ns") != std::string::npos,
                "timing log has named fields and units");
        const auto active = read_file(first.working_directory() / "observation.json");
        require(active.find("\"state\": \"active\"") != std::string::npos &&
                    active.find("SERIAL\\\"42") != std::string::npos &&
                    active.find("\"bias_diff_on\": 4") != std::string::npos &&
                    active.find("\"channel_0\": true") != std::string::npos &&
                    active.find("\"timing_quality\": \"LOCKED\"") != std::string::npos &&
                    active.find("\"roi\": {\"x\": 0, \"y\": 0, \"width\": 1280") !=
                        std::string::npos,
                "active manifest preserves camera and timing configuration");
        const auto bias_history = read_file(first.log_path("bias_history"));
        require(bias_history.find("bias_diff_off,-3,-3,initial,session start") !=
                    std::string::npos &&
                    bias_history.find("bias_diff_on,4,4,initial,session start") !=
                        std::string::npos,
                "initial bias values are reconstructable from history");
        first.append_bias_change(123, 456, "bias_diff_on", 5, 5, "manual",
                                 "test, quoted");
        first.finalize(start + 10'000'000'000LL,
                       "automatic stop at recording free-space reserve");
    }
    require(std::filesystem::is_directory(first_final) &&
                !std::filesystem::exists(temporary.path / (first_name + ".partial")),
            "successful finalisation atomically publishes the directory");
    const auto complete = read_file(first_final / "observation.json");
    require(complete.find("\"state\": \"complete\"") != std::string::npos,
            "published observation is marked complete");
    require(complete.find("automatic stop at recording free-space reserve") !=
                std::string::npos,
            "clean automatic stop reason is preserved in the complete manifest");

    std::filesystem::path failed_path;
    {
        ObservationSession second(temporary.path, start, metadata);
        require(second.name() == first_name + "-0001",
                "rapid restart receives a collision-safe suffix");
        failed_path = second.working_directory();
        second.mark_failed("simulated disk full", start + 1);
    }
    require(std::filesystem::is_directory(failed_path) &&
                read_file(failed_path / "observation.json").find("simulated disk full") !=
                    std::string::npos,
            "failed output remains visible with its reason");

    std::filesystem::path interrupted_path;
    {
        ObservationSession interrupted(temporary.path, start, metadata);
        interrupted_path = interrupted.working_directory();
    }
    require(read_file(interrupted_path / "observation.json")
                .find("\"state\": \"interrupted\"") != std::string::npos,
            "unfinalised session is never presented as complete");

    std::filesystem::path collision_partial;
    std::filesystem::path collision_final;
    {
        ObservationSession collision(temporary.path, start + 1, metadata);
        collision_partial = collision.working_directory();
        collision_final = collision.final_directory();
        require(std::filesystem::create_directory(collision_final),
                "inject final-publication collision");
        bool rejected_collision = false;
        try {
            collision.finalize(start + 2);
        } catch (const std::runtime_error &) {
            rejected_collision = true;
        }
        require(rejected_collision &&
                    std::filesystem::is_directory(collision_partial) &&
                    std::filesystem::is_empty(collision_final),
                "final publication collision preserves both directories");
    }
    require(read_file(collision_partial / "observation.json")
                .find("\"state\": \"interrupted\"") != std::string::npos,
            "failed publication cannot leave a complete partial manifest");

    return EXIT_SUCCESS;
}
