#include <cstdint>

#include <metavision/hal/facilities/i_hw_identification.h>
#include <metavision/hal/facilities/i_ll_biases.h>
#include <metavision/hal/facilities/i_trigger_in.h>
#include <metavision/sdk/driver/camera.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>

namespace {

const char *channel_name(Metavision::I_TriggerIn::Channel channel) {
    switch (channel) {
    case Metavision::I_TriggerIn::Channel::Main:
        return "main";
    case Metavision::I_TriggerIn::Channel::Aux:
        return "aux";
    case Metavision::I_TriggerIn::Channel::Loopback:
        return "loopback";
    }
    return "unknown";
}

struct Options {
    int cycles{0};
    int stream_ms{250};
};

Options parse_options(int argc, char **argv) {
    Options options;
    for (int i = 1; i < argc; ++i) {
        const std::string arg(argv[i]);
        if (arg == "--cycles" && i + 1 < argc) {
            options.cycles = std::stoi(argv[++i]);
        } else if (arg == "--stream-ms" && i + 1 < argc) {
            options.stream_ms = std::stoi(argv[++i]);
        } else if (arg == "--help") {
            std::cout << "Usage: ebc_camera_info [--cycles N] [--stream-ms N]\n"
                         "Reads camera capabilities without changing biases or trigger state.\n"
                         "Optional cycles start and stop the stream to expose timestamp resets.\n";
            std::exit(0);
        } else {
            throw std::invalid_argument("unknown or incomplete argument: " + arg);
        }
    }
    if (options.cycles < 0 || options.stream_ms <= 0) {
        throw std::invalid_argument("cycles must be non-negative and stream-ms must be positive");
    }
    return options;
}

} // namespace

int main(int argc, char **argv) {
    try {
        const Options options = parse_options(argc, argv);
        auto camera           = Metavision::Camera::from_first_available();
        const auto &config    = camera.get_camera_configuration();

        std::cout << "serial=" << config.serial_number << '\n'
                  << "system_id=" << config.system_ID << '\n'
                  << "plugin=" << config.plugin_name << '\n'
                  << "integrator=" << config.integrator << '\n'
                  << "encoding=" << config.data_encoding_format << '\n'
                  << "firmware=" << config.firmware_version << '\n'
                  << "geometry=" << camera.geometry().width() << 'x'
                  << camera.geometry().height() << '\n';

        auto &device = camera.get_device();
        if (auto *hardware = device.get_facility<Metavision::I_HW_Identification>()) {
            const auto sensor = hardware->get_sensor_info();
            std::cout << "sensor=" << sensor.name_ << '\n'
                      << "connection=" << hardware->get_connection_type() << '\n'
                      << "integrator_hal=" << hardware->get_integrator() << '\n'
                      << "current_encoding=" << hardware->get_current_data_encoding_format() << '\n';
            for (const auto &encoding : hardware->get_available_data_encoding_formats()) {
                std::cout << "available_encoding=" << encoding << '\n';
            }
            for (const auto &item : hardware->get_system_info()) {
                std::cout << "system_info." << item.first << '=' << item.second << '\n';
            }
        } else {
            std::cout << "hardware_identification=unavailable\n";
        }

        if (auto *biases = device.get_facility<Metavision::I_LL_Biases>()) {
            for (const auto &item : biases->get_all_biases()) {
                Metavision::LL_Bias_Info info;
                std::cout << "bias." << item.first << ".value=" << item.second << '\n';
                if (biases->get_bias_info(item.first, info)) {
                    const auto recommended = info.get_bias_recommended_range();
                    const auto allowed     = info.get_bias_allowed_range();
                    std::cout << "bias." << item.first << ".recommended=" << recommended.first << ':'
                              << recommended.second << '\n'
                              << "bias." << item.first << ".allowed=" << allowed.first << ':' << allowed.second
                              << '\n'
                              << "bias." << item.first << ".modifiable=" << info.is_modifiable() << '\n'
                              << "bias." << item.first << ".category=" << info.get_category() << '\n'
                              << "bias." << item.first << ".description=" << info.get_description() << '\n'
                              << "bias." << item.first
                              << ".automatic_rate_direction=unverified\n";
                }
            }
        } else {
            std::cout << "biases=unavailable\n";
        }

        if (auto *trigger = device.get_facility<Metavision::I_TriggerIn>()) {
            for (const auto &item : trigger->get_available_channels()) {
                std::cout << "trigger." << channel_name(item.first) << ".id=" << item.second << '\n'
                          << "trigger." << channel_name(item.first)
                          << ".enabled=" << trigger->is_enabled(item.first) << '\n';
            }
        } else {
            std::cout << "trigger_in=unavailable\n";
        }

        if (options.cycles == 0) {
            return 0;
        }

        std::atomic<std::uint64_t> event_count{0};
        std::atomic<std::int64_t> first_timestamp{-1};
        std::atomic<std::int64_t> last_timestamp{-1};
        std::atomic<std::uint64_t> rising_triggers{0};
        std::atomic<std::uint64_t> falling_triggers{0};

        camera.cd().add_callback([&](const Metavision::EventCD *begin, const Metavision::EventCD *end) {
            if (begin == end) {
                return;
            }
            std::int64_t unset = -1;
            first_timestamp.compare_exchange_strong(unset, begin->t, std::memory_order_relaxed);
            last_timestamp.store((end - 1)->t, std::memory_order_relaxed);
            event_count.fetch_add(static_cast<std::uint64_t>(end - begin), std::memory_order_relaxed);
        });
        camera.ext_trigger().add_callback(
            [&](const Metavision::EventExtTrigger *begin, const Metavision::EventExtTrigger *end) {
                for (auto event = begin; event != end; ++event) {
                    (event->p ? rising_triggers : falling_triggers).fetch_add(1, std::memory_order_relaxed);
                }
            });

        std::int64_t previous_last = -1;
        for (int cycle = 0; cycle < options.cycles; ++cycle) {
            event_count.store(0, std::memory_order_relaxed);
            first_timestamp.store(-1, std::memory_order_relaxed);
            last_timestamp.store(-1, std::memory_order_relaxed);
            rising_triggers.store(0, std::memory_order_relaxed);
            falling_triggers.store(0, std::memory_order_relaxed);

            if (!camera.start()) {
                throw std::runtime_error("camera start returned false on cycle " + std::to_string(cycle));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(options.stream_ms));
            if (!camera.stop()) {
                throw std::runtime_error("camera stop returned false on cycle " + std::to_string(cycle));
            }

            const auto first = first_timestamp.load(std::memory_order_relaxed);
            const auto last  = last_timestamp.load(std::memory_order_relaxed);
            std::cout << "cycle." << cycle << ".events=" << event_count.load(std::memory_order_relaxed) << '\n'
                      << "cycle." << cycle << ".first_camera_us=" << first << '\n'
                      << "cycle." << cycle << ".last_camera_us=" << last << '\n'
                      << "cycle." << cycle << ".rising_triggers="
                      << rising_triggers.load(std::memory_order_relaxed) << '\n'
                      << "cycle." << cycle << ".falling_triggers="
                      << falling_triggers.load(std::memory_order_relaxed) << '\n';
            if (previous_last >= 0 && first >= 0) {
                std::cout << "cycle." << cycle << ".timestamp_delta_us=" << (first - previous_last) << '\n'
                          << "cycle." << cycle << ".timestamp_reset=" << (first < previous_last) << '\n';
            }
            if (last >= 0) {
                previous_last = last;
            }
        }
        return 0;
    } catch (const std::exception &error) {
        std::cerr << "ebc_camera_info: " << error.what() << '\n';
        return 1;
    }
}
