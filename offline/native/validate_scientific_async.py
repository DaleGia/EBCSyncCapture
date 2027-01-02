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


class UnfilteredReplay:
    def __init__(self, history=2_000_000, pre=0, post=0):
        self.commands = [f"{history} {pre} {post}"]
        self.reference = []
        self.source = 0
        self.segment = 0

    def start(self, segment):
        self.segment = segment
        self.sequence = 0
        self.commands.append(f"S {segment} {self.source}")

    def block(self, begin, end, events):
        self.commands.append(f"B {self.sequence} {self.source} {begin} {end} {len(events)}")
        for event in events:
            self.commands.append(" ".join(map(str, event)))
            self.reference.append((self.segment, self.source, *event))
            self.source += 1
        self.sequence += 1

    def window(self, candidate, timestamp):
        self.commands.append(f"T {candidate} {timestamp}")

    def watermark(self, end):
        self.commands.append(f"W {end}")

    def end(self, end, reason=1):
        self.commands.append(f"E {end} {self.source} {reason}")

    def write(self, path):
        subprocess.run([exe, path, "--replay-windows"], text=True,
                       input="\n".join(self.commands) + "\n", check=True)

    def select(self, segment, begin, end):
        return [row for row in self.reference if row[0] == segment and begin <= row[2] < end]


class ScientificAsyncWriterTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.path = Path(temporary.name) / "triggered.h5"

    def assert_reopened_events(self, expected):
        actual = []
        for block in ScientificRecording(self.path).blocks():
            actual.extend((block["segment"], block["source_index"] + offset, *event.tolist())
                          for offset, event in enumerate(block["events"]))
        self.assertEqual(len(actual), len(expected))
        np.testing.assert_array_equal(actual, expected)

    def test_exact_60370_after_ring_eviction(self):
        replay = UnfilteredReplay(history=35_000, pre=20_000, post=30_000)
        replay.start(0)
        counts = [12, 9800, 10150, 10320, 10100, 9950, 10050, 13]
        for number, count in enumerate(counts, start=100):
            begin = number * 10_000
            events = [(begin + 9999 * i // (count - 1), (i * 17) % 1280,
                       (i * 29) % 720, i % 2) for i in range(count)]
            events[1] = events[0]  # Same tuple, distinct original source indices.
            replay.block(begin, begin + 9999, events)
            if number == 103:
                replay.window(41, begin + 1234)
            replay.watermark(begin + 10_000)
        replay.end(1_080_000)
        replay.write(self.path)
        expected = replay.select(0, 1_010_000, 1_070_000)
        self.assertEqual(len(expected), 60_370)
        self.assert_reopened_events(expected)
        with h5py.File(self.path) as handle:
            np.testing.assert_array_equal(handle["detections/windows"][:],
                [[0, 1010000, 1070000, 1070000, 12, 60382, 17, 0, 1]])
            np.testing.assert_array_equal(handle["detections/window_candidates"][:], [[0, 41]])
            self.assertEqual(len(handle["detections/missing_coverage"]), 0)

    def test_overlap_late_trigger_empty_bin_and_reset(self):
        replay = UnfilteredReplay(post=10_000)
        replay.start(0)
        replay.block(0, 49_999, [(i, i // 10_000, 719, (i // 10_000) % 2)
                                 for i in (0, 9999, 10000, 20000, 30000, 39999, 40000)])
        replay.window(9, 0)
        replay.window(10, 20_000)  # adjacent half-open windows
        replay.window(16, 10_000)  # overlapping delayed candidate
        replay.watermark(40_000)
        replay.window(11, 30_000)  # overlap an already written window
        replay.watermark(50_000)
        replay.end(50_000, reason=2)

        replay.start(1)
        replay.block(0, 49_999, [(0, 0, 0, 1), (49_999, 1279, 719, 0)])
        replay.window(12, 10_000)
        replay.watermark(30_000)  # fully observed, zero selected events
        replay.window(13, 40_000)
        replay.end(50_000, reason=2)

        replay.start(2)
        replay.block(0, 9_999, [(0, 0, 719, 0)])
        replay.source += 3  # Lost source indices with a known temporal hole.
        replay.block(20_000, 29_999, [(20_000, 1279, 0, 1)])
        replay.window(14, 0)
        replay.window(15, 20_000)
        replay.end(30_000, reason=1)

        replay.write(self.path)
        self.assert_reopened_events(replay.select(0, 0, 50_000) +
                                    replay.select(1, 40_000, 50_000) +
                                    replay.select(2, 0, 30_000))
        audit = ScientificRecording(self.path).trigger_window_audit()
        with h5py.File(self.path) as handle:
            windows = handle["detections/windows"][:]
            np.testing.assert_array_equal(windows[:, :4], [
                [0, 0, 40_000, 40_000], [0, 30_000, 50_000, 50_000],
                [1, 10_000, 30_000, 30_000], [1, 40_000, 60_000, 50_000],
                [2, 0, 40_000, 30_000],
            ])
            self.assertEqual(windows[2, 4], windows[2, 5])
            self.assertEqual(windows[3, 7], 2)
            np.testing.assert_array_equal(audit["window_candidates"],
                [[0, 9], [0, 10], [0, 16], [1, 11], [2, 12], [3, 13], [4, 14], [4, 15]])
            np.testing.assert_array_equal(audit["missing_coverage"],
                [[3, 50_000, 60_000, -1, -1], [4, 10_000, 20_000, -1, -1],
                 [4, 9_999, 20_001, 10, 13],
                 [4, 30_000, 40_000, -1, -1]])

    def test_receipt_batch_preserves_rows_and_clock_step(self):
        subprocess.run([exe, self.path, "--receipt-batches"], check=True)
        with h5py.File(self.path) as handle:
            rows = [[0, 0, 4, 30_000, 1_000_000, 1_800_000_000_030_000_000]]
            rows.extend([0, i + 4, 1, 31_000 + i, 1_001_000 + 1000 * i,
                         1_800_000_000_030_001_000 + 1000 * i + (500_000_000 if i >= 64 else 0)]
                        for i in range(129))
            np.testing.assert_array_equal(handle["timing/system"][:], rows)
            np.testing.assert_array_equal(handle["timing/host_clock_steps"][:],
                                          [[0, 68, 1000, 500_001_000]])
            np.testing.assert_array_equal(handle["events/external_triggers"][:],
                                          [[0, 31_031, 0, 1, 1_032_000]])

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

        audit = ScientificRecording(self.path).incomplete_writer_audit()
        self.assertEqual(audit["reason"], "scientific writer queue capacity exceeded")
        self.assertEqual((audit["rejected_commands"], audit["rejected_payload_events"]), (1, 4))
        self.assertFalse(audit["tail_coverage_known"])
        self.assertEqual(audit["abandoned"], [
            {"kind": "continuous_payload", "segment": 0, "first_source_index": 0,
             "last_source_index_exclusive": 4, "first_camera_us": 0,
             "last_camera_us_inclusive": 30_000}])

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
        host = np.concatenate([item["host_ns"] for item in blocks])
        np.testing.assert_array_equal(host, 1_800_000_000_000_000_000 + events[:, 0] * 1000)
        np.testing.assert_array_equal(
            recording.trigger_windows(),
            [[0, 10000, 20000, 20000, 1, 3, 17, 0, 1]],
        )


if __name__ == "__main__":
    unittest.main(verbosity=2)
