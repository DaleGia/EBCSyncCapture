"""Measure offline rates, not sensor throughput."""

from pathlib import Path
from tempfile import TemporaryDirectory
from time import perf_counter

import numpy as np
from ebc_native import Surface

from archive import read
from replay import profiles, replay


def main():
    n = 1_000_000
    rng = np.random.default_rng(23)
    a = rng.integers([0, 0, 0, 0], [1, 1280, 720, 2], size=(n, 4), dtype="i8")
    a[:, 0] = np.arange(n)
    for name, c in profiles.items():
        rates = []
        for _ in range(3):
            s = Surface(1280, 720, c.radius, c.lookback_us, c.neighbours, c.polarity)
            t = perf_counter()
            mask = s.mask(a)
            rates.append(n / (perf_counter() - t) / 1e6)
        print(
            name,
            "native MEv/s",
            round(float(np.median(rates)), 2),
            "supported events",
            int(mask.sum()),
        )
    with TemporaryDirectory() as d:
        path = Path(d) / "bench.h5"
        t = perf_counter()
        hits = replay(a, path, continuous=True)
        elapsed = perf_counter() - t
        print(
            "night full pipeline MEv/s",
            round(n / elapsed / 1e6, 2),
            "bytes/event",
            round(path.stat().st_size / n, 3),
            "candidates",
            len(hits),
        )
        t = perf_counter()
        restored = np.vstack([b["events"] for b in read(path)])
        print("read MEv/s", round(n / (perf_counter() - t) / 1e6, 2))
        np.testing.assert_equal(a, restored)


if __name__ == "__main__":
    main()
