"""Robust per-segment timing for externally associated UTC pulses."""

import numpy as np

NS = 10**9


class Clock:
    def __init__(self, hold_s=10, drift_ppm=5, reference_ns=1000):
        self.hold_s = hold_s
        self.drift = drift_ppm
        self.floor = reference_ns
        self.anchors = []
        self.rejected = []
        self.segments = []
        self.previous = None
        self.session_origin = None
        self.host_steps = []

    def receipt(self, t, mono, utc, reset=False):
        if self.session_origin is None:
            self.session_origin = mono
        if self.previous is not None:
            pt, pm, pu = self.previous
            if mono < pm:
                raise ValueError("monotonic reversal")
            reset = reset or t < pt
            if abs((utc - pu) - (mono - pm)) > 1000000:
                self.host_steps.append((mono, utc))
        if reset or not self.segments:
            self.anchors = []
            self.segments.append(
                (t, (mono - self.session_origin) // 1000, self.anchors)
            )
        self.previous = (t, mono, utc)
        return len(self.segments) - 1

    def add(self, t, u):
        t, u = int(t), int(u)
        if not self.segments:
            raise ValueError("need receipt first")
        if u < 0 or (self.anchors and t <= self.anchors[-1][0]):
            return False
        if self.anchors:
            dt = t - self.anchors[-1][0]
            du = u - self.anchors[-1][1]
            if du <= 0 or du % NS or abs(dt * 1000 - du) > du * 0.001:
                self.rejected.append((t, u))
                return False
        if len(self.anchors) >= 4:
            pred, err, _, _ = self.fit(t)
            if abs(u - pred) > max(50000, 8 * err):
                self.rejected.append((t, u))
                return False
        self.anchors.append((t, u))
        return True

    def fit(self, t):
        rows = self.anchors[-16:]
        x, y = rows[-1]
        slopes = [
            (b - d) / (a - c) for j, (a, b) in enumerate(rows) for c, d in rows[:j]
        ]
        rate = float(np.median(slopes)) if slopes else 1000.0
        res = np.array([b - y - rate * (a - x) for a, b in rows])
        bias = float(np.median(res))
        err = (
            self.floor
            + 1.4826 * np.median(abs(res - bias))
            + abs(t - x) * self.drift / 1000
        )
        return (
            y + round(bias + rate * (t - x)),
            int(np.ceil(err)),
            (rate / 1000 - 1) * 1e6,
            rate,
        )

    def live(self, t):
        if len(self.anchors) < 3:
            return None, None, "ACQUIRING"
        age = t - self.anchors[-1][0]
        if age < 0 or age > self.hold_s * 1e6:
            return None, None, "INVALID"
        u, e, *_ = self.fit(t)
        return u, e, "LOCKED" if age < 1100000 else "HOLDOVER"

    def retrospective(self, segment, t):
        """Return UTC ns, estimated error ns and session µs. -1 indicates unavailable."""
        origin, start, points = self.segments[segment]
        t = np.asarray(t, dtype="i8")
        utc = np.full_like(t, -1)
        error = np.full_like(t, -1)
        if points:
            x, y = np.asarray(points, dtype="i8").T
            j = np.searchsorted(x, t, side="right") - 1
            for k in np.unique(j):
                if k < 0:
                    continue
                mask = j == k
                dt = t[mask] - x[k]
                if k + 1 < len(x) and y[k + 1] - y[k] <= self.hold_s * NS:
                    rate = (int(y[k + 1]) - int(y[k])) / (int(x[k + 1]) - int(x[k]))
                    utc[mask] = y[k] + np.rint(rate * dt).astype("i8")
                    error[mask] = self.floor + np.ceil(
                        np.minimum(dt, x[k + 1] - t[mask]) * self.drift / 1000
                    ).astype("i8")
                else:
                    exact = mask & (t == x[k])
                    utc[exact] = y[k]
                    error[exact] = self.floor
        return utc, error, start + t - origin


def timed_blocks(path, clock, segment, receipts):
    """Pair retained native rows with original input batches by source index.

    receipts columns are first index, count, last camera µs, receipt UTC ns.
    Each native file must represent exactly one camera segment.
    """
    from experiment import read

    a = np.asarray(receipts, dtype="i8").reshape(-1, 4)
    if len(a) and (np.any(a[:, 1] <= 0) or np.any(a[1:, 0] < a[:-1, 0] + a[:-1, 1])):
        raise ValueError("invalid source ranges")
    for i, events in read(path):
        t = events[:, 0]
        utc, err, session = clock.retrospective(segment, t)
        host = np.full(len(t), -1, dtype="i8")
        if len(a):
            idx = i + np.arange(len(t))
            j = np.searchsorted(a[:, 0], idx, side="right") - 1
            ok = (j >= 0) & (idx < a[j, 0] + a[j, 1]) & (a[j, 2] >= t) & (a[j, 3] >= 0)
            host[ok] = a[j[ok], 3] + (t[ok] - a[j[ok], 2]) * 1000
        yield {
            "events": events,
            "source": i,
            "session_us": session,
            "host_ns": host,
            "utc_ns": utc,
            "error_ns": err,
        }
