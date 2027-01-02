#include "acquisition/decoded_source.hpp"
#include "recording/raw_validation.hpp"
#include "recording/scientific_writer.hpp"

#include <metavision/hal/facilities/i_geometry.h>
#include <metavision/sdk/driver/hdf5_event_file_reader.h>
#include <metavision/sdk/driver/hdf5_event_file_writer.h>
#include <metavision/sdk/driver/raw_event_file_writer.h>

#include <chrono>
#include <ctime>
#include <iostream>
#include <memory>

namespace {
using ebc::recording::EventDigest;

void add(EventDigest &digest, const Metavision::EventCD *first, const Metavision::EventCD *last) {
    for (auto event = first; event != last; ++event)
        digest.add(event->t, event->x, event->y, static_cast<std::uint8_t>(event->p));
}

struct RawInput {
    std::unique_ptr<Metavision::Device> device;
    Metavision::I_EventsStream *stream;
    Metavision::I_EventsStreamDecoder *decoder;
    Metavision::I_EventDecoder<Metavision::EventCD> *cd;
    int width, height;

    explicit RawInput(const std::filesystem::path &path) {
        Metavision::RawFileConfig config;
        config.do_time_shifting_ = false;
        config.build_index_ = false;
        device = Metavision::DeviceDiscovery::open_raw_file(path.string(), config);
        if (!device) throw std::runtime_error("cannot open benchmark RAW input");
        stream = device->get_facility<Metavision::I_EventsStream>();
        decoder = device->get_facility<Metavision::I_EventsStreamDecoder>();
        cd = device->get_facility<Metavision::I_EventDecoder<Metavision::EventCD>>();
        const auto *geometry = device->get_facility<Metavision::I_Geometry>();
        if (!stream || !decoder || !cd || !geometry) throw std::runtime_error("incomplete RAW facilities");
        width = geometry->get_width();
        height = geometry->get_height();
    }

    template <class RawSink> void run(RawSink sink) {
        stream->start();
        try {
            while (true) {
                const auto available = stream->wait_next_buffer();
                if (available < 0) break;
                if (available == 0) continue;
                const auto buffer = stream->get_latest_raw_data();
                sink(buffer->data(), buffer->size());
                decoder->decode(buffer->data(), buffer->data() + buffer->size());
            }
        } catch (...) { stream->stop(); throw; }
        stream->stop();
    }
};

void sync_output(const std::filesystem::path &path) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) throw std::runtime_error("cannot open benchmark output for sync");
    const int result = ::fsync(fd);
    ::close(fd);
    if (result != 0) throw std::runtime_error("cannot sync benchmark output");
}

EventDigest write(const std::filesystem::path &input, const std::filesystem::path &output,
                  const std::string &codec) {
    if (std::filesystem::exists(output)) throw std::invalid_argument("benchmark output already exists");
    RawInput raw(input);
    EventDigest digest;
    std::unique_ptr<ebc::recording::scientific::Writer> custom;
    std::unique_ptr<Metavision::RAWEventFileWriter> native_raw;
    std::unique_ptr<Metavision::HDF5EventFileWriter> ecf;
    if (codec == "raw") {
        std::ifstream header_file(input, std::ios::binary);
        const Metavision::RawFileHeader header(header_file);
        const auto &metadata = header.get_header_map();
        native_raw = std::make_unique<Metavision::RAWEventFileWriter>(output.string(),
            std::unordered_map<std::string, std::string>(metadata.begin(), metadata.end()));
    } else if (codec == "ecf") {
        ecf = std::make_unique<Metavision::HDF5EventFileWriter>(output.string());
        ecf->add_metadata("geometry", std::to_string(raw.width) + "x" + std::to_string(raw.height));
        ecf->add_metadata("time_shift", "0");
    } else {
        int level = -1;
        if (codec != "none") {
            if (codec.size() != 1 || codec[0] < '0' || codec[0] > '9')
                throw std::invalid_argument("unknown benchmark codec");
            level = codec[0] - '0';
        }
        if (raw.width <= 0 || raw.width > 65535 || raw.height <= 0 || raw.height > 32768)
            throw std::runtime_error("RAW geometry cannot be packed");
        custom = std::make_unique<ebc::recording::scientific::Writer>(output, raw.width, raw.height, level);
    }
    std::uint64_t segment = 0, next_source = 0;
    bool open = false;
    ebc::acquisition::DecodedEventSource source(raw.width, raw.height, [&](const auto &block) {
        const auto &m = block->metadata();
        if (!open || m.segment != segment) {
            if (open) custom->end_segment(segment, next_source);
            segment = m.segment;
            custom->begin_segment(segment, block->first_camera_us(), 0, m.first_event_index);
            open = true;
        }
        custom->append(block);
        next_source = block->end_event_index();
    });
    raw.cd->add_event_buffer_callback([&](const auto *first, const auto *last) {
        add(digest, first, last);
        if (custom) source.submit(first, last, 0, [](const auto &event) {
            return ebc::acquisition::Event{event.t, event.x, event.y, static_cast<std::uint8_t>(event.p)};
        });
        if (ecf && first != last && !ecf->add_events(first, last))
            throw std::runtime_error("native ECF rejected benchmark events");
    });
    raw.run([&](const auto *data, auto size) {
        if (native_raw && !native_raw->add_raw_data(data, size))
            throw std::runtime_error("native RAW writer rejected input buffer");
    });
    if (custom) {
        if (open) custom->end_segment(segment, next_source);
        custom->finalize();
    }
    if (ecf) ecf->close();
    if (native_raw) native_raw->close();
    sync_output(output);
    return digest;
}

