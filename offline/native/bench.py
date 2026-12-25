import sys
import tempfile
from pathlib import Path

import numpy as np

from experiment import noise, read, run


def bench(exe):
    rng = np.random.default_rng(444)
    with tempfile.TemporaryDirectory() as tmp:
        for speed in [1, 5, 10, 20]:
            a = noise(rng, 2000000, 1)
            a[:, 0] = np.arange(len(a)) // speed
            for level in [-1, 1]:
                out = Path(tmp) / f"{speed}-{level}.h5"
                count, saved, hits, elapsed, iq, oq = run(
                    exe, a, out, True, False, level
                )
                assert count == saved == len(a), (count, saved, len(a))
                for i, b in read(out):
                    np.testing.assert_array_equal(a[i : i + len(b)], b)
                print(
                    speed,
                    level,
                    round(2 / elapsed, 2),
                    round(out.stat().st_size / count, 2),
                    int(hits),
                    iq,
                    oq,
                    flush=True,
                )
        for rate in [10000, 100000, 1000000]:
            a = noise(rng, 3000000, 1)
            a[:, 0] = np.arange(len(a)) * 1000000 // rate
            p = Path(tmp) / f"bg{rate}.h5"
            print(
                "background",
                rate,
                "duration",
                len(a) / rate,
                "triggers",
                run(exe, a, p)[2],
                flush=True,
            )


if __name__ == "__main__":
    bench(sys.argv[1])
