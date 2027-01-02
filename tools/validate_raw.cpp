#include "recording/raw_validation.hpp"
#include <nlohmann/json.hpp>
#include <iostream>

int main(int argc, char **argv) {
    try {
        if (argc < 2 || argc > 3) throw std::invalid_argument(
            "usage: ebc_validate_raw OBSERVATION_DIRECTORY [RAW_OVERRIDE]");
        const std::filesystem::path root(argv[1]);
        std::ifstream input(root / "raw_verification.json");
        nlohmann::json proof;
        input >> proof;
        if (proof.at("schema") != "EBC-raw-verification-1" || !proof.at("verified").get<bool>())
            throw std::runtime_error("missing verified RAW audit");
        ebc::recording::EventDigest expected;
        expected.count = proof.at("events");
        expected.first_source = proof.at("first_source_index");
        expected.hash = std::stoull(proof.at("tuple_fingerprint_fnv64").get<std::string>());
        expected.first_camera = proof.at("first_camera_us");
        expected.last_camera = proof.at("last_camera_us");
        std::filesystem::path raw;
        if (argc == 3) raw = argv[2];
        else for (const auto &entry : std::filesystem::directory_iterator(root)) {
            if (entry.path().extension() != ".raw") continue;
            if (!raw.empty()) throw std::runtime_error("ambiguous RAW files");
            raw = entry.path();
        }
        std::optional<std::uint64_t> payload_bytes;
        if (proof.contains("payload_bytes")) payload_bytes = proof.at("payload_bytes");
        const auto result = ebc::recording::validate_raw(raw, root / "system_clock.csv", expected, payload_bytes);
        if (result.file_to_camera_offset_us != proof.value("file_to_camera_offset_us", std::int64_t{0}) ||
            (proof.contains("file_tuple_fingerprint_fnv64") &&
             std::to_string(result.file_hash) != proof.at("file_tuple_fingerprint_fnv64").get<std::string>()))
            throw std::runtime_error("RAW file epoch or file fingerprint disagrees with verification certificate");
        std::cout << "RAW verified: events=" << result.acquisition.count
                  << " first_source_index=" << expected.first_source
                  << " file_to_camera_offset_us=" << result.file_to_camera_offset_us
                  << " tuple_fingerprint=" << result.acquisition.hash << '\n';
        return 0;
    } catch (const std::exception &error) {
        std::cerr << "RAW verification failed: " << error.what() << '\n';
        return 1;
    }
}
