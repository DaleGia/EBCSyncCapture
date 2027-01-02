import tempfile
import unittest
from dataclasses import replace
from pathlib import Path

import numpy as np

from archive import Archive, interpolate, pulses, read, utc_ns
from diagnostics import Monitor, report, simulate
from replay import Profile, Surface, Tracker, profiles, replay, synthetic


class Tests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.path = Path(temp.name) / "sample.h5"

    def test_clock(self):
        self.assertEqual(utc_ns(1700000000, 250000000), 1700000000250000000)
        p = pulses([5000000, 6000003, 7000005], [0, -1, 2000000000])
        self.assertEqual(p[:, 2:].tolist(), [[0, 0], [3, 1], [2, 1]])
        self.assertEqual(interpolate(np.array([6000100]), p)[0], -1)
        t = np.arange(10000, dtype=np.int64) * 1000002
        u = 1700000000000000000 + np.arange(10000, dtype=np.int64) * 10**9
        np.testing.assert_equal(
            interpolate(t[:-1] + 500001, pulses(t, u)), u[:-1] + 500000000
        )
        for j in (2, 3):
            v = u.copy()
            v[j] = -1
            self.assertEqual(interpolate(np.array([t[j] + 5]), pulses(t, v))[0], -1)

    def test_archive(self):
        a = np.array(
            [[t, 1279, 719, 1] for t in [0, 0, 9999, 10000, 65535, 65536, 1000000]]
        )
        with Archive(self.path, {}) as f:
            for sid in (0, 1):
                f.segment(sid, 0, sid * 2000000, pulses([0, 1000000], [0, 1000000000]))
                f.append(a, 0, (123, 1000000001))
        blocks = list(read(self.path))
        np.testing.assert_equal(
            np.vstack([v["events"] for v in blocks]), np.vstack((a, a))
        )
        for b in blocks:
            t = b["events"][:, 0]
            np.testing.assert_equal(b["gnss_ns"], t * 1000)
            np.testing.assert_equal(b["host_ns"], t * 1000 + 1)
            np.testing.assert_equal(b["session_us"], t + b["segment"] * 2000000)
        with self.assertRaises(FileExistsError):
            Archive(self.path, {})

    def test_full_bins(self):
        counts = [1, 9800, 10150, 10320, 10100, 9950, 10050, 1]
        ts = np.repeat(np.arange(100, 108) * 10000, counts)
        a = np.column_stack(
            (ts, np.zeros(len(ts), int), np.zeros(len(ts), int), np.arange(len(ts)) % 2)
        )
        replay(a, self.path, Profile(pre_us=20000, post_us=30000), forced=[103])
        saved = np.vstack([b["events"] for b in read(self.path)])
        self.assertEqual(len(saved), 60370)
        np.testing.assert_equal(saved, a[1:-1])

    def test_overlap(self):
        a = synthetic()
        replay(a, self.path, forced=[139, 141])
        saved = np.vstack([b["events"] for b in read(self.path)])
        np.testing.assert_equal(saved, a[(a[:, 0] >= 1290000) & (a[:, 0] < 1670000)])

    def test_failure(self):
        with self.assertRaises(BufferError):
            replay(synthetic(), self.path, limit=1)
        with self.assertRaises(ValueError):
            list(read(self.path))

    def test_profiles(self):
        a = synthetic()
        for p in profiles.values():
            path = self.path.with_suffix(".json")
            p.save(path)
            self.assertEqual(Profile.load(path), p)
        p = profiles["night"]
        with self.assertRaises(ValueError):
            replace(p, neighbours=100)
        hits = replay(a, self.path, p)
        self.assertEqual(len(hits), 1)
        self.assertLess(np.linalg.norm(np.array(hits[0][-2:]) - [914, 605]), 1)
        self.assertTrue(
            replay(
                synthetic(True), self.path.with_suffix(".meteor"), profiles["meteor"]
            )
        )
        track = Tracker()
        self.assertFalse(any(track.update(k, 1, 1) for k in range(10)))

    def test_reference(self):
        rng = np.random.default_rng(2)
        a = rng.integers([0, 0, 0, 0], [100, 8, 8, 2], (500, 4))
        a = a[a[:, 0].argsort(kind="stable")]
        for pol in [-1, 0, 1]:
            s = Surface(8, 8, 2, 5, 3, pol)
            expected = []
            for k, (t, x, y, p) in enumerate(a):
                other = {
                    (i, j)
                    for u, i, j, q in a[:k]
                    if t - u <= 5
                    and pol in (-1, q)
                    and 0 < (i - x) ** 2 + (j - y) ** 2 <= 4
                }
                expected.append(pol in (-1, p) and len(other) >= 3)
            np.testing.assert_equal(np.r_[s.mask(a[:213]), s.mask(a[213:])], expected)

    def test_monitor(self):
        m = Monitor()
        self.assertEqual(
            [m.sample(x, 0, 2000, 100)[0] for x in (0, 51, 49, 40, 251, 1050, 0)],
            [0, 1, 1, 0, 2, 3, 0],
        )
        self.assertIn("protect", m.sample(0, 0.95, 100, 20, "adaptive")[1])
        self.assertIn("reduce", m.sample(0, 0.95, 100, 20, "adaptive", False)[1])
        self.assertIn("failed", m.sample(0, 0, 100, 20, writer_failed=True)[1])

    def test_pid(self):
        rows = list(simulate())
        self.assertTrue(all(abs(r["rate"] / 1e6 - 1) < 0.1 for r in rows[-20:]))
        self.assertTrue(
            all(r["bias"] == r["requested"] and r["frozen"] for r in rows[80:83])
        )
        report(self.path)

    def test_reset(self):
        with self.assertRaises(ValueError):
            replay(synthetic()[::-1].copy(), self.path)


if __name__ == "__main__":
    unittest.main(verbosity=2)
