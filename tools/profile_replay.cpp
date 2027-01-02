#include "acquisition/decoded_source.hpp"
#include "profiles/live_profiles.hpp"
#include "recording/raw_validation.hpp"
#include "recording/scientific_async_writer.hpp"

#include <metavision/hal/facilities/i_geometry.h>

#include <iostream>

int main(int argc, char **argv) {
    try {
        if (argc < 4) throw std::invalid_argument(
            "usage: ebc_profile_replay INPUT.raw PROFILE.json OUTPUT.h5 "
            "[--save-copy FILE] [--change CAMERA_US PROFILE.json]");
        std::filesystem::path copy, change_path;
        std::int64_t change_us = 0;
        for (int i = 4; i < argc;) {
            const std::string option = argv[i++];
            if (option == "--save-copy" && i < argc && copy.empty()) copy = argv[i++];
            else if (option == "--change" && i + 1 < argc && change_path.empty()) {
                std::size_t used = 0;
                const std::string time = argv[i++];
                change_us = std::stoll(time, &used);
                if (used != time.size() || change_us < 0) throw std::invalid_argument("invalid change timestamp");
                change_path = argv[i++];
            } else throw std::invalid_argument("invalid replay option: " + option);
        }
        Metavision::RawFileConfig config;
        config.do_time_shifting_ = false;
        config.build_index_ = false;
        auto device = Metavision::DeviceDiscovery::open_raw_file(argv[1], config);
        if (!device) throw std::runtime_error("cannot open RAW input");
        auto *geometry = device->get_facility<Metavision::I_Geometry>();
        auto *stream = device->get_facility<Metavision::I_EventsStream>();
        auto *decoder = device->get_facility<Metavision::I_EventsStreamDecoder>();
        auto *cd = device->get_facility<Metavision::I_EventDecoder<Metavision::EventCD>>();
        if (!geometry || !stream || !decoder || !cd) throw std::runtime_error("RAW decoder unavailable");
        const auto width = geometry->get_width(), height = geometry->get_height();
        if (width <= 0 || width > 65535 || height <= 0 || height > 32768)
            throw std::runtime_error("invalid RAW geometry for scientific recording");
        constexpr std::int64_t history = 2'000'000;
        const auto initial = ebc::profiles::load(argv[2], width, height, history);
        if (!copy.empty()) ebc::profiles::save(copy, initial, false, width, height, history);
        ebc::profiles::LiveProfiles profiles(initial, width, height, history);
        ebc::recording::ScientificWriterInitialMetadata metadata;
        metadata.filter_configuration_json = ebc::profiles::to_json(profiles.initial()).dump();
        metadata.observation_json = R"({"mode":"RAW profile replay","absolute_utc":"unavailable"})";
        ebc::recording::ScientificAsyncWriter writer(argv[3], width, height, 4096, 256ULL << 20, 1, metadata);
        const auto check = [&](bool result) {
            if (!result) throw std::runtime_error("profile replay writer: " + writer.error());
        };
        ebc::processing::LiveSciencePipeline pipeline(history, 256ULL << 20,
            initial.detector, initial.pre_trigger_us, initial.post_trigger_us,
            [&](auto, const auto &candidate) { check(writer.try_candidate(candidate)); },
            [&](auto &&window) { check(writer.try_window(std::move(window))); },
            [&](const auto &block) { check(writer.try_begin_segment(block->metadata().segment,
                block->first_camera_us(), 0, block->metadata().first_event_index)); },
            [&](auto segment, auto end) { check(writer.try_end_segment(segment, end)); },
            [&](auto segment, auto boundary, auto source, auto time, auto serialized_end) {
                if (!change_path.empty() && time >= change_us) {
                    try { profiles.stage(ebc::profiles::load(change_path, width, height, history)); }
                    catch (const std::exception &error) {
                        std::cerr << "Profile change rejected: " << error.what() << '\n';
                    }
                    change_path.clear();
                }
                return profiles.apply_at(segment, boundary, source, time, serialized_end,
                    [&](auto revision) { check(writer.try_profile_revision(std::move(revision))); });
            }, initial.kind == ebc::profiles::ObservationKind::Meteor,
            [&](const auto &track) { check(writer.try_meteor_track(track)); }, {},
            ebc::profiles::lunar_confirmation(initial),
            [&](const auto &flash) { check(writer.try_lunar_flash(flash)); }, false,
            ebc::profiles::detector_mask(initial));
        ebc::acquisition::DecodedEventSource source(width, height,
            [&](const auto &block) { pipeline.consume(block); });
        cd->add_event_buffer_callback([&](const Metavision::EventCD *first, const Metavision::EventCD *last) {
            source.submit(first, last, 0, [](const auto &event) {
                return ebc::acquisition::Event{event.t, event.x, event.y, static_cast<std::uint8_t>(event.p)};
            });
        });
        if (auto *triggers = device->get_facility<Metavision::I_EventDecoder<Metavision::EventExtTrigger>>()) {
            triggers->add_event_buffer_callback([&](const auto *first, const auto *last) {
                for (auto event = first; event != last; ++event)
                    check(writer.try_external_trigger(-1, event->t, event->id, event->p, -1));
            });
        }
        stream->start();
        try {
            while (true) {
                const auto available = stream->wait_next_buffer();
                if (available < 0) break;
                if (available == 0) continue;
                const auto buffer = stream->get_latest_raw_data();
                decoder->decode(buffer->data(), buffer->data() + buffer->size());
            }
            pipeline.finish();
            check(writer.close());
        } catch (...) {
            writer.abort("RAW profile replay failed");
            stream->stop();
            throw;
        }
        stream->stop();
        std::cout << "decoded_events=" << source.snapshot().events << " candidates="
                  << pipeline.candidate_count() << '\n';
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
