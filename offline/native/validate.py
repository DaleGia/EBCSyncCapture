import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import h5py
import numpy as np

from experiment import flash, noise, read, run
from timing import Clock
from tracks import Tracks

exe = sys.argv.pop(1)


def source(times):
    z = np.zeros(len(times), dtype="i8")
    return np.column_stack((times, z, z, z))


class Tests(unittest.TestCase):
    def setUp(self):
        d = tempfile.TemporaryDirectory()
        self.addCleanup(d.cleanup)
        self.out = Path(d.name) / "run.h5"

    def test_final_partial(self):
        for i, n in enumerate([0, 1, 16384, 16385, 50001]):
            a = source(np.arange(n) * 100)
            if n:
                a[-1] = [a[-1, 0], 1279, 719, 1]
            path = self.out.with_suffix(f".{i}")
            result = run(exe, a, path, True, compression=1, bin_us=65536)
            self.assertEqual(result[1], n)
            for j, x in read(path):
                np.testing.assert_array_equal(x, a[j : j + len(x)])

    def test_full_bins(self):
        counts = [1, 9800, 10150, 10320, 10100, 9950, 10050, 1]
        a = source(np.repeat(np.arange(100, 108) * 10000, counts))
        for i in range(20):
            a[21000 + i, 1:] = [30 + i % 3, 40 + i // 3 % 3, 1]
        self.assertEqual(run(exe, a, self.out, pre=2, post=3)[1], 60370)
        np.testing.assert_array_equal(
            np.vstack([r for _, r in read(self.out)]), a[1:-1]
        )

    def test_cross_bin(self):
        a = np.array([[9995 + i, 90 + i % 3, 70 + i // 3 % 3, 1] for i in range(10)])
        self.assertGreater(run(exe, a, self.out)[2], 0)
        np.testing.assert_equal(np.vstack([r for _, r in read(self.out)]), a)

    def test_overflow(self):
        with self.assertRaises(subprocess.CalledProcessError):
            run(exe, source(np.arange(100)), self.out, limit=10)
        self.assertFalse(self.out.exists())
        self.assertTrue(Path(str(self.out) + ".partial").exists())

    def test_corrupt(self):
        with self.assertRaises(subprocess.CalledProcessError):
            run(exe, source([3, 2]), self.out)
        self.assertFalse(self.out.exists())
        self.assertTrue(Path(str(self.out) + ".partial").exists())

    def test_collision(self):
        run(exe, source([0]), self.out, True)
        with self.assertRaises(subprocess.CalledProcessError):
            run(exe, source([1]), self.out, True)
        self.assertEqual(next(read(self.out))[1][0, 0], 0)

    def test_hot_pixel(self):
        a = source(np.arange(50000))
        a[:, 3] = 1
        self.assertEqual(run(exe, a, self.out, adaptive=True)[2], 0)

    def test_flash(self):
        for i, shape in enumerate(["gaussian", "moffat"]):
            a = flash(np.random.default_rng(12), 5, shape=shape) + [35000, 914, 605, 0]
            a = a[a[:, 0].argsort(kind="stable")]
            self.assertGreater(
                run(exe, a, self.out.with_suffix(f".{i}"), adaptive=True)[2], 0
            )

    def test_timing(self):
        f = Clock()
        epoch = 1800000000000000000
        f.receipt(0, 10, epoch)
        for j in range(10):
            if j != 5:
                self.assertTrue(f.add(j * 1000003, epoch + j * 10**9))
        self.assertFalse(f.add(10000230, epoch + 10**10))
        self.assertFalse(f.add(9000027, epoch + 9 * 10**9))
        u, e, state = f.live(12000036)
        self.assertEqual((u, state), (epoch + 12 * 10**9, "HOLDOVER"))
        self.assertGreater(f.live(13000039)[1], e)
        self.assertEqual(f.live(30000000)[2], "INVALID")
        f.receipt(12000036, 12 * 10**9, epoch + 13 * 10**9)
        f.receipt(0, 13 * 10**9, epoch + 14 * 10**9)
        self.assertEqual(len(f.host_steps), 1)
        self.assertEqual(f.live(0)[2], "ACQUIRING")
        self.assertEqual(f.retrospective(0, [5000015])[0][0], epoch + 5 * 10**9)
        self.assertEqual(f.retrospective(1, [0])[0][0], -1)

    def test_segment_mapping(self):
        from timing import timed_blocks

        a = source([1, 2, 3, 4, 1000000])
        run(exe, a, self.out, True)
        clock = Clock()
        clock.receipt(0, 0, 0)
        clock.add(0, 0)
        clock.add(1000000, 1000000000)
        blocks = list(
            timed_blocks(self.out, clock, 0, [(0, 2, 2, 2100), (3, 1, 4, 4200)])
        )
        self.assertEqual(blocks[0]["host_ns"].tolist(), [1100, 2100, -1, 4200])
        self.assertEqual(blocks[0]["utc_ns"].tolist(), [1000, 2000, 3000, 4000])
        self.assertEqual(blocks[-1]["utc_ns"].tolist(), [1000000000])

    def test_crossing(self):
        tracker = Tracks()
        for i in range(20):
            a = ([4 * i, 40], [80 - 4 * i, 41])
            rows = tracker.update(i, [] if i == 8 else a)
        self.assertEqual(len(rows), 2)
        self.assertAlmostEqual(rows[0][3], 4)
        self.assertAlmostEqual(rows[1][3], -4)

    def test_replay_identical(self):
        rng = np.random.default_rng(24)
        a = noise(rng, 100000, 50000)
        a = a[a[:, 0].argsort(kind="stable")]
        for i in [0, 1]:
            run(exe, a, self.out.with_suffix(f".{i}"), True, adaptive=True)
        with (
            h5py.File(self.out.with_suffix(".0")) as f,
            h5py.File(self.out.with_suffix(".1")) as g,
        ):
            for name in f:
                np.testing.assert_equal(f[name][:], g[name][:])


if __name__ == "__main__":
    unittest.main(verbosity=2)
