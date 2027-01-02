"""Paired high-background experiment with repeated weak bursts in separate sky patches."""

import sys
import tempfile
from pathlib import Path

import h5py
import numpy as np

from experiment import noise, run


def compare(exe):
    rng = np.random.default_rng(444)
    for speed in [1, 5, 10, 20]:
        a = noise(rng, 2000000, 1)
        a[:, 0] = np.arange(len(a)) // speed
    with tempfile.TemporaryDirectory() as d:
        for n in [0, 8, 10, 12, 16, 24]:
            parts = [a]
            truth = []
            for k in range(100):
                t = 1000 + k * 950
                x = 60 + 110 * (k % 10)
                y = 40 + 65 * (k // 10)
                truth.append((t, x, y))
                parts.append(
                    np.array(
                        [(t + j * 15, x + j % 3, y + j // 3 % 3, 1) for j in range(n)],
                        dtype="i8",
                    ).reshape(-1, 4)
                )
            events = np.vstack(parts)
            events = events[events[:, 0].argsort(kind="stable")]
            for adaptive in [False, True]:
                path = Path(d) / f"{n}-{adaptive}.h5"
                run(exe, events, path, adaptive=adaptive, pre=0, post=0)
                with h5py.File(path) as f:
                    c = f["candidates"][:].reshape(-1, 6)
                mask = np.zeros(len(c), bool)
                found = 0
                for t, x, y in truth:
                    hit = (
                        (c[:, 0] >= t)
                        & (c[:, 0] < t + 1000)
                        & ((c[:, 1] - x) ** 2 + (c[:, 2] - y) ** 2 <= 100)
                    )
                    found += int(hit.any())
                    mask |= hit
                print(n, adaptive, found, int((~mask).sum()), flush=True)


if __name__ == "__main__":
    compare(sys.argv[1])
