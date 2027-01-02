"""Deterministic offline reference pipeline. Input sorted int64 [t_us,x,y,p]."""

import argparse
import json
import math
from collections import Counter, deque
from dataclasses import asdict, dataclass
from pathlib import Path

import numpy as np
from ebc_native import Surface

from archive import Archive, pulses, table


@dataclass(frozen=True)
class Profile:
    radius: int = 2
    lookback_us: int = 2000
    neighbours: int = 2
    unique: int = 4
    events: int = 6
    bin_us: int = 10000
    pre_us: int = 100000
    post_us: int = 250000
    polarity: int = 1
    cluster_radius: int = 5
    motion: bool = False
    version: int = 1

    def __post_init__(self):
        if any(
            type(v) is not (bool if k == "motion" else int)
            for k, v in asdict(self).items()
        ):
            raise ValueError("profile types")
        if (
            self.version != 1
            or not 1 <= self.radius <= 32
            or self.polarity not in (-1, 0, 1)
            or min(self.pre_us, self.post_us) < 0
            or min(
                self.lookback_us,
                self.unique,
                self.neighbours,
                self.events,
                self.bin_us,
                self.cluster_radius,
            )
            < 1
        ):
            raise ValueError("profile limits")
        if (
            self.neighbours
            > sum(
                x * x + y * y <= self.radius**2
                for x in range(-self.radius, self.radius + 1)
                for y in range(-self.radius, self.radius + 1)
            )
            - 1
        ):
            raise ValueError("impossible support")

    def save(self, path):
        dest = Path(path)
        tmp = dest.with_suffix(".json.tmp")
        tmp.write_text(json.dumps(asdict(self), indent=2))
        tmp.replace(dest)

    @classmethod
    def load(cls, path):
        cfg = json.loads(Path(path).read_text())
        if set(cfg) != set(asdict(cls())):
            raise ValueError("profile keys")
        return cls(**cfg)


profiles = {
    "night": Profile(),
    "day": Profile(2, 500, 2, 3, 5, 2000, 50000, 150000),
    "meteor": Profile(4, 5000, 3, 5, 10, 20000, 1000000, 2000000, -1, 8, True),
}


class Tracker:
    """Single target baseline. Require three consecutive coherent positions."""

    def __init__(self):
        self.history = deque(maxlen=5)

    def update(self, b, x, y):
        h = self.history
        if h and b != h[-1][0] + 1:
            h.clear()
        h.append((b, x, y))
        if len(h) < 3:
            return False
        arr = np.array(h, float)
        t = arr[:, 0] - arr[:, 0].mean()
        xy = arr[:, 1:] - arr[:, 1:].mean(axis=0)
        v = t @ xy / (t @ t)
        return bool(
            np.linalg.norm(v) >= 1
            and np.max(np.linalg.norm(xy - t[:, None] * v, axis=1)) <= 2
        )


def clusters(rows, cfg):
    # Connected components of distinct supported pixels, keeping multiplicity.
    points = Counter(map(tuple, rows[:, 1:3]))
    r = cfg.cluster_radius
    while points:
        start, n = points.popitem()
        todo = [start]
        count = n
        unique = 1
        total = np.array(start, dtype=float) * n
        while todo:
            x, y = todo.pop()
            for i in range(-r, r + 1):
                for j in range(-r, r + 1):
                    if i * i + j * j > r * r:
                        continue
                    key = (x + i, y + j)
                    m = points.pop(key, 0)
                    if m:
                        todo.append(key)
                        count += m
                        unique += 1
                        total += np.array(key) * m
        if unique >= cfg.unique and count >= cfg.events:
            yield (count, unique, *(total / count))


class Ring:
    def __init__(self, pre, max_events):
        self.pre = pre
        self.limit = max_events
        self.q = deque()
        self.used = 0

    def push(self, b, i, a):
        while self.q and self.q[0][0] < b - self.pre:
            self.used -= len(self.q.popleft()[2])
        if self.used + len(a) > self.limit:
            raise BufferError("history budget exceeded, recording incomplete")
        self.q.append((b, i, a))
        self.used += len(a)


