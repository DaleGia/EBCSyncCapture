"""Tune event threshold on paired compact bursts. Evaluate the selected value on a new seed."""

import sys
import tempfile
from pathlib import Path

import h5py
import numpy as np

from experiment import noise, run


def trial(exe, seed, levels):
    rng = np.random.default_rng(seed)
    base = noise(rng, 4000000, 1)
    base[:, 0] = np.arange(len(base)) // 20
    truth = []
    parts = [base]
    for k in range(200):
        t = k * 950 + 1000
        x = 60 + 110 * (k % 10)
        y = 40 + 65 * ((k // 10) % 10)
        truth.append((t, x, y))
        n = int(rng.choice([8, 10, 12, 16]))
        parts.append(
            np.array(
                [(t + j * 20, x + j % 3, y + j // 3 % 3, 1) for j in range(n)],
                dtype="i8",
            )
        )
    a = np.vstack(parts)
    a = a[a[:, 0].argsort(kind="stable")]
    scores = []
    with tempfile.TemporaryDirectory() as d:
        for level in levels:
            p = Path(d) / f"{level}.h5"
            run(exe, a, p, threshold=level, pre=0, post=0)
            with h5py.File(p) as f:
                c = f["candidates"][:].reshape(-1, 6)
            mask = np.zeros(len(c), bool)
            count = 0
            for t, x, y in truth:
                same = (
                    (c[:, 0] >= t)
                    & (c[:, 0] < t + 20000)
                    & ((c[:, 1] - x) ** 2 + (c[:, 2] - y) ** 2 <= 100)
                )
                mask |= same
                count += int(same.any())
            extra = int((~mask).sum())
            # Penalise each unmatched seed as one missed injection.
            scores.append((count - extra, level))
            print(seed, level, count, extra, count - extra, flush=True)
    return max(scores)[1]


if __name__ == "__main__":
    chosen = trial(sys.argv[1], 93, range(5, 13))
    trial(sys.argv[1], 94, [chosen, 6])
