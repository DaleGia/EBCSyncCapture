#include "acquisition/bounded_queue.hpp"
#include "replay/replay.hpp"

#include <metavision/hal/device/device.h>
#include <metavision/hal/device/device_discovery.h>
#include <metavision/hal/facilities/i_event_decoder.h>
#include <metavision/hal/facilities/i_events_stream.h>
#include <metavision/hal/facilities/i_events_stream_decoder.h>
#include <metavision/hal/facilities/i_geometry.h>
#include <metavision/hal/utils/raw_file_config.h>
#include <metavision/sdk/base/events/event_cd.h>
#include <metavision/sdk/base/events/event_ext_trigger.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

struct Options {
    std::filesystem::path input;
    std::string pace{"fast"};
    double speed{1.0};
    bool shift_to_zero{false};
    std::size_t max_read_bytes{4 * 1024 * 1024};
    // HAL decoders may emit many small callbacks from one raw input buffer.
    // Keep a generous block bound while the independent byte bound prevents
    // unbounded event memory growth.
    std::size_t queue_blocks{4096};
    std::size_t queue_bytes{512 * 1024 * 1024};
    std::int64_t worker_delay_us{0};
};

std::uint64_t unsigned_number(const std::string &value, const char *name) {
    std::size_t consumed = 0;
    const auto result = std::stoull(value, &consumed);
    if (consumed != value.size()) {
        throw std::invalid_argument(std::string("invalid ") + name);
    }
    return result;
}

std::size_t size_number(const std::string &value, const char *name) {
    const auto result = unsigned_number(value, name);
    if (result > std::numeric_limits<std::size_t>::max()) {
        throw std::invalid_argument(std::string(name) + " is too large");
    }
    return static_cast<std::size_t>(result);
}

double positive_real(const std::string &value, const char *name) {
    std::size_t consumed = 0;
    const auto result = std::stod(value, &consumed);
    if (consumed != value.size() || !std::isfinite(result) || result <= 0) {
        throw std::invalid_argument(std::string("invalid ") + name);
    }
    return result;
}

Options parse(int argc, char **argv) {
    if (argc < 2) {
        throw std::invalid_argument(
            "usage: ebc_raw_replay INPUT.raw [--pace fast|realtime|scaled|step] "
            "[--speed FACTOR] [--time-shift preserve|zero] "
            "[--max-read-bytes N] [--queue-blocks N] [--queue-bytes N] "
            "[--worker-delay-us N]");
    }
    Options options;
    options.input = argv[1];
    for (int index = 2; index < argc; ++index) {
        const std::string argument = argv[index];
        if (index + 1 >= argc) {
            throw std::invalid_argument("missing value for " + argument);
        }
        const std::string value = argv[++index];
        if (argument == "--pace") {
            options.pace = value;
        } else if (argument == "--speed") {
            options.speed = positive_real(value, "speed");
        } else if (argument == "--time-shift") {
            if (value != "preserve" && value != "zero") {
                throw std::invalid_argument("--time-shift must be preserve or zero");
            }
            options.shift_to_zero = value == "zero";
        } else if (argument == "--max-read-bytes") {
            options.max_read_bytes = size_number(value, "max read bytes");
        } else if (argument == "--queue-blocks") {
            options.queue_blocks = size_number(value, "queue blocks");
        } else if (argument == "--queue-bytes") {
            options.queue_bytes = size_number(value, "queue bytes");
        } else if (argument == "--worker-delay-us") {
            const auto delay = unsigned_number(value, "worker delay");
            if (delay > static_cast<std::uint64_t>(
                            std::numeric_limits<std::int64_t>::max())) {
                throw std::invalid_argument("worker delay is too large");
            }
            options.worker_delay_us = static_cast<std::int64_t>(delay);
        } else {
            throw std::invalid_argument("unknown argument: " + argument);
        }
    }
    if (!std::filesystem::is_regular_file(options.input) ||
        (options.pace != "fast" && options.pace != "realtime" &&
         options.pace != "scaled" && options.pace != "step") ||
        (options.pace != "scaled" && options.speed != 1.0) ||
        options.max_read_bytes == 0 || options.queue_blocks == 0 ||
        options.queue_bytes == 0) {
        throw std::invalid_argument("invalid RAW replay options");
    }
    return options;
}

void hash_value(std::uint64_t &hash, std::uint64_t value) {
    for (unsigned byte = 0; byte < 8; ++byte) {
        hash ^= (value >> (byte * 8)) & 0xffU;
        hash *= 1'099'511'628'211ULL;
    }
}

} // namespace