def replay(
    a,
    path,
    cfg=profiles["night"],
    width=1280,
    height=720,
    limit=20000000,
    forced=(),
    origin=0,
    pps=None,
    continuous=False,
):
    if (
        a.ndim != 2
        or a.shape[1] != 4
        or a.dtype != np.int64
        or not a.flags.c_contiguous
    ):
        raise ValueError("expected C contiguous int64 rows")
    s = Surface(
        width, height, cfg.radius, cfg.lookback_us, cfg.neighbours, cfg.polarity
    )
    track = Tracker()
    step = cfg.bin_us
    pre = math.ceil(cfg.pre_us / step)
    post = math.ceil(cfg.post_us / step)
    ring = Ring(pre, limit)
    end = written = -1
    i = 0
    hits = []
    ranges = []
    t = a[:, 0]
    if len(t) and (t[0] < origin or np.any(t[1:] < t[:-1])):
        raise ValueError("split resets into segments first")
    with Archive(
        path,
        asdict(cfg),
        {
            "width": width,
            "height": height,
            "origin_us": origin,
            "continuous": continuous,
        },
    ) as out:
        out.segment(0, origin, 0, pps if pps is not None else pulses([], []))
        while i < len(a):
            b = (int(t[i]) - origin) // step
            k = int(np.searchsorted(t, origin + (b + 1) * step))
            rows = a[i:k]
            ring.push(b, i, rows)
            mask = s.mask(rows)
            candidates = list(clusters(rows[mask], cfg))
            if cfg.motion and candidates:
                c = max(candidates)
                candidates = [c] if track.update(b, *c[2:]) else []
            if candidates or b in forced:
                hits.extend((b, *c) for c in candidates)
                end = b + post
                left = b - pre
                if ranges and left <= ranges[-1][1]:
                    ranges[-1][1] = end + 1
                else:
                    ranges.append([left, end + 1])
                for j, index, data in ring.q:
                    if j > written:
                        out.append(data, index)
                        written = j
            if (continuous or b <= end) and b > written:
                out.append(rows, i)
                written = b
            i = k
        table(out.f, "detections/requested_bins", ranges, "first_bin stop_exclusive")
        table(
            out.f,
            "detections/source_extent",
            [(0, int(t[-1]) - origin + 1 if len(t) else 0)],
            "start_us stop_exclusive_us",
        )
        out.f.create_dataset(
            "detections/candidates", data=np.asarray(hits, dtype=float).reshape(-1, 5)
        ).attrs["columns"] = "bin count unique x y"
        out.f.attrs["edge_truncated"] = any(
            lo < 0 or hi * step > int(t[-1]) - origin + 1 for lo, hi in ranges
        )
    return hits


def synthetic(moving=False, seed=17):
    rng = np.random.default_rng(seed)
    a = rng.integers([0, 0, 0, 0], [3000000, 1280, 720, 2], size=(30000, 4))
    blocks = [a]
    for b in range(8 if moving else 1):
        for p in (1, 0):
            n = 80 if p else 85
            dt = rng.integers(0, 900, n) if p else rng.exponential(25000, n).astype(int)
            xy = np.rint(rng.normal([914 + 6 * b, 605], 1.3, (n, 2))).astype(int)
            blocks.append(
                np.column_stack((1401000 + 20000 * b + dt, xy, np.full(n, p)))
            )
    a = np.vstack(blocks)
    return a[a[:, 0].argsort(kind="stable")]


if __name__ == "__main__":
    cli = argparse.ArgumentParser()
    cli.add_argument("output")
    cli.add_argument("--input", help="single-segment .npy, camera microseconds")
    cli.add_argument("--profile", default="night")
    cli.add_argument("--save-profile")
    cli.add_argument("--continuous", action="store_true")
    args = cli.parse_args()
    cfg = profiles.get(args.profile) or Profile.load(args.profile)
    if args.save_profile:
        cfg.save(args.save_profile)
    a = (
        np.load(args.input, mmap_mode="r", allow_pickle=False)
        if args.input
        else synthetic(cfg.motion)
    )
    print(replay(a, args.output, cfg, continuous=args.continuous))
