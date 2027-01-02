#include "recording/session_audit.hpp"

#include <array>
#include <chrono>
#include <fstream>
#include <iostream>
#include <iterator>
#include <thread>
#include <linux/magic.h>
#include <sys/vfs.h>

namespace {
void require(bool condition, const char *message) {
    if (!condition) throw std::runtime_error(message);
}

std::string read_file(const std::filesystem::path &path) {
    std::ifstream input(path);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}
}

int main(int argc, char **argv) {
    try {
        require(argc == 2, "expected disposable tmpfs directory");
        const std::filesystem::path root(argv[1]);
        struct statfs info{};
        require(::statfs(root.c_str(), &info) == 0 &&
                    info.f_type == TMPFS_MAGIC &&
                    static_cast<std::uint64_t>(info.f_blocks) * info.f_bsize <= 8 * 1024 * 1024 &&
                    std::filesystem::is_empty(root),
                "refusing to fill anything except an empty tmpfs of at most 8 MiB");

        constexpr std::int64_t start = 1'800'000'000'000'000'000LL;
        ebc::recording::ObservationSession session(root, start, {});
        const auto partial = session.working_directory();
        const auto final = session.final_directory();
        const std::string sentinel = "existing payload must survive disk failure";
        { std::ofstream payload(session.raw_path()); payload << sentinel; }
        ebc::recording::ObservationAuditWriter audit(session);

        const auto filler = root / "disposable-filler";
        const int fd = ::open(filler.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
        require(fd >= 0, "create bounded filler");
        std::array<char, 4096> zeros{};
        std::size_t written = 0;
        int failure = 0;
        while (written < 8 * 1024 * 1024) {
            const auto count = ::write(fd, zeros.data(), zeros.size());
            if (count < 0) { failure = errno; break; }
            if (count == 0) break;
            written += static_cast<std::size_t>(count);
        }
        ::close(fd);
        require(failure == ENOSPC, "filler must encounter real ENOSPC");

        bool reserve_rejected = false;
        try { session.require_free_space(4096); }
        catch (const std::runtime_error &) { reserve_rejected = true; }
        require(reserve_rejected, "free-space monitor detects exhausted filesystem");

        // Existing log pages have slack. Enough rows must exhaust that slack;
        // the generous queue capacity avoids substituting an overflow failure.
        for (int i = 0; i < 1024 && !audit.metrics().failed; ++i) {
            audit.try_gnss({i, std::nullopt, std::nullopt, 0,
                            std::nullopt, std::nullopt, std::nullopt, false, false});
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!audit.metrics().failed && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        require(audit.metrics().failed && !audit.close(), "audit reports full-disk failure");
        require(audit.error().find("queue") == std::string::npos,
                "audit failure must be storage failure, not queue overflow");

        bool finalize_rejected = false;
        try { session.finalize(start + 1); }
        catch (const std::exception &) { finalize_rejected = true; }
        require(finalize_rejected && !std::filesystem::exists(final) &&
                    std::filesystem::is_directory(partial),
                "failed finalization must not publish complete output");
        require(read_file(partial / "observation.json").find("\"state\": \"active\"") != std::string::npos,
                "failed manifest replacement preserves prior manifest");
        require(read_file(session.raw_path()) == sentinel, "existing payload is preserved");

        std::filesystem::remove(filler);
        session.mark_failed("validated ENOSPC audit failure", start + 2);
        require(read_file(partial / "observation.json").find("\"state\": \"failed\"") != std::string::npos,
                "failure state can be persisted after space is recovered");
        std::cout << "ENOSPC: audit failure, free-space warning, failed publication, "
                     "manifest/payload preservation and recovery passed; filler_bytes="
                  << written << '\n';
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
