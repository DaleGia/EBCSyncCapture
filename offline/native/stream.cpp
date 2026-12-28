#include "../core.hpp"
#include "recording/hdf5_stream.hpp"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <map>
#include <thread>
using namespace ebc::recording::hdf5;
using namespace ebc;
using namespace std;
using Clock = chrono::steady_clock;
using Input = array<Time, 4>;
constexpr size_t max_rows = 1000000;
struct Bin {
  Time number = 0, first = 0;
  vector<Event> rows;
  vector<array<Time, 6>> candidates;
};
using Ptr = shared_ptr<Bin>;
class Channel {
  mutex m;
  condition_variable cv;
  deque<Ptr> q;
  bool done = false;

public:
  size_t peak = 0;
  size_t depth() {
    lock_guard<mutex> g(m);
    return q.size();
  }
  void close() {
    lock_guard<mutex> g(m);
    done = true;
    cv.notify_all();
  }
  void send(Ptr p) {
    unique_lock<mutex> g(m);
    cv.wait(g, [&] { return done || q.size() < 8; });
    if (done)
      throw runtime_error("channel closed");
    q.push_back(move(p));
    peak = max(peak, q.size());
    cv.notify_all();
  }
  Ptr receive() {
    unique_lock<mutex> g(m);
    cv.wait(g, [&] { return done || !q.empty(); });
    if (q.empty())
      return {};
    auto p = q.front();
    q.pop_front();
    cv.notify_all();
    return p;
  }
};
struct Options {
  Time step, pre, post;
  int radius, window, neighbors, polarity, threshold, unique, compression;
  bool continuous, adaptive;
};
struct Hit {
  Time t;
  int x, y;
};
// Cluster the recent supported events around each new seed, independently of
// recording bins.
class Detector {
  Surface surface;
  Options cfg;
  map<int, deque<Hit>> grid;
  deque<pair<Time, int>> expiry;
  map<int, Time> refractory;

public:
  Detector(Options c)
      : surface(1280, 720, c.radius, c.window, c.neighbors, c.polarity),
        cfg(c) {}
  void process(Bin &b) {
    int threshold = cfg.threshold;
    // Uniform-background occupancy estimate. The raw rate is independent of
    // trigger decisions, including startup and transitions into heavy noise.
    if (cfg.adaptive) {
      double arrivals = double(b.rows.size()) * 20000 / cfg.step;
      if (cfg.polarity != -1)
        arrivals *= .5;
      double neighbours = arrivals * cfg.window / 20000 * 3.14159265 *
                          cfg.radius * cfg.radius / 921600;
      double term = exp(-neighbours), lower = term;
      for (int n = 1; n < cfg.neighbors; ++n) {
        term *= neighbours / n;
        lower += term;
      }
      double expected = arrivals * max(0., 1. - lower) * 81 / 921600;
      threshold += int(round(6 * sqrt(expected) + expected));
    }
    for (auto e : b.rows) {
      if (!surface.accept(e.t, e.x, e.y, e.p))
        continue;

      while (!expiry.empty() && expiry.front().first < e.t - 20000) {
        auto key = expiry.front().second;
        expiry.pop_front();
        auto &v = grid.at(key);
        v.pop_front();
        if (v.empty())
          grid.erase(key);
      }
      if (expiry.size() >= max_rows)
        throw runtime_error("supported event budget exceeded");
      int cell = (e.y / 6) * 256 + e.x / 6;
      grid[cell].push_back({e.t, e.x, e.y});
      expiry.emplace_back(e.t, cell);
      if (refractory.count(cell) && e.t < refractory[cell])
        continue;
      array<int, 4> counts{}, pixels{};
      array<Time, 4> windows{500, 2000, 10000, 20000};
      bool seen[4][121] = {};
      for (int j = -1; j <= 1; j++)
        for (int i = -1; i <= 1; i++) {
          auto it = grid.find(cell + i + 256 * j);
          if (it == grid.end())
            continue;
          for (const auto &h : it->second) {
            int dx = h.x - e.x, dy = h.y - e.y;
            if (dx * dx + dy * dy > 25)
              continue;
            int pix = (dy + 5) * 11 + dx + 5;
            for (int k = 0; k < 4; k++)
              if (e.t - h.t <= windows[k]) {
                counts[k]++;
                if (!seen[k][pix]) {
                  seen[k][pix] = true;
                  pixels[k]++;
                }
              }
          }
        }
      for (int k = 0; k < 4; k++)
        if (counts[k] >= threshold && pixels[k] >= cfg.unique) {
          b.candidates.push_back(
              {e.t, e.x, e.y, counts[k], windows[k], threshold});
          refractory[cell] = e.t + cfg.step;
          break;
        }
    }
  }
};
int main(int argc, char **argv) {
  try {
    ios::sync_with_stdio(false);
    cin.tie(nullptr);
    if (argc != 15)
      throw runtime_error(
          "output step preBins postBins radius window neighbors polarity "
          "threshold unique compression continuous adaptive historyLimit");
    Options c{stoll(argv[2]), stoll(argv[3]),       stoll(argv[4]),
              stoi(argv[5]),  stoi(argv[6]),        stoi(argv[7]),
              stoi(argv[8]),  stoi(argv[9]),        stoi(argv[10]),
              stoi(argv[11]), bool(stoi(argv[12])), bool(stoi(argv[13]))};
    Time budget = stoll(argv[14]);
    if (c.step < 1 || c.step > 65536 || min(c.pre, c.post) < 0 ||
        max(c.pre, c.post) > 1000000 || c.neighbors > 4096 || c.threshold < 1 ||
        c.threshold > 1000000 || c.unique < 1 || c.unique > 81 ||
        c.compression < -1 || c.compression > 9 || budget < 1)
      throw runtime_error("invalid options");
    Detector detector(c);
    Channel input, output;
    bool progress = getenv("EBC_PROGRESS") != nullptr;
    atomic<Time> latest{0}, written{0};
    exception_ptr error;
    mutex guard;
    auto fail = [&] {
      lock_guard<mutex> g(guard);
      if (!error)
        error = current_exception();
      input.close();
      output.close();
    };
    Time total = 0, saved = 0, hits = 0;
    auto start = Clock::now();
    thread writer([&] {
      try {
        const filesystem::path final_path(argv[1]);
        const filesystem::path partial_path = final_path.string() + ".partial";
        if (filesystem::exists(final_path))
          throw runtime_error("output already exists");
        File f(partial_path.c_str());
        f.attr("schema", "EBC-stream-1");
        string config;
        for (int i = 2; i < argc; i++)
          config += string(argv[i]) + " ";
        f.attr("arguments", config.c_str());
        Table<uint16_t, 3> data(f, "events", H5T_NATIVE_USHORT, 32768,
                                c.compression);
        Table<Time, 5> blocks(f, "blocks", H5T_NATIVE_LLONG, 256);
        Table<Time, 6> candidates(f, "candidates", H5T_NATIVE_LLONG, 256);
        vector<array<uint16_t, 3>> packed;
        while (auto b = output.receive()) {
          Time base = b->number * c.step;
          packed.clear();
          for (auto e : b->rows)
            packed.push_back(
                {e.x, uint16_t(e.y | (int(e.p) << 15)), uint16_t(e.t - base)});
          data.append(packed.data(), packed.size());
          blocks.add({b->number, saved, b->first, Time(packed.size()), base});
          saved += packed.size();
          written.store(saved);
          candidates.append(b->candidates.data(), b->candidates.size());
          hits += b->candidates.size();
        }
        data.close();
        blocks.close();
        candidates.close();
        checked(H5Fflush(f.id, H5F_SCOPE_GLOBAL));
        bool publish = false;
        {
          lock_guard<mutex> g(guard);
          if (!error) {
            f.attr("complete", "yes");
            publish = true;
          }
        }
        f.close();
        if (!publish)
          return;
        error_code publish_error;
        filesystem::create_hard_link(partial_path, final_path, publish_error);
        if (publish_error)
          throw runtime_error("failed to publish completed recording: " +
                              publish_error.message());
        error_code cleanup_error;
        filesystem::remove(partial_path, cleanup_error);
        if (cleanup_error)
          throw runtime_error("completed recording published but partial link remains: " +
                              cleanup_error.message());
      } catch (...) {
        fail();
      }
    });
    thread worker([&] {
      try {
        deque<Ptr> history;
        Time until = -1, used = 0;
        while (auto b = input.receive()) {
          detector.process(*b);
          if (progress) {
            auto t = b->rows.back().t;
            cerr << t << " " << max<Time>(0, latest.load() - t) << " "
                 << input.depth() << " " << output.depth() << " "
                 << written.load() << " " << b->candidates.size() << "\n";
          }
          while (!history.empty() &&
                 history.front()->number < b->number - c.pre) {
            used -= history.front()->rows.size();
            history.pop_front();
          }
          if (!b->candidates.empty())
            until = b->number + c.post;
          if (c.continuous || b->number <= until) {
            for (auto &h : history)
              output.send(h);
            history.clear();
            used = 0;
            output.send(b);
          } else if (c.pre > 0) {
            used += b->rows.size();
            if (used > budget)
              throw runtime_error("ring overflow");
            history.push_back(b);
          }
        }
        output.close();
      } catch (...) {
        fail();
      }
    });
    try {
      Ptr b;
      Time last = -1;
      vector<Input> buf(16384);
      while (cin.read(reinterpret_cast<char *>(buf.data()),
                      buf.size() * sizeof(Input)) ||
             cin.gcount()) {
        if (cin.gcount() % sizeof(Input))
          throw runtime_error("partial input row");
        for (size_t i = 0; i < size_t(cin.gcount()) / sizeof(Input); i++) {
          auto [t, x, y, p] = buf[i];
          if (t < 0 || t < last || t > INT64_MAX - 10000000 || x < 0 ||
              x >= 1280 || y < 0 || y >= 720 || p < 0 || p > 1)
            throw runtime_error("invalid event or reset");
          last = t;
          if (!b || b->number != t / c.step) {
            latest.store(t);
            size_t reserve = b ? b->rows.size() : 4096;
            if (b)
              input.send(move(b));
            b = make_shared<Bin>();
            b->rows.reserve(min(reserve, size_t(262144)));
            b->number = t / c.step;
            b->first = total;
          }
          if (b->rows.size() >= max_rows)
            throw runtime_error("bin overflow");
          b->rows.push_back({t, uint16_t(x), uint16_t(y), uint8_t(p)});
          ++total;
        }
      }
      if (cin.bad())
        throw runtime_error("input failure");
      latest.store(last);
      if (b)
        input.send(move(b));
      input.close();
    } catch (...) {
      fail();
    }
    worker.join();
    writer.join();
    if (error)
      rethrow_exception(error);
    cout << total << " " << saved << " " << hits << " "
         << chrono::duration<double>(Clock::now() - start).count() << " "
         << input.peak << " " << output.peak << endl;
  } catch (const exception &e) {
    cerr << e.what() << endl;
    return 1;
  }
}
