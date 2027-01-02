#include "recording/session.hpp"
#include "recording/session_audit.hpp"

#include <cstdlib>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <thread>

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
    metadata.detection_configuration_json = "{\"enabled\":false}";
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

    // Fail an already-running audit writer, rather than session allocation.
    // The failure must be observable before close so the UI can stop RAW.
    const pid_t audit_child = ::fork();
    require(audit_child >= 0, "fork asynchronous audit write-limit child");
    if (audit_child == 0) {
        ::signal(SIGXFSZ, SIG_IGN);
        try {
            ObservationSession session(limited_root, start + 1, metadata);
            ObservationAuditWriter audit(session);
            const rlimit limit{64, 64};
            if (::setrlimit(RLIMIT_FSIZE, &limit) != 0) _exit(2);
            if (!audit.try_gnss({1, std::nullopt, std::nullopt, 0,
                                std::nullopt, std::nullopt, std::nullopt,
                                false, false})) _exit(3);
            const auto deadline = std::chrono::steady_clock::now() +
                                  std::chrono::seconds(2);
            while (!audit.metrics().failed &&
                   std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            const bool visible = audit.metrics().failed && !audit.error().empty();
            const bool closed = audit.close();
            _exit(visible && !closed ? 0 : 4);
        } catch (...) {
            _exit(5);
        }
    }
    int audit_status = 0;
    require(::waitpid(audit_child, &audit_status, 0) == audit_child &&
                WIFEXITED(audit_status) && WEXITSTATUS(audit_status) == 0,
            "running audit exposes kernel write failure before close");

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

    std::filesystem::path audited_final;
    {
        ObservationSession audited(temporary.path, start + 100, metadata);
        audited_final = audited.final_directory();
        ObservationAuditWriter audit(audited, 64, 100'000'000);
        const auto make_block = [](std::uint64_t segment,
                                   std::uint64_t sequence,
                                   std::uint64_t first_index,
                                   std::int64_t receipt_monotonic_ns,
                                   std::int64_t receipt_utc_ns,
                                   std::vector<ebc::acquisition::Event> events) {
            const auto first = events.front().camera_us;
            const auto last = events.back().camera_us;
            return std::make_shared<const ebc::acquisition::EventBlock>(
                ebc::acquisition::BlockMetadata{
                    segment, sequence, first_index, first, last,
                    receipt_monotonic_ns, 1280, 720, receipt_utc_ns},
                std::move(events));
        };
        require(audit.try_block(make_block(
                    4, 9, 100, 1'000'000'000, 1'800'000'000'000'000'000LL,
                    {{50'000, 1, 2, 1}, {50'010, 2, 3, 0}})),
                "first mid-stream RAW audit block is accepted");
        require(audit.try_block(make_block(
                    4, 10, 102, 1'150'000'000, 1'800'000'000'150'000'000LL,
                    {{60'000, 3, 4, 1}})),
                "continued RAW audit block is accepted");
        require(audit.try_block(make_block(
                    4, 11, 103, 1'160'000'000, 1'800'000'000'162'000'000LL,
                    {{61'000, 3, 4, 0}})),
                "sub-interval final block is retained at reset");
        require(audit.try_profile_revision({4, 60'000, 102, 2, "{\"configuration_revision\":2}"}),
                "RAW audit accepts a resolved profile revision with its source boundary");
        require(audit.try_gnss({1'160'000'000, std::nullopt, std::nullopt,
                                1, std::nullopt, std::nullopt, std::nullopt,
                                false, false}),
                "no-fix GNSS state is retained");
        require(audit.try_pps({4, 1'000'000, 1'170'000'000, std::nullopt,
                               std::nullopt, 1'000'003, 3, "ACQUIRING",
                               "accepted_unassociated"}),
                "unassociated PPS edge is retained");
        require(audit.try_block(make_block(
                    5, 0, 104, 1'200'000'000, 1'800'000'000'200'000'000LL,
                    {{7, 4, 5, 1}})),
                "camera timestamp reset begins a new audited segment");
        require(audit.try_block(make_block(
                    5, 1, 105, 1'210'000'000, 1'800'000'000'210'000'000LL,
                    {{17, 4, 5, 0}})),
                "sub-interval final block is retained at close");
        require(audit.close(), "audit queue drains without an integrity failure");
        const auto digest = audit.digest_after_close();
        require(digest.count == 6 && digest.first_source == 100 &&
                    digest.first_camera == 50'000 && digest.last_camera == 17,
                "audit fingerprint covers original sequence and source bounds");
        const auto metrics = audit.metrics();
        require(metrics.accepted_commands == 8 && metrics.rejected_commands == 0 &&
                    metrics.closed && !metrics.failed,
                "audit queue publishes explicit integrity metrics");
        audited.finalize(start + 1'000);
    }
    const auto segments = read_file(audited_final / "timing_segments.csv");
    require(read_file(audited_final / "detection_configuration.json") ==
                "{\"enabled\":false}\n", "complete detection snapshot is retained");
    require(read_file(audited_final / "detection_revision_2.json") ==
                "{\"configuration_revision\":2}\n" &&
                read_file(audited_final / "detection_configuration.csv").find(
                    "4,60000,102,2,detection_revision_2.json") != std::string::npos,
            "RAW audit persists the revision document and precise activation boundary");
    require(read_file(audited_final / "diagnostics.csv").find("pending_raw_replay") !=
                std::string::npos, "diagnostics explicitly await RAW verification");
    require(segments.find("4,50000,0,100,104") != std::string::npos &&
                segments.find("5,7,51000,104,106") != std::string::npos,
            "timing segments preserve observation-relative time and source bounds");
    const auto receipts = read_file(audited_final / "block_receipts.bin");
    const std::string receipt_header = "EBC-RAW-RECEIPTS-1\n";
    require(receipts.compare(0, receipt_header.size(), receipt_header) == 0 &&
                receipts.size() == receipt_header.size() + 5 * 56 &&
                receipts[receipt_header.size() + 2 * 56 + 48] == 1,
            "each original callback receipt is recorded, including the host step");
    const auto system_clock = read_file(audited_final / "system_clock.csv");
    require(system_clock.find("4,101,50010,1000000000,1800000000000000000,0") !=
                    std::string::npos &&
                system_clock.find("4,102,60000,1150000000,1800000000150000000,0") !=
                    std::string::npos,
            "sparse paired monotonic/system clock anchors are durable");
    require(system_clock.find("4,103,61000,1160000000,1800000000162000000,1") !=
                std::string::npos &&
            system_clock.find("5,105,17,1210000000,1800000000210000000,0") !=
                std::string::npos,
            "final anchors survive reset/close and retain host-step flags");
    require(std::count(system_clock.begin(), system_clock.end(), '\n') == 6,
            "five distinct anchors plus header; no duplicate final anchor");
    require(read_file(audited_final / "gnss.csv").find(
                "1160000000,,,1,,,,0,0") != std::string::npos,
            "invalid GNSS state is explicit rather than fabricated");
    require(read_file(audited_final / "pps.csv").find(
                "4,1000000,1170000000,,,1000003,3,ACQUIRING,accepted_unassociated") !=
                std::string::npos,
            "PPS interval stability is logged without claiming UTC association");

    {
        ObservationSession failed_audit(temporary.path, start + 200, metadata);
        ObservationAuditWriter audit(failed_audit, 8);
        failed_audit.mark_failed("injected session failure", start + 201);
        require(audit.try_gnss({1, std::nullopt, std::nullopt, 0,
                                std::nullopt, std::nullopt, std::nullopt,
                                false, false}),
                "audit command is accepted before the worker observes a write failure");
        require(!audit.close() && audit.metrics().failed && !audit.error().empty(),
                "asynchronous audit write failure prevents clean close");
    }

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
