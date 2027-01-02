#include "detection/spatiotemporal.hpp"

#include <algorithm>
#include <cstdint>
#include <map>
#include <set>
#include <stdexcept>
#include <utility>
#include <vector>

using ebc::acquisition::BlockMetadata;
using ebc::acquisition::Event;
using ebc::acquisition::EventBlock;
using ebc::acquisition::EventBlockRef;
using ebc::detection::Candidate;
using ebc::detection::HotPixelMask;
using ebc::detection::Polarity;
using ebc::detection::Profile;
using ebc::detection::SpatiotemporalDetector;
using ebc::detection::TimestampSurface;

namespace {

void require(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

EventBlockRef block(std::uint64_t segment, std::uint64_t sequence,
                    std::uint64_t first_index, const std::vector<Event> &events,
                    std::size_t begin, std::size_t end,
                    std::uint16_t width = 8, std::uint16_t height = 8) {
    std::vector<Event> copy(events.begin() + static_cast<std::ptrdiff_t>(begin),
                            events.begin() + static_cast<std::ptrdiff_t>(end));
    return std::make_shared<const EventBlock>(
        BlockMetadata{segment, sequence, first_index, copy.front().camera_us,
                      copy.back().camera_us,
                      1'000'000'000 + static_cast<std::int64_t>(sequence),
                      width, height},
        std::move(copy));
}

Profile profile() {
    Profile value;
    value.id = "test-night";
    value.revision = 7;
    value.support_radius_px = 2;
    value.support_lookback_us = 10;
    value.minimum_neighbours = 2;
    value.cluster_radius_px = 2;
    value.minimum_unique_pixels = 2;
    value.minimum_cluster_events = 2;
    value.bin_us = 100;
    value.maximum_supported_events_per_bin = 100;
    return value;
}

std::vector<Candidate> detect(const std::vector<Event> &events,
                              const std::vector<std::size_t> &chunks,
                              std::optional<HotPixelMask> mask = std::nullopt) {
    std::vector<Candidate> candidates;
    SpatiotemporalDetector detector(profile(),
                                    [&](const Candidate &candidate) {
                                        candidates.push_back(candidate);
                                    },
                                    std::move(mask));
    std::size_t begin = 0;
    std::size_t chunk = 0;
    std::uint64_t sequence = 0;
    while (begin < events.size()) {
        const auto end = std::min(events.size(), begin + chunks[chunk % chunks.size()]);
        detector.consume(block(0, sequence++, begin, events, begin, end));
        begin = end;
        ++chunk;
    }
    detector.flush();
    return candidates;
}

// Intentionally quadratic reference over the original events. Neighbour
// support scans prior events, and components use pairwise event distances.
std::vector<Candidate> brute_force(const std::vector<Event> &events,
                                  const Profile &p, const HotPixelMask &mask) {
    const auto distance_squared = [](const Event &a, const Event &b) {
        const int dx = int(a.x) - b.x, dy = int(a.y) - b.y;
        return dx * dx + dy * dy;
    };
    const auto eligible = [&](const Event &e) {
        return !mask.contains(e.x, e.y) &&
               (p.polarity == Polarity::Both || e.polarity == static_cast<int>(p.polarity));
    };
    std::map<std::int64_t, std::vector<std::size_t>> bins;
    for (std::size_t i = 0; i < events.size(); ++i) {
        const auto &event = events[i];
        if (!eligible(event)) continue;
        std::set<std::pair<int, int>> neighbours;
        for (std::size_t j = 0; j < i; ++j) {
            const auto &before = events[j];
            const auto distance = distance_squared(event, before);
            if (eligible(before) && distance > 0 && distance <= p.support_radius_px * p.support_radius_px &&
                event.camera_us - before.camera_us <= p.support_lookback_us)
                neighbours.emplace(before.x, before.y);
        }
        if (neighbours.size() >= p.minimum_neighbours)
            bins[(event.camera_us - p.bin_origin_us) / p.bin_us].push_back(i);
    }
    std::vector<Candidate> result;
    for (const auto &[bin, members] : bins) {
        std::set<std::size_t> unseen(members.begin(), members.end());
        while (!unseen.empty()) {
            std::vector<std::size_t> component{*unseen.begin()};
            unseen.erase(unseen.begin());
            for (std::size_t i = 0; i < component.size(); ++i) {
                for (auto next = unseen.begin(); next != unseen.end();) {
                    if (distance_squared(events[component[i]], events[*next]) <= p.cluster_radius_px * p.cluster_radius_px) {
                        component.push_back(*next);
                        next = unseen.erase(next);
                    } else ++next;
                }
            }
            std::set<std::pair<int, int>> pixels;
            std::size_t x = 0, y = 0, on = 0;
            for (const auto index : component) {
                const auto &e = events[index];
                pixels.emplace(e.x, e.y);
                x += e.x;
                y += e.y;
                on += e.polarity;
            }
            const auto count = component.size();
            if (count < p.minimum_cluster_events || pixels.size() < p.minimum_unique_pixels) continue;
            const auto [first, last] = std::minmax_element(component.begin(), component.end());
            const auto begin_us = p.bin_origin_us + bin * p.bin_us;
            result.push_back({0, bin, begin_us, begin_us + p.bin_us,
                events[*first].camera_us, events[*last].camera_us, *first,
                double(x) / count, double(y) / count, count, pixels.size(), on, count - on,
                double(count), p.id, p.revision,
                bin == (events.back().camera_us - p.bin_origin_us) / p.bin_us});
        }
    }
    return result;
}

} // namespace

int main() {
    {
        std::vector<Event> events;
        std::uint64_t random = 42;
        for (std::size_t i = 0; i < 420; ++i) {
            random = random * 6364136223846793005ULL + 1;
            const auto corner = i % 2 == 0 ? 0 : 5;
            events.push_back({7 + static_cast<std::int64_t>(i / 4),
                static_cast<std::uint16_t>(corner + (random >> 24) % 3),
                static_cast<std::uint16_t>(corner + (random >> 32) % 3),
                static_cast<std::uint8_t>((random >> 41) & 1)});
        }
        for (auto polarity : {Polarity::Both, Polarity::On, Polarity::Off}) {
            auto p = profile();
            p.polarity = polarity;
            p.bin_origin_us = 7;
            p.bin_us = 11;
            HotPixelMask mask(8, 8);
            mask.set(7, 7);
            auto expected = brute_force(events, p, mask);
            require(expected.size() > 5, "reference exercises multiple populated components");
            for (const auto &[stride, side] : {std::pair{1, 8}, {13, 8}, {420, 8}, {13, 1536}}) {
                std::vector<Candidate> actual;
                HotPixelMask input_mask(side, side);
                input_mask.set(7, 7);
                SpatiotemporalDetector detector(p, [&](const Candidate &c) { actual.push_back(c); },
                                                std::move(input_mask));
                for (std::size_t i = 0, sequence = 0; i < events.size(); i += stride, ++sequence) {
                    const auto input = block(0, sequence, i, events, i, std::min(i + stride, events.size()),
                                             side, side);
                    detector.consume(input);
                    for (std::size_t j = 0; j < input->events().size(); ++j) {
                        const auto &a = input->events()[j], &b = events[i + j];
                        require(a.camera_us == b.camera_us && a.x == b.x && a.y == b.y && a.polarity == b.polarity,
                                "detector leaves original block tuples unchanged");
                    }
                }
                detector.flush();
                const auto order = [](const Candidate &a, const Candidate &b) {
                    return a.first_source_index < b.first_source_index;
                };
                std::sort(expected.begin(), expected.end(), order);
                std::sort(actual.begin(), actual.end(), order);
                require(actual == expected, "complete candidate stream matches independent event-graph reference");
            }
        }
    }
    {
        std::uint64_t random = 17;
        std::vector<Event> events;
        for (std::size_t index = 0; index < 500; ++index) {
            random = random * 6364136223846793005ULL + 1442695040888963407ULL;
            events.push_back({static_cast<std::int64_t>(index / 5),
                              static_cast<std::uint16_t>((random >> 8) % 8),
                              static_cast<std::uint16_t>((random >> 16) % 8),
                              static_cast<std::uint8_t>((random >> 24) & 1)});
        }
        for (const auto polarity : {Polarity::Both, Polarity::Off, Polarity::On}) {
            auto value = profile();
            value.support_lookback_us = 5;
            value.minimum_neighbours = 3;
            value.polarity = polarity;
            TimestampSurface surface(8, 8, value);
            std::map<std::pair<int, int>, std::int64_t> latest;
            for (const auto &event : events) {
                const bool matching = polarity == Polarity::Both ||
                                      static_cast<int>(polarity) == event.polarity;
                std::size_t neighbours = 0;
                if (matching) {
                    latest[{event.x, event.y}] = event.camera_us;
                    for (const auto &item : latest) {
                        const auto dx = item.first.first - event.x;
                        const auto dy = item.first.second - event.y;
                        if ((dx != 0 || dy != 0) && dx * dx + dy * dy <= 4 &&
                            item.second >= std::max<std::int64_t>(0, event.camera_us - 5)) {
                            ++neighbours;
                        }
                    }
                }
                require(surface.accept(event) == (matching && neighbours >= 3),
                        "timestamp surface matches randomized brute-force reference");
            }
        }
    }

    {
        auto value = profile();
        value.polarity = Polarity::On;
        HotPixelMask mask(8, 8);
        mask.set(7, 7);
        TimestampSurface surface(8, 8, value, &mask);
        const std::vector<Event> events{
            {0, 0, 0, 1}, {1, 1, 0, 1}, {2, 0, 1, 0}, {3, 0, 1, 1},
            {4, 7, 7, 1}, {5, 1, 1, 1}, {20, 1, 0, 1}, {20, 0, 0, 1},
        };
        std::map<std::pair<int, int>, std::int64_t> latest;
        std::vector<bool> expected;
        for (const auto &event : events) {
            bool accepted = false;
            if (event.polarity == 1 && !(event.x == 7 && event.y == 7)) {
                latest[{event.x, event.y}] = event.camera_us;
                std::size_t neighbours = 0;
                for (const auto &item : latest) {
                    const auto dx = item.first.first - event.x;
                    const auto dy = item.first.second - event.y;
                    if ((dx != 0 || dy != 0) && dx * dx + dy * dy <= 4 &&
                        item.second >= std::max<std::int64_t>(0, event.camera_us - 10)) {
                        ++neighbours;
                    }
                }
                accepted = neighbours >= 2;
            }
            expected.push_back(accepted);
        }
        std::vector<bool> actual;
        for (const auto &event : events) {
            actual.push_back(surface.accept(event));
        }
        require(actual == expected,
                "timestamp surface matches distinct-pixel brute force at edges, repeats, polarity and inclusive times");
    }

    const std::vector<Event> clustered{
        {0, 0, 0, 1}, {1, 1, 0, 1}, {2, 0, 1, 1}, {3, 1, 1, 1},
        {4, 0, 1, 1}, {5, 7, 7, 0},
    };
    const auto original = clustered;
    const auto one_block = detect(clustered, {clustered.size()});
    const auto single_events = detect(clustered, {1});
    const auto irregular = detect(clustered, {2, 1, 3});
    require(clustered.size() == original.size() &&
                std::equal(clustered.begin(), clustered.end(), original.begin(),
                           [](const Event &left, const Event &right) {
                               return left.camera_us == right.camera_us && left.x == right.x &&
                                      left.y == right.y && left.polarity == right.polarity;
                           }),
            "detection never modifies original scientific events");
    require(one_block == single_events && one_block == irregular && one_block.size() == 1,
            "candidates are invariant to acquisition callback boundaries");
    require(one_block[0].supported_events == 3 && one_block[0].unique_pixels == 2 &&
                one_block[0].on_events == 3 && one_block[0].off_events == 0 &&
                one_block[0].profile_id == "test-night" &&
                one_block[0].profile_revision == 7 &&
                one_block[0].first_source_index == 2,
            "candidate retains multiplicity, unique pixels, polarity, profile and source onset");

    {
        HotPixelMask mask(8, 8);
        mask.set(1, 1);
        require(detect(clustered, {2, 4}, std::move(mask)).empty(),
                "hot-pixel mask changes detection only and prevents the masked cluster");
    }

    {
        std::vector<Candidate> candidates;
        SpatiotemporalDetector detector(profile(), [&](const Candidate &candidate) {
            candidates.push_back(candidate);
        });
        detector.consume(block(0, 0, 0, clustered, 0, 3));
        detector.consume(block(0, 2, 3, clustered, 3, clustered.size()));
        detector.flush();
        require(detector.metrics().input_gaps == 1 &&
                    detector.metrics().discarded_partial_bins == 1 && candidates.empty(),
                "detection queue gaps reset support and discard incomplete candidate bins explicitly");
    }

    {
        const std::vector<Event> preload{{0, 0, 0, 1}, {1, 1, 0, 1}, {2, 0, 1, 1}};
        std::vector<Candidate> candidates;
        SpatiotemporalDetector detector(profile(), [&](const Candidate &candidate) {
            candidates.push_back(candidate);
        });
        detector.consume(block(0, 0, 0, preload, 0, 2));
        detector.consume(block(1, 0, 0, preload, 2, 3));
        detector.flush();
        require(candidates.empty(), "timing segment reset clears timestamp support");
    }

    {
        auto value = profile();
        value.bin_us = 3;
        std::vector<Candidate> candidates;
        SpatiotemporalDetector detector(value, [&](const Candidate &candidate) {
            candidates.push_back(candidate);
        });
        detector.consume(block(0, 0, 0, clustered, 0, clustered.size()));
        detector.flush();
        require(candidates.size() == 1 && candidates[0].bin_number == 1 &&
                    candidates[0].supported_events == 2,
                "timestamp support crosses bins while connected components remain bin-local");
    }

    {
        auto value = profile();
        value.maximum_supported_events_per_bin = 1;
        value.minimum_unique_pixels = 1;
        value.minimum_cluster_events = 1;
        std::vector<Candidate> candidates;
        SpatiotemporalDetector detector(value, [&](const Candidate &c) { candidates.push_back(c); });
        bool overflow = false;
        try {
            detector.consume(block(0, 0, 0, clustered, 0, clustered.size()));
        } catch (const std::overflow_error &) {
            overflow = true;
        }
        require(overflow, "supported-event overload is explicit rather than silently lossy");
        detector.flush();
        require(candidates.empty() && detector.metrics().discarded_partial_bins == 1,
                "budget overflow cannot publish a partial candidate on flush");
        const std::vector<Event> recovery{{6, 0, 0, 1}, {7, 1, 0, 1}, {8, 0, 1, 1},
                                          {100, 0, 0, 1}, {101, 1, 0, 1}, {102, 0, 1, 1}};
        detector.consume(block(0, 1, clustered.size(), recovery, 0, recovery.size()));
        detector.flush();
        require(candidates.size() == 1 && candidates.front().bin_number == 1,
                "detector skips the invalid bin and resumes with fresh support in the next bin");
    }

    return 0;
}
