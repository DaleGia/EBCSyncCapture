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


class ScientificWriterTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.path = Path(temporary.name) / "observation.h5"

    def test_exact_cross_language_round_trip(self):
        subprocess.run([exe, self.path], check=True)
        self.assertTrue(self.path.exists())
        self.assertFalse(Path(str(self.path) + ".partial").exists())
        expected_groups = {
            "events",
            "timing",
            "camera",
            "processing",
            "performance",
            "detections",
            "observation",
        }
        with h5py.File(self.path) as handle:
            self.assertEqual(handle.attrs["schema"], b"EBC-scientific-1")
            self.assertEqual(handle.attrs["complete"], b"yes")
            self.assertEqual(set(handle), expected_groups)
            self.assertEqual(handle["performance/detection_gaps"][:].shape, (0, 6))
            self.assertEqual(handle["performance/overload_changes"][:].shape, (0, 7))
            blocks = handle["events/blocks"][:].astype("i8")
            packed = handle["events/data"][:].astype("i8")
            self.assertEqual(packed[:4, 2].tolist(), [0, 0, 65535, 0])
            self.assertEqual(blocks[:2, 3:5].tolist(), [[3, 0], [1, 65536]])
            reconstructed = []
            sources = []
            for segment, offset, source, count, base, coverage_begin, coverage_end in blocks:
                self.assertLessEqual(coverage_begin, coverage_end)
                if count == 0:
                    self.assertEqual((source, coverage_begin, coverage_end), (12, 80000, 90000))
                    continue
                x, yp, dt = packed[offset : offset + count].T
                self.assertLessEqual(int(dt.max()), 65535)
                reconstructed.append(
                    np.column_stack((
                        np.full(count, segment),
                        base + dt,
                        x,
                        yp & 32767,
                        yp >> 15,
                    ))
                )
                sources.extend(range(source, source + count))
            expected = np.array(
                [
                    [0, 0, 0, 0, 0],
                    [0, 0, 1279, 719, 1],
                    [0, 65535, 10, 20, 1],
                    [0, 65536, 11, 21, 0],
                    [0, 70000, 914, 605, 1],
                    [0, 70000, 914, 605, 0],
                    [1, 5, 1, 2, 0],
                    [1, 10, 3, 4, 1],
                ],
                dtype="i8",
            )
            np.testing.assert_array_equal(np.vstack(reconstructed), expected)
            self.assertEqual(sources, [0, 1, 2, 3, 10, 11, 12, 13])
            np.testing.assert_array_equal(
                handle["timing/segments"][:],
                [[0, 0, 0, 0, 12], [1, 5, 100000, 12, 14]],
            )
            self.assertEqual(handle["timing/gnss"][:].shape, (1, 7))
            self.assertEqual(handle["camera/bias_history"][:].shape, (1, 6))
            np.testing.assert_array_equal(
                handle["camera/configuration/history"][:], [[0, 0]]
            )
            self.assertEqual(handle["processing/statistics"][:].shape, (1, 8))
            np.testing.assert_array_equal(
                handle["processing/filter_configuration/history"][:], [[0, 1]]
            )
            self.assertEqual(handle["detections/candidates"][:].shape, (1, 8))
            self.assertEqual(handle["detections/event_ranges"][:].shape, (1, 5))
            np.testing.assert_array_equal(
                handle["detections/windows"][:],
                [[0, 0, 90000, 90000, 0, 12, 17, 0, 1]],
            )
            self.assertIn(
                b"synthetic", handle["camera/configuration"].attrs["current_json"]
            )
            np.testing.assert_array_equal(
                handle["detections/candidates"][:],
                [[0, 70000, 914, 605, 80, 24, 10000, 1]],
            )
            np.testing.assert_array_equal(
                handle["detections/event_ranges"][:], [[0, 0, 90000, 0, 12]]
            )

        recording = ScientificRecording(self.path)
        np.testing.assert_array_equal(recording.external_triggers(), [
            [-1, 0, 0, 1, 100], [0, 65535, 2, 1, 101], [0, 65536, 2, 0, 102],
            [0, 65536, 2, 0, 102], [1, 5, 1, 1, 103],
        ])
        decoded = list(recording.blocks())
        nonempty = [block for block in decoded if len(block["events"])]
        first_segment = np.vstack(
            [block["events"] for block in nonempty if block["segment"] == 0]
        )
        first_utc = np.concatenate(
            [block["utc_ns"] for block in nonempty if block["segment"] == 0]
        )
        np.testing.assert_array_equal(first_utc, 1800000000000000000 + first_segment[:, 0] * 1000)
        self.assertTrue(all(
            np.all(block["utc_uncertainty_ns"] == 5000)
            for block in nonempty
            if block["segment"] == 0
        ))
        reset = [block for block in nonempty if block["segment"] == 1][0]
        self.assertFalse(reset["utc_valid"].any())
        self.assertEqual(reset["utc_quality"].tolist(), [0, 0])
        self.assertEqual(reset["session_us"].tolist(), [100000, 100005])
        first_block = nonempty[0]
        np.testing.assert_array_equal(
            first_block["host_ns"],
            1800000000000000000 + first_block["events"][:, 0] * 1000,
        )
        anchor_utc, anchor_error, anchor_valid, quality = ScientificRecording._pps_time(
            np.array([500000, 1000000], dtype="i8"),
            np.array(
                [
                    [0, 0, 1800000000000000000, 5000, 0, 0, 1],
                    [0, 1000000, 1800000001000000000, 6000, 1000000, 0, 2],
                ],
                dtype="i8",
            ),
            with_quality=True,
        )
        self.assertEqual(anchor_utc.tolist(), [1800000000500000000, 1800000001000000000])
        self.assertEqual(anchor_error.tolist(), [6000, 6000])
        self.assertEqual(anchor_valid.tolist(), [True, True])
        self.assertEqual(quality.tolist(), [5, 2])

        host, host_valid = ScientificRecording._host_time(
            np.array([0, 500, 1000], dtype="i8"),
            np.array(
                [
                    [0, 0, 1, 0, 1000000, 1800000000000000000],
                    [0, 1, 1, 1000, 2000000, 1800000000001000000],
                ],
                dtype="i8",
            ),
        )
        self.assertEqual(host_valid.tolist(), [True, True, True])
        self.assertEqual(
            host.tolist(),
            [1800000000000000000, 1800000000000500000, 1800000000001000000],
        )
        _, stepped_valid = ScientificRecording._host_time(
            np.array([500], dtype="i8"),
            np.array(
                [
                    [0, 0, 1, 0, 1000000, 1800000000000000000],
                    [0, 1, 1, 1000, 2000000, 1800000000004000000],
                ],
                dtype="i8",
            ),
        )
        self.assertEqual(stepped_valid.tolist(), [False])

        collision = subprocess.run([exe, self.path], capture_output=True)
        self.assertNotEqual(collision.returncode, 0)
        with h5py.File(self.path) as handle:
            self.assertEqual(handle["events/data"].shape[0], 8)

    def test_incomplete_file_is_only_partial(self):
        subprocess.run([exe, self.path, "--leave-partial"], check=True)
        partial = Path(str(self.path) + ".partial")
        self.assertFalse(self.path.exists())
        self.assertTrue(partial.exists())
        with h5py.File(partial) as handle:
            self.assertEqual(handle.attrs["complete"], b"no")
        with self.assertRaisesRegex(ValueError, "incomplete"):
            list(ScientificRecording(self.path).blocks())

    def test_clock_model_simulated_pps_match(self):
        run = subprocess.run([exe, self.path, "--timing-model"], check=True,
                             capture_output=True, text=True)
        model = [list(map(int, line.split(","))) for line in run.stdout.splitlines()]
        reader = ScientificRecording(self.path)
        rows = []
        for block in reader.blocks():
            for i, event in enumerate(block["events"]):
                self.assertTrue(block["host_valid"][i])
                self.assertEqual(block["utc_valid"][i], block["utc_ns"][i] >= 0)
                self.assertEqual(block["utc_uncertainty_ns"][i],
                                 5000 if block["utc_valid"][i] else -1)
                rows.append([block["segment"], event[0], block["session_us"][i],
                             block["host_ns"][i], block["utc_ns"][i]])
        np.testing.assert_array_equal(rows, model)
        np.testing.assert_array_equal(reader.host_clock_steps(),
                                      [[0, 1, 2_500_000_000, 2_520_000_000]])
        self.assertEqual(len(reader.external_triggers()), 5)

    def test_missing_pps_bounds_interpolation_and_uncertainty(self):
        epoch = 1_800_000_000_000_000_000
        anchors = np.array([[0, 0, epoch, 5000, 0, 0, 2],
                            [0, 2_000_000, epoch + 2_000_000_000, 6000, 0, 0, 2],
                            [0, 13_000_000, epoch + 13_000_000_000, 7000, 0, 0, 2]], dtype="i8")
        utc, error, valid, quality = ScientificRecording._pps_time(
            np.array([1_000_000, 5_000_000, 13_000_000], dtype="i8"), anchors, with_quality=True)
        self.assertEqual(utc.tolist(), [epoch + 1_000_000_000, -1, epoch + 13_000_000_000])
        self.assertEqual(error.tolist(), [11000, -1, 7000])
        self.assertEqual(valid.tolist(), [True, False, True])
        self.assertEqual(quality.tolist(), [5, 0, 2])

    def test_open_live_segment_prevents_publication(self):
        result = subprocess.run(
            [exe, self.path, "--leave-open-segment"], capture_output=True
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse(self.path.exists())
        partial = Path(str(self.path) + ".partial")
        self.assertTrue(partial.exists())
        with h5py.File(partial) as handle:
            self.assertEqual(handle.attrs["complete"], b"no")

    def test_publication_collision_keeps_closed_file_private(self):
        result = subprocess.run([exe, self.path, "--publication-collision"], capture_output=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertTrue(self.path.is_dir())
        self.assertEqual(list(self.path.iterdir()), [])
        partial = Path(str(self.path) + ".partial")
        self.assertTrue(partial.is_file())
        with self.assertRaisesRegex(ValueError, "incomplete"):
            list(ScientificRecording(partial).blocks())

    def test_reader_rejects_missing_required_dataset(self):
        subprocess.run([exe, self.path], check=True)
        with h5py.File(self.path, "r+") as handle:
            del handle["timing/pps"]
        with self.assertRaisesRegex(ValueError, "datasets"):
            list(ScientificRecording(self.path).blocks())


if __name__ == "__main__":
    unittest.main(verbosity=2)
