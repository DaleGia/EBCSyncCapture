import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import h5py
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
from scientific import ScientificRecording


exe = sys.argv.pop(1)


class ScientificAsyncWriterTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.path = Path(temporary.name) / "triggered.h5"

    def test_exact_windows_and_empty_coverage(self):
        subprocess.run([exe, self.path], check=True)
        self.assertTrue(self.path.exists())
        self.assertFalse(Path(str(self.path) + ".partial").exists())
        with h5py.File(self.path) as handle:
            self.assertEqual(handle.attrs["complete"], b"yes")
            self.assertIn(
                b"async-test",
                handle["camera/configuration"].attrs["current_json"],
            )
            np.testing.assert_array_equal(
                handle["timing/segments"][:], [[0, 0, 0, 0, 4]]
            )
            blocks = handle["events/blocks"][:].astype("i8")
            self.assertEqual(blocks.shape, (2, 7))
            self.assertEqual(blocks[:, 2:4].tolist(), [[1, 2], [3, 0]])
            packed = handle["events/data"][:].astype("i8")
            self.assertEqual(packed[:, 0].tolist(), [914, 914])
            self.assertEqual((packed[:, 1] >> 15).tolist(), [1, 0])
            np.testing.assert_array_equal(
                handle["timing/system"][:],
                [[0, 0, 4, 30000, 1000000, 1800000000030000000]],
            )
            sentinel = np.iinfo(np.int64).min
            np.testing.assert_array_equal(
                handle["timing/gnss"][:],
                [[900000, 1800000000000000000, -1, 1,
                  sentinel, sentinel, sentinel]],
            )
            np.testing.assert_array_equal(
                handle["timing/pps"][:],
                [[0, 10000, 1800000000010000000, 5000, 999998, -2, 2]],
            )
            np.testing.assert_array_equal(
                handle["detections/event_ranges"][:],
                [[0, 10000, 20000, 1, 3], [0, 20000, 30000, 3, 3]],
            )
            np.testing.assert_array_equal(
                handle["detections/windows"][:],
                [
                    [0, 10000, 20000, 20000, 1, 3, 17, 0, 1],
                    [0, 20000, 30000, 30000, 3, 3, 17, 0, 1],
                ],
            )
        self.assertEqual(ScientificRecording(self.path).trigger_windows().shape,
                         (2, 9))

    def test_overload_fails_closed(self):
        subprocess.run([exe, self.path, "--overload"], check=True)
        self.assertFalse(self.path.exists())
        partial = Path(str(self.path) + ".partial")
        self.assertTrue(partial.exists())
        with h5py.File(partial) as handle:
            self.assertEqual(handle.attrs["complete"], b"no")

    def test_upstream_abort_fails_closed(self):
        subprocess.run([exe, self.path, "--abort"], check=True)
        self.assertFalse(self.path.exists())
        partial = Path(str(self.path) + ".partial")
        self.assertTrue(partial.exists())
        with h5py.File(partial) as handle:
            self.assertEqual(handle.attrs["complete"], b"no")

    def test_continuous_block_is_exact(self):
        subprocess.run([exe, self.path, "--continuous"], check=True)
        recording = ScientificRecording(self.path)
        blocks = list(recording.blocks())
        self.assertEqual(sum(len(item["events"]) for item in blocks), 4)
        events = np.concatenate([item["events"] for item in blocks])
        self.assertEqual(events[:, 0].tolist(), [0, 10000, 15000, 30000])
        self.assertEqual(events[:, 1].tolist(), [1, 914, 914, 3])
        self.assertEqual(events[:, 2].tolist(), [2, 605, 605, 4])
        self.assertEqual(events[:, 3].tolist(), [0, 1, 0, 1])
        np.testing.assert_array_equal(
            recording.trigger_windows(),
            [[0, 10000, 20000, 20000, 1, 3, 17, 0, 1]],
        )


if __name__ == "__main__":
    unittest.main(verbosity=2)