int main(int argc, char **argv) {
    try {
        const auto options = parse(argc, argv);
        Metavision::RawFileConfig file_config;
        file_config.do_time_shifting_ = options.shift_to_zero;
        file_config.build_index_ = false;
        // OpenEB expresses the read size as a count of four-byte RAW events.
        file_config.n_events_to_read_ =
            std::max<std::size_t>(1, options.max_read_bytes / 4);
        auto device = Metavision::DeviceDiscovery::open_raw_file(
            options.input.string(), file_config);
        if (!device) {
            throw std::runtime_error("could not open RAW file");
        }
        auto *stream = device->get_facility<Metavision::I_EventsStream>();
        auto *stream_decoder =
            device->get_facility<Metavision::I_EventsStreamDecoder>();
        auto *geometry = device->get_facility<Metavision::I_Geometry>();
        auto *cd_decoder =
            device->get_facility<Metavision::I_EventDecoder<Metavision::EventCD>>();
        if (!stream || !stream_decoder || !geometry || !cd_decoder) {
            throw std::runtime_error("RAW file lacks required HAL facilities");
        }
        const auto width = geometry->get_width();
        const auto height = geometry->get_height();
        if (width <= 0 || height <= 0 ||
            width > std::numeric_limits<std::uint16_t>::max() ||
            height > std::numeric_limits<std::uint16_t>::max()) {
            throw std::runtime_error("RAW file reports invalid geometry");
        }

        ebc::acquisition::BoundedEventQueue queue(options.queue_blocks,
                                                   options.queue_bytes);
        std::uint64_t hash = 1'469'598'103'934'665'603ULL;
        std::uint64_t written_events = 0;
        std::mutex source_mutex;
        ebc::replay::Source source(
            {static_cast<std::uint16_t>(width), static_cast<std::uint16_t>(height),
             ebc::replay::TimestampShiftPolicy::PreserveDecoded, true},
            [&](const ebc::acquisition::EventBlockRef &block) {
                (void)queue.try_push(block);
            });

        std::unique_ptr<ebc::replay::Pacer> pacer;
        if (options.pace == "realtime") {
            pacer = std::make_unique<ebc::replay::Pacer>(
                ebc::replay::PaceMode::ScaledRealtime, 1.0);
        } else if (options.pace == "scaled") {
            pacer = std::make_unique<ebc::replay::Pacer>(
                ebc::replay::PaceMode::ScaledRealtime, options.speed);
        } else if (options.pace == "step") {
            pacer = std::make_unique<ebc::replay::Pacer>(
                ebc::replay::PaceMode::Stepped, 1.0, [] {
                    std::cerr << "press Enter for next decoded callback\n";
                    std::cin.get();
                });
        }

        cd_decoder->add_event_buffer_callback(
            [&](const Metavision::EventCD *begin, const Metavision::EventCD *end) {
                if (begin == end) {
                    return;
                }
                if (pacer) {
                    pacer->wait((end - 1)->t);
                }
                std::vector<ebc::acquisition::Event> decoded;
                decoded.reserve(static_cast<std::size_t>(end - begin));
                for (auto event = begin; event != end; ++event) {
                    decoded.push_back({event->t, event->x, event->y,
                                       static_cast<std::uint8_t>(event->p)});
                }
                const auto receipt = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                         std::chrono::steady_clock::now().time_since_epoch())
                                         .count();
                std::lock_guard<std::mutex> guard(source_mutex);
                source.submit(decoded, receipt);
            });

        std::atomic<std::uint64_t> trigger_count{0};
        std::atomic<std::uint64_t> unassociated_triggers{0};
        auto *trigger_decoder = device->get_facility<
            Metavision::I_EventDecoder<Metavision::EventExtTrigger>>();
        if (trigger_decoder) {
            trigger_decoder->add_event_buffer_callback(
                [&](const Metavision::EventExtTrigger *begin,
                    const Metavision::EventExtTrigger *end) {
                    std::lock_guard<std::mutex> guard(source_mutex);
                    for (auto trigger = begin; trigger != end; ++trigger) {
                        try {
                            source.submit_trigger(trigger->t, trigger->p, trigger->id);
                        } catch (const std::invalid_argument &) {
                            ++unassociated_triggers;
                        }
                        ++trigger_count;
                    }
                });
        }

        std::thread worker([&] {
            while (const auto block = queue.wait_pop()) {
                for (const auto &event : block->events()) {
                    hash_value(hash, static_cast<std::uint64_t>(event.camera_us));
                    hash_value(hash, event.x);
                    hash_value(hash, event.y);
                    hash_value(hash, event.polarity);
                    ++written_events;
                }
                if (options.worker_delay_us > 0) {
                    std::this_thread::sleep_for(
                        std::chrono::microseconds(options.worker_delay_us));
                }
            }
        });
        try {
            stream->start();
            while (true) {
                const short available = stream->wait_next_buffer();
                if (available < 0) {
                    break;
                }
                if (available == 0) {
                    continue;
                }
                const auto buffer = stream->get_latest_raw_data();
                stream_decoder->decode(buffer->data(),
                                       buffer->data() + buffer->size());
            }
            stream->stop();
        } catch (...) {
            stream->stop();
            queue.close();
            worker.join();
            throw;
        }
        queue.close();
        worker.join();

        const auto metrics = queue.metrics();
        const auto losses = queue.take_loss_intervals();
        std::cout << "input=" << options.input << " timestamp_shift="
                  << (options.shift_to_zero ? "zero" : "preserve")
                  << " pace=" << options.pace << " max_read_bytes="
                  << options.max_read_bytes << " decoded_events="
                  << source.event_count() << " accepted_events="
                  << metrics.accepted_events << " rejected_events="
                  << metrics.rejected_events << " consumed_events=" << written_events
                  << " segments=" << source.segments().size() << " triggers="
                  << trigger_count.load() << " unassociated_triggers="
                  << unassociated_triggers.load() << " queue_high_water_blocks="
                  << metrics.high_water_blocks << " loss_intervals=" << losses.size()
                  << " hash=" << hash << '\n';
        for (const auto &loss : losses) {
            std::cerr << "loss segment=" << loss.segment
                      << " first_sequence=" << loss.first_sequence
                      << " last_sequence=" << loss.last_sequence
                      << " first_source_index=" << loss.first_event_index
                      << " event_count=" << loss.event_count
                      << " first_camera_us=" << loss.first_camera_us
                      << " last_camera_us=" << loss.last_camera_us << '\n';
        }

        if (metrics.rejected_events != 0 ||
            written_events != metrics.accepted_events) {
            return EXIT_FAILURE;
        }
        return EXIT_SUCCESS;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
