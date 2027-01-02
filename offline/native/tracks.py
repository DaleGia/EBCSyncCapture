"""Bounded constant-velocity multi-target association for decoded candidate bins."""

from collections import deque

import numpy as np


class Tracks:
    def __init__(self, gate=8, gap=2, capacity=128):
        self.gate = gate
        self.gap = gap
        self.capacity = capacity
        self.paths = {}
        self.next = 0
        self.last = -1

    @staticmethod
    def fit(path, b):
        a = np.asarray(path, dtype=float)
        t = a[:, 0] - a[:, 0].mean()
        xy = a[:, 1:]
        velocity = t @ xy / max(t @ t, 1e-12)
        return xy.mean(axis=0) + (b - a[:, 0].mean()) * velocity, velocity

    def update(self, b, points):
        if b <= self.last:
            raise ValueError("require increasing bin indices")
        self.last = b
        self.paths = {
            k: p for k, p in self.paths.items() if b - p[-1][0] <= self.gap + 1
        }
        edges = []
        for k, p in self.paths.items():
            pred, _ = self.fit(p, b)
            for i, pt in enumerate(points):
                dist = np.linalg.norm(pred - pt)
                if dist <= self.gate:
                    edges.append((dist, k, i))
        assigned = set()
        used = set()
        for _, k, i in sorted(edges):
            if k in assigned or i in used:
                continue
            self.paths[k].append((b, *points[i]))
            assigned.add(k)
            used.add(i)
        for i, pt in enumerate(points):
            if i not in used:
                if len(self.paths) >= self.capacity:
                    raise BufferError("track budget exceeded")
                self.paths[self.next] = deque([(b, *pt)], maxlen=10)
                self.next += 1
        result = []
        for k in assigned:
            p = self.paths[k]
            if len(p) < 3:
                continue
            xy, v = self.fit(p, b)
            if np.linalg.norm(v) >= 1 and np.linalg.norm(xy - p[-1][1:]) <= 2:
                result.append((k, *xy, *v))
        return sorted(result)


def associate(path, step=20000):
    from itertools import groupby

    import h5py

    tracks = Tracks()
    with h5py.File(path) as f:
        if f.attrs.get("complete") != b"yes":
            raise ValueError("incomplete recording")
        for b, events in groupby(f["candidates"], lambda e: int(e[0]) // step):
            points = []
            for e in events:
                if all(np.linalg.norm(e[1:3] - p) > 5 for p in points):
                    points.append(e[1:3])
            for row in tracks.update(b, points):
                yield (b, *row)
