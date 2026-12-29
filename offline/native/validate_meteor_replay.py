"""Ground-truth meteor replay through the live detector and production HDF5 writer."""

import argparse
from dataclasses import dataclass
import json
from pathlib import Path
import subprocess
import struct
import sys
import tempfile

import h5py
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
from scientific import ScientificRecording


BIN_US = 20_000
PRE_BINS, POST_BINS = 2, 3


@dataclass(frozen=True)
class Track:
    segment: int
    first: int
    last: int
    x: int
    y: int
    step: float
    skip: tuple = ()

    def position(self, number):
        return self.x + int((number - self.first) * self.step), self.y


def fixture(executable, pre_bins, post_bins, raw_validation=None):
    tracks = [
        Track(0, 5, 14, 60, 80, 30),                       # 1,500 px/s
        Track(0, 5, 14, 80, 130, 1, (9,)),                 # 50 px/s, one missing bin
        Track(1, 5, 19, 200, 250, 6),                     # crossing at the same pixel
        Track(1, 5, 19, 284, 250, -6),
        Track(2, 5, 13, 60, 320, 2),                      # ends after a long gap
        Track(2, 22, 33, 94, 320, 2),                     # reset clips the trailing window
        Track(3, 5, 2004, 100, 90, 0.5),                  # 40 seconds, exceeds the ring
    ]
    original, expected = [], []
    with tempfile.TemporaryFile(mode="w+t") as stream:
        stream.write(f"{pre_bins * BIN_US} {post_bins * BIN_US}\n")
        for segment, count in enumerate((25, 30, 34, 2012, 25)):
            truth = [track for track in tracks if track.segment == segment]
            for number in range(count):
                start = number * BIN_US
                events = [(start + i * 400, 3 + i * 7, 680 + i % 30, i % 2)
                          for i in range(32)]
                # A persistent isolated hot pixel and a bright stationary
                # cluster occur in every scene, including the negative control.
                events.extend((start + 2000 + i * 20, 1200, 650, i % 2) for i in range(20))
                centers = [(1000, 480)]
                centers.extend(t.position(number) for t in truth
                               if t.first <= number <= t.last and number not in t.skip)
                for x, y in centers:
                    for i in range(24):
                        dx, dy = [(0, 0), (1, 0), (0, 1), (1, 1), (2, 0), (0, 2)][i % 6]
                        events.append((start + 3000 + i * 25, x + dx, y + dy, i % 2))
                events += [(start + 11_111, 1279, 719, 0)] * 2
                events.sort(key=lambda e: e[0])
                stream.write(f"{segment} {number} {start} {start + BIN_US - 1} {len(events)}\n")
                selected = any(max(0, t.first - pre_bins) <= number <= t.last + post_bins for t in truth)
                for event in events:
                    stream.write(" ".join(map(str, event)) + "\n")
                    row = (segment, len(original), *event)
                    original.append(row)
                    if selected:
                        expected.append(row)
        stream.seek(0)
        with tempfile.TemporaryDirectory(prefix="ebc-meteor-replay-") as directory:
            output = Path(directory) / "meteor.h5"
            result = subprocess.run([executable, output, "--replay-meteors"],
                                    stdin=stream, text=True, capture_output=True, timeout=60)
            if result.returncode:
                raise RuntimeError(result.stderr or result.stdout)
            metrics = json.loads(result.stdout)
            recording = ScientificRecording(output)
            rows, fits = recording.meteor_tracks()
            final = [(row, fit) for row, fit in zip(rows, fits) if row[6] != 0]
            matched = set()
            velocity_errors, position_errors = [], []
            for track in tracks:
                choices = [(i, row, fit) for i, (row, fit) in enumerate(final)
                           if i not in matched and row[1] == track.segment
                           and row[2] // BIN_US == track.first and row[3] // BIN_US == track.last]
                if not choices:
                    continue
                velocity = track.step * 1_000_000 / BIN_US
                index, row, fit = min(choices, key=lambda item: abs(item[2][2] - velocity))
                matched.add(index)
                velocity_errors.append(float(np.hypot(fit[2] - velocity, fit[3])))
                x, y = track.position(track.last)
                position_errors.append(float(np.hypot(fit[0] - x, fit[1] - y)))
            metrics.update(recall=f"{len(matched)}/{len(tracks)}", false_tracks=len(final) - len(matched),
                           max_velocity_error_px_s=max(velocity_errors, default=-1),
                           max_position_error_px=max(position_errors, default=-1))
            assert len(matched) == len(tracks) and len(final) == len(tracks), (metrics, final)
            assert max(velocity_errors) < 12 and max(position_errors) < 2, metrics
            assert all(row[4] >= 3 for row, _ in final)
            assert any(row[1] == 2 and row[6] == 2 for row, _ in final), final
            actual = []
            for block in recording.blocks():
                actual.extend((block["segment"], block["source_index"] + i, *event)
                              for i, event in enumerate(block["events"].tolist()))
            np.testing.assert_array_equal(actual, expected)
            assert len(actual) == len({row[1] for row in actual})
            windows = recording.trigger_windows()
            assert np.all((windows[windows[:, 0] == 3, 6] & 1) != 0)
            assert len(windows[windows[:, 0] == 3]) > 20, "long track must stream prefixes"
            if post_bins:
                assert np.any((windows[windows[:, 0] == 2, 6] & 8) != 0), "reset tail must be marked truncated"
            links = recording.trigger_window_audit()["window_candidates"]
            crossing_rows = np.flatnonzero(windows[:, 0] == 1)
            assert any(len(np.unique(links[links[:, 0] == index, 1])) == 2 for index in crossing_rows)
            assert metrics["peak_ring_bytes"] < 512 * 1024 and len(original) * 16 > 512 * 1024
            assert 0 < metrics["peak_writer_queue_bytes"] <= 8 * 1024 * 1024
            metrics.update(written_events=len(actual), windows=len(windows), pre_bins=pre_bins, post_bins=post_bins)
            print(json.dumps(metrics, sort_keys=True))
            if raw_validation:
                verify_evt3(Path(directory), original, expected, *raw_validation)


def verify_evt3(directory, original, expected, raw_replay, header_input, base_profile):
    """Encode the crossing scene as EVT3 using a locally authorized header."""
    with header_input.open("rb") as source:
        header = bytearray()
        while len(header) < 16_384:
            line = source.readline(4096)
            if not line.startswith(b"%"):
                raise ValueError("expected Metavision RAW header")
            if not line.startswith((b"% date ", b"% serial_number ")):
                header.extend(line)
            if line == b"% end\n":
                break
        else:
            raise ValueError("missing RAW header terminator")
    if b"EVT3;height=720;width=1280" not in header:
        raise ValueError("the crossing fixture requires a 1280x720 EVT3 RAW header")
    scene = [row for row in original if row[0] == 1]
    first_source = scene[0][1]
    payload = bytearray()
    high = -1
    trigger_reference = [(65535, 0, 1), (65536, 1, 0), (65536, 1, 0), (66536, 0, 0)]
    words = [(time, (y, 0x2000 | (polarity << 11) | x)) for _, _, time, x, y, polarity in scene]
    words.extend((time, (0xA000 | (channel << 8) | polarity,))
                 for time, channel, polarity in trigger_reference)
    for time, encoding in sorted(words, key=lambda item: item[0]):
        if time >> 12 != high:
            high = time >> 12
            payload.extend(struct.pack("<H", 0x8000 | high))
        payload.extend(struct.pack("<H", 0x6000 | (time & 4095)))
        payload.extend(struct.pack("<" + "H" * len(encoding), *encoding))
    raw = directory / "synthetic-crossing.raw"
    raw.write_bytes(header + payload)
    profile = json.loads(base_profile.read_text())
    profile = profile.get("profile", profile)
    profile.update(id="meteor-fireball", name="Meteor EVT3 validation", kind="meteor", builtin=False)
    profile["detection"].update(spatial_radius_px=4, temporal_radius_us=5000, minimum_neighbours=3,
        cluster_radius_px=4, minimum_unique_pixels=5, minimum_cluster_events=10, bin_us=BIN_US, polarity="both")
    profile["recording"].update(pre_trigger_us=PRE_BINS * BIN_US, post_trigger_us=POST_BINS * BIN_US)
    profile_path = directory / "meteor.json"
    profile_path.write_text(json.dumps(profile))
    output = directory / "evt3-crossing.h5"
    result = subprocess.run([raw_replay, raw, profile_path, output], text=True, capture_output=True, timeout=30)
    if result.returncode:
        raise RuntimeError(result.stderr or result.stdout)
    recording = ScientificRecording(output)
    np.testing.assert_array_equal(recording.external_triggers()[:, 1:4], trigger_reference)
    rows, fits = recording.meteor_tracks()
    final = fits[rows[:, 6] != 0]
    assert len(final) == 2 and np.allclose(sorted(final[:, 2]), [-300, 300], atol=1)
    actual = []
    for block in recording.blocks():
        actual.extend((block["source_index"] + i, *event)
                      for i, event in enumerate(block["events"].tolist()))
    np.testing.assert_array_equal(actual, [(source - first_source, *event)
                                 for segment, source, *event in expected if segment == 1])
    print(f"EVT3 RAW crossing replay: two tracks, {len(actual)} exact selected events and four exact trigger edges")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable")
    parser.add_argument("--raw-replay", nargs=3, metavar=("REPLAY_EXE", "HEADER_RAW", "BASE_PROFILE"), type=Path)
    args = parser.parse_args()
    fixture(args.executable, PRE_BINS, POST_BINS, args.raw_replay)
    fixture(args.executable, 0, 0)
