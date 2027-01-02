#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <vector>

namespace ebc {
using Time = std::int64_t;
struct Event {
  Time t;
  std::uint16_t x, y;
  std::uint8_t p;
};
struct Block {
  std::uint64_t segment, first;
  std::vector<Event> events;
};
using Ref = std::shared_ptr<const Block>;

// One bounded queue per consumer. Producers must record a gap on rejection.
class Queue {
  std::mutex lock;
  std::deque<Ref> q;
  size_t capacity, used = 0;

public:
  explicit Queue(size_t events) : capacity(events) {}
  bool push(Ref block) {
    std::lock_guard<std::mutex> g(lock);
    if (!block || block->events.empty() ||
        block->events.size() > capacity - used)
      return false;
    q.push_back(block);
    used += block->events.size();
    return true;
  }
  Ref pop() {
    std::lock_guard<std::mutex> g(lock);
    if (q.empty())
      return {};
    auto item = q.front();
    q.pop_front();
    used -= item->events.size();
    return item;
  }
  size_t size() {
    std::lock_guard<std::mutex> g(lock);
    return used;
  }
};

// Geometry and polarity are validated before indexing. Construct anew on a
// segment boundary.
class Surface {
  int w, h, r, minimum, polarity;
  Time lookback, last = -1;
  std::vector<Time> stamp;
  std::vector<int> offsets;
  int stride;

public:
  Surface(int width, int height, int radius, Time window, int neighbours,
          int pol)
      : w(width), h(height), r(radius), minimum(neighbours), polarity(pol),
        lookback(window) {
    if (w <= 0 || h <= 0 || w > 16384 || h > 16384 || r < 1 || r > 32 ||
        window < 1 || minimum < 1 || polarity < -1 || polarity > 1)
      throw std::invalid_argument("surface parameters");
    // A permanent empty border avoids clipping the neighbourhood per event.
    stride = w + 2 * r;
    stamp.assign(size_t(stride) * (h + 2 * r), -1);
    for (int dy = -r; dy <= r; ++dy)
      for (int dx = -r; dx <= r; ++dx)
        if ((dx || dy) && dx * dx + dy * dy <= r * r)
          offsets.push_back(dy * stride + dx);
  }
  bool accept(Time t, int x, int y, int p) {
    if (t < 0 || t < last || x < 0 || x >= w || y < 0 || y >= h || p < 0 ||
        p > 1)
      throw std::invalid_argument("invalid event or clock discontinuity");
    last = t;
    if (polarity != -1 && polarity != p)
      return false;
    auto center = stamp.data() + (y + r) * stride + x + r;
    *center = t;
    Time cutoff = std::max<Time>(0, t - lookback);
    int count = 0;
    for (int delta : offsets) {
      if (center[delta] >= cutoff && ++count >= minimum)
        return true;
    }
    return false;
  }
};

struct Decision {
  double error, p, i, d, raw;
  int bias;
  bool saturated, frozen;
};
// bias is a normalised threshold index. Hardware-specific polarity mapping
// belongs in the adapter.
class PID {
  double kp, ki, kd, band, integral = 0;
  int low, high, step;
  std::optional<double> previous;

public:
  PID(double p, double i, double d, double deadband, int lo, int hi, int limit)
      : kp(p), ki(i), kd(d), band(deadband), low(lo), high(hi), step(limit) {
    if (!std::isfinite(p + i + d + deadband) || p < 0 || i < 0 || d < 0 ||
        band < 0 || band >= 1 || lo >= hi || limit <= 0 || lo < -65535 ||
        hi > 65535 || limit > 65535)
      throw std::invalid_argument("PID limits");
  }
  Decision update(double rate, double target, double dt, int bias,
                  bool freeze) {
    if (!(target > 0 && dt > 0 && rate >= 0 &&
          std::isfinite(target + rate + dt)) ||
        bias < low || bias > high)
      throw std::invalid_argument("PID sample");
    double e = std::log(std::clamp(rate / target, 1e-4, 1e4));
    if (freeze || std::abs(rate - target) <= band * target) {
      previous.reset();
      if (!freeze)
        integral = 0;
      return {e, 0, integral, 0, 0, bias, false, freeze};
    }
    double p = kp * e, d = previous ? kd * (e - *previous) / dt : 0;
    previous = e;
    int a = std::max(low - bias, -step), b = std::min(high - bias, step);
    double next = integral + ki * e * dt;
    if (!std::isfinite(p + d + next))
      throw std::overflow_error("PID overflow");
    if (!((p + d + next > b && e > 0) || (p + d + next < a && e < 0)))
      integral = next;
    double raw = p + d + integral;
    int delta = std::lround(std::clamp(raw, double(a), double(b)));
    return {e, p, integral, d, raw, bias + delta, raw > b || raw < a, false};
  }
};
} // namespace ebc