struct ReadFile {
    hid_t id;
    explicit ReadFile(const std::filesystem::path &path)
        : id(ebc::recording::hdf5::checked(H5Fopen(path.c_str(), H5F_ACC_RDONLY, H5P_DEFAULT))) {}
    ~ReadFile() { H5Fclose(id); }
};

struct Packets {
    hid_t id;
    Packets(hid_t file, const char *name) : id(ebc::recording::hdf5::checked(H5PTopen(file, name))) {}
    ~Packets() { H5PTclose(id); }
};

EventDigest read(const std::filesystem::path &input, const std::string &format) {
    EventDigest digest;
    if (format == "raw") {
        RawInput raw(input);
        raw.cd->add_event_buffer_callback([&](const auto *first, const auto *last) { add(digest, first, last); });
        raw.run([](const auto *, auto) {});
    } else if (format == "ecf") {
        Metavision::HDF5EventFileReader reader(input.string(), false);
        reader.add_read_callback([&](const Metavision::EventCD *a, const Metavision::EventCD *b) { add(digest, a, b); });
        while (reader.read()) {}
    } else if (format == "custom") {
        using ebc::recording::hdf5::checked;
        ReadFile file(input);
        Packets blocks(file.id, "/events/blocks"), events(file.id, "/events/data");
        hsize_t total_blocks = 0, total_events = 0;
        checked(H5PTget_num_packets(blocks.id, &total_blocks));
        checked(H5PTget_num_packets(events.id, &total_events));
        std::vector<std::array<std::int64_t, 7>> index(256);
        std::vector<std::array<std::uint16_t, 3>> payload;
        for (hsize_t first = 0; first < total_blocks; first += index.size()) {
            const auto n = std::min<hsize_t>(index.size(), total_blocks - first);
            checked(H5PTread_packets(blocks.id, first, n, index.data()));
            auto end = digest.count;
            for (std::size_t i = 0; i < n; ++i) {
                if (index[i][1] < 0 || static_cast<std::uint64_t>(index[i][1]) != end ||
                    index[i][3] < 0 || static_cast<std::uint64_t>(index[i][3]) > total_events - end)
                    throw std::runtime_error("invalid benchmark HDF5 index");
                end += index[i][3];
            }
            const auto count = end - digest.count;
            // Bound memory even if called on a hostile or unusually large file.
            if (count > 8'000'000) throw std::runtime_error("benchmark HDF5 batch exceeds read budget");
            payload.resize(count);
            if (count) checked(H5PTread_packets(events.id, digest.count, count, payload.data()));
            std::size_t offset = 0;
            for (std::size_t i = 0; i < n; ++i) {
                for (std::int64_t j = 0; j < index[i][3]; ++j) {
                    const auto &[x, yp, delta] = payload[offset++];
                    digest.add(index[i][4] + delta, x, yp & 32767, yp >> 15);
                }
            }
        }
        if (digest.count != total_events) throw std::runtime_error("incomplete benchmark HDF5 read");
    } else throw std::invalid_argument("unknown benchmark read format");
    return digest;
}
} // namespace

int main(int argc, char **argv) {
    try {
        const bool do_write = argc == 5 && std::string(argv[1]) == "write";
        if (!do_write && !(argc == 4 && std::string(argv[1]) == "read"))
            throw std::invalid_argument("usage: ebc_storage_bench write INPUT.raw OUTPUT raw|ecf|none|0..9\n"
                                        "       ebc_storage_bench read INPUT raw|ecf|custom");
        const auto before = std::chrono::steady_clock::now();
        const auto cpu_before = std::clock();
        const auto digest = do_write ? write(argv[2], argv[3], argv[4]) : read(argv[2], argv[3]);
        const auto wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - before).count();
        const auto cpu = static_cast<double>(std::clock() - cpu_before) / CLOCKS_PER_SEC;
        if (!digest.count) throw std::runtime_error("benchmark input contained no events");
        const auto bytes = std::filesystem::file_size(do_write ? argv[3] : argv[2]);
        std::cout << "events=" << digest.count << " bytes=" << bytes << " hash=" << digest.hash
                  << " wall_s=" << wall << " cpu_s=" << cpu << " cpu_percent=" << 100 * cpu / wall
                  << " mev_s=" << digest.count / wall / 1e6
                  << " bytes_event=" << static_cast<double>(bytes) / digest.count << '\n';
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return std::string(error.what()) == "HDF5 is not available" ? 77 : 1;
    }
}
