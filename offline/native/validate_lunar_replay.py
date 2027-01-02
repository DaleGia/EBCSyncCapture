"""Measure stationary synthetic injections through the production coordinator/writer."""

import argparse
from collections import defaultdict
from dataclasses import dataclass
from pathlib import Path
import sys
import json
import subprocess
import struct
import tempfile

import h5py
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
from scientific import ScientificRecording

ENVIRONMENTS = ("noise", "hot_pixels", "seeing", "pointing")
WIDTH, HEIGHT = 1280, 720
CENTER = np.array([914, 605])
COUNTS = (6, 12, 24, 48, 80)
DURATIONS = (500, 1000, 3000, 8000)
SLOT_US = 450_000


@dataclass
class Injection:
    onset: int
    count: int
    duration: int
    label: int
    reference: bool = False
    off_tail: bool = True


def poisson_times(rng, end, rate):
    times = rng.integers(0, end, rng.poisson(rate * end / 1e6))
    return np.sort(times)


def noise(rng, scene, end):
    times = poisson_times(rng, end, 5000)
    yield from zip(times, rng.integers(0, WIDTH, len(times)),
                   rng.integers(0, HEIGHT, len(times)), rng.integers(0, 2, len(times)))
    if scene == "hot_pixels":
        for x, y in [(120, 210), (121, 210), (630, 92), (1120, 455)]:
            times = poisson_times(rng, end, 380)
            yield from zip(times, [x] * len(times), [y] * len(times), rng.integers(0, 2, len(times)))
    if scene == "seeing":
        for x, y in [(210, 310), (699, 127), (1050, 542)]:
            times = poisson_times(rng, end, 250)
            x0 = x + 1.5 * np.sin(times / 28_000)
            y0 = y + 1.5 * np.cos(times / 33_000)
            xx = np.rint(rng.normal(x0, .9)).astype(int)
            yy = np.rint(rng.normal(y0, .9)).astype(int)
            yield from zip(times, xx, yy, rng.integers(0, 2, len(times)))
    if scene == "pointing":
        # Coherent ramps across several unrelated stars. Each displaced
        # bright star can produce paired ON/OFF scintillation during a move.
        for start in range(350_000, end - 60_000, 750_000):
            for x, y in [(220, 310), (410, 194), (630, 330), (1084, 445)]:
                for delay in range(0, 24_000, 3200):
                    xx, yy = np.rint(rng.normal([x + delay / 2200, y], (0.9, 0.9), (10, 2))).astype(int).T
                    yield from zip(start + delay + np.arange(10) * 31, xx, yy, [1] * 10)
                    yield from zip(start + delay + 900 + np.arange(10) * 31, xx - 2, yy, [0] * 10)


def flash(rng, sample):
    # FWHM of 3.072 px requested for the analogue. Pixel quantization is
    # applied before the events are sent to the detector.
    sigma = 3.072 / (2 * np.sqrt(2 * np.log(2)))
    coords = np.rint(rng.normal(CENTER, sigma, (sample.count, 2))).astype(int)
    times = np.linspace(0, sample.duration - 1, sample.count, dtype=int)
    for t, (x, y) in zip(times, coords):
        yield sample.onset + t, x, y, 1
    if sample.off_tail:
        count = 85 if sample.reference else max(5, sample.count // 2)
        coords = np.rint(rng.normal(CENTER, sigma, (count, 2))).astype(int)
        # Deterministic inverse-CDF sampling of a 30 ms exponentially decaying
        # tail, with an explicit last event near 38 ms.
        offsets = np.rint(-30_000 * np.log1p(-np.linspace(.05, .71, count))).astype(int)
        for t, (x, y) in zip(offsets, coords):
            yield sample.onset + sample.duration + t, x, y, 0


def scene_data(repeats, quiet_us):
    rng = np.random.default_rng(5162026)
    scenes = []
    for scene in ENVIRONMENTS:
        grid = [(count, duration) for count in COUNTS for duration in DURATIONS] * repeats
        rng.shuffle(grid)
        injections = [
            Injection(quiet_us + (index + 1) * SLOT_US + int(rng.integers(0, 10_000)),
                      count, duration, index + 1)
            for index, (count, duration) in enumerate(grid)
        ]
        injections.extend([
            Injection(quiet_us + (len(grid) + 1) * SLOT_US + 137, 80, 720, len(grid) + 1, True),
            Injection(quiet_us + (len(grid) + 2) * SLOT_US + 327, 80, 600,
                      len(grid) + 2, off_tail=False)])
        end = injections[-1].onset + 420_000
        original = [(*row, 0) for row in noise(rng, scene, end)]
        for sample in injections:
            original.extend((*row, sample.label) for row in flash(rng, sample))
        original.append((end, 3, 3, 0, 0))
        original.sort(key=lambda row: row[0])
        scenes.append((np.asarray(original, dtype="i8"), injections))
    return scenes


def make_input(path, scenes, duration, pre, post):
    with path.open("w") as stream:
        stream.write(f"{pre} {post}\n")
        for segment, (scene, _) in enumerate(scenes):
            begin, sequence, previous = 0, 0, 0
            while begin < len(scene):
                end = min(begin + 256, int(np.searchsorted(
                    scene[:, 0], scene[begin, 0] + duration, side="left")))
                stop = int(scene[end - 1, 0])
                stream.write(f"{segment} {sequence} {previous} {stop} {end - begin}\n")
                np.savetxt(stream, scene[begin:end, :4], fmt="%d")
                previous, begin, sequence = stop, end, sequence + 1


def verify(exe, directory, scenes, profile, chunk, quiet_us):
    tag = f"{profile}-{chunk}"
    input_path, output = directory / f"{tag}.txt", directory / f"{tag}.h5"
    pre, post = ((100_000, 250_000) if profile == "night" else (50_000, 150_000))
    make_input(input_path, scenes, chunk, pre, post)
    with input_path.open() as stream:
        result = subprocess.run([exe, output, f"--replay-lunar-{profile}"], stdin=stream,
                                text=True, capture_output=True, timeout=120)
    if result.returncode:
        raise RuntimeError(result.stderr or result.stdout)

    recording = ScientificRecording(output)
    flashes, fits, trials = recording.lunar_flashes()
    with h5py.File(output) as file:
        candidates = file["detections/candidates"][:]
    np.testing.assert_array_equal(trials[:, 1].reshape(-1, 4),
                                  np.tile([500, 2000, 10000, 20000], (len(flashes), 1)))
    assert np.all(flashes[:, 3] >= flashes[:, 2])
    assert np.all(flashes[:, 5] >= flashes[:, 4])
    assert not np.any((flashes[:, 15] & 3) == 3)
    assert all(row[9] > 0 for row in flashes)
    windows = recording.trigger_windows()
    bin_us = 10_000 if profile == "night" else 2_000
    prefix = np.cumsum([0] + [len(scene) for scene, _ in scenes])
    recovered = []
    for block in recording.blocks():
        source = np.arange(block["source_index"], block["source_index"] + len(block["events"]))
        events = np.column_stack((source, block["events"]))
        recovered.append(events)
    actual = np.concatenate(recovered) if recovered else np.empty((0, 5), dtype="i8")
    expected_parts = []
    held = {}
    for segment, (scene, _) in enumerate(scenes):
        mask = np.zeros(len(scene), dtype=bool)
        for _, begin, _, available_end, *_ in windows[windows[:, 0] == segment]:
            lo, hi = np.searchsorted(scene[:, 0], [begin, available_end], side="left")
            mask[lo:hi] = True
        expected = np.zeros(len(scene), dtype=bool)
        for candidate in candidates[candidates[:, 0] == segment]:
            bin_begin = int(candidate[1]) // bin_us * bin_us
            lo, hi = np.searchsorted(scene[:, 0], [
                max(0, bin_begin - pre), bin_begin + bin_us + post], side="left")
            expected[lo:hi] = True
        np.testing.assert_array_equal(mask, expected)
        held[segment] = expected
        expected_parts.append(np.column_stack((np.flatnonzero(mask) + prefix[segment], scene[mask, :4])))
    np.testing.assert_array_equal(actual, np.concatenate(expected_parts))

    grid = defaultdict(lambda: [0, 0])
    by_scene = []
    accepted_ids = set()
    initial_latency, confirmation_latency, centroid_error = [], [], []
    for segment, (scene, shots) in enumerate(scenes):
        region = (flashes[:, 1] == segment)
        match_xy = np.linalg.norm(fits[:, :2] - CENTER, axis=1) <= 5
        confirmed = (flashes[:, 15] & 1) != 0
        background_candidates = np.count_nonzero((candidates[:, 0] == segment) & (candidates[:, 1] < quiet_us))
        background_confirmed = np.count_nonzero(region & confirmed & (flashes[:, 2] < quiet_us))
        successes = 0
        for shot in shots:
            matches = np.flatnonzero(region & match_xy & confirmed &
                (flashes[:, 2] >= shot.onset) & (flashes[:, 2] < shot.onset + shot.duration + 2_000))
            if shot.reference:
                assert len(matches), (profile, segment, "reference analogue missing")
                # Verify that every injected event, including early ON and
                # late OFF, is inside the exact full-sensor saved subset.
                assert np.all(held[segment][scene[:, 4] == shot.label]), (profile, segment, "lost reference events")
                assert np.count_nonzero(scene[scene[:, 4] == shot.label, 3] == 1) == 80
                assert np.count_nonzero(scene[scene[:, 4] == shot.label, 3] == 0) == 85
            if not shot.off_tail:
                assert bool(len(matches)) == (profile == "day"), (profile, segment, "incorrect no-OFF classification")
            if shot.off_tail and not shot.reference:
                grid[shot.count, shot.duration][1] += 1
                if len(matches):
                    grid[shot.count, shot.duration][0] += 1
                    successes += 1
            if len(matches):
                row = matches[0]
                accepted_ids.add(int(flashes[row, 0]))
                initial_latency.append(int(flashes[row, 3] - shot.onset))
                confirmation_latency.append(int(flashes[row, 5] - shot.onset))
                centroid_error.append(float(np.linalg.norm(fits[row, :2] - CENTER)))
        by_scene.append(dict(scene=ENVIRONMENTS[segment], recall=[successes, len(shots) - 2],
                             seed_false_alarms=int(background_candidates),
                             confirmed_false_alarms=int(background_confirmed),
                             confirmed_per_hour=3600e6 * background_confirmed / quiet_us))
    return {
        "profile": profile, "chunk_us": chunk, "quiet_seconds_per_scene": quiet_us / 1e6,
        "events_saved_exactly": len(actual), "recall_by_on_count_duration_us": {
            f"{count}/{duration}": grid[count, duration] for count in COUNTS for duration in DURATIONS},
        "scenes": by_scene, "matched": len(accepted_ids),
        "initial_latency_p50_p95_us": np.percentile(initial_latency, [50, 95]).round(1).tolist(),
        "confirmation_latency_p50_p95_us": np.percentile(confirmation_latency, [50, 95]).round(1).tolist(),
        "centroid_error_p50_px": round(float(np.median(centroid_error)), 3),
        "writer_metrics": json.loads(result.stdout),
    }, actual, flashes


def verify_evt3(raw_replay, header_source, profile_source):
    with header_source.open("rb") as source:
        header = bytearray()
        while len(header) < 16_384:
            line = source.readline(4096)
            if not line.startswith(b"%"):
                raise ValueError("expected a local Metavision RAW header")
            if not line.startswith((b"% serial_number ", b"% date ")):
                header.extend(line)
            if line == b"% end\n":
                break
        else:
            raise ValueError("missing RAW header terminator")
    if b"EVT3;height=720;width=1280" not in header:
        raise ValueError("the lunar fixture needs a 1280x720 EVT3 RAW header")
    profile = json.loads(profile_source.read_text())
    profile = profile.get("profile", profile)
    if profile["kind"] != "lunar_night":
        raise ValueError("supply the default lunar-night profile")
    rng = np.random.default_rng(5162026)
    sample = Injection(254_138, 80, 720, 1, True)
    original = [(*row, 0) for row in noise(rng, "noise", 600_000)]
    original.extend((*row, sample.label) for row in flash(rng, sample))
    original.append((600_000, 3, 3, 0, 0))
    original.sort(key=lambda row: row[0])
    events = np.asarray(original, dtype="i8")
    with tempfile.TemporaryDirectory(prefix="ebc-lunar-evt3-") as temporary:
        directory = Path(temporary)
        raw = directory / "synthetic-lunar.raw"
        output = directory / "replayed-lunar.h5"
        profile_path = directory / "lunar-night.json"
        profile_path.write_text(json.dumps(profile))
        with raw.open("wb") as stream:
            stream.write(header)
            high = -1
            for timestamp, x, y, polarity, _ in original:
                if timestamp >> 12 != high:
                    high = timestamp >> 12
                    stream.write(struct.pack("<H", 0x8000 | high))
                stream.write(struct.pack("<HHH", 0x6000 | (timestamp & 4095),
                                         y, 0x2000 | (polarity << 11) | x))
        completed = subprocess.run([raw_replay, raw, profile_path, output],
                                   text=True, capture_output=True, timeout=30)
        if completed.returncode:
            raise RuntimeError(completed.stderr or completed.stdout)
        recording = ScientificRecording(output)
        flashes, fits, _ = recording.lunar_flashes()
        assert np.any(((flashes[:, 15] & 1) != 0) & (np.linalg.norm(fits[:, :2] - CENTER, axis=1) < 5))
        expected = np.zeros(len(events), dtype=bool)
        for segment, begin, _, end, *_ in recording.trigger_windows():
            assert segment == 0
            start_row, end_row = np.searchsorted(events[:, 0], [begin, end])
            expected[start_row:end_row] = True
        assert np.all(expected[events[:, 4] == sample.label])
        decoded_blocks = list(recording.blocks())
        recovered = np.concatenate([block["events"] for block in decoded_blocks])
        indices = np.concatenate([np.arange(block["source_index"],
            block["source_index"] + len(block["events"])) for block in decoded_blocks])
        np.testing.assert_array_equal(recovered, events[expected, :4])
        np.testing.assert_array_equal(indices, np.flatnonzero(expected))
        print(f"Production EVT3 RAW replay matched {len(indices)} original events at source indices"
              " and recovered all 80 ON / 85 OFF injection events.")


def run(exe, report):
    repeats, quiet_us = (4, 20_000_000) if report else (1, 2_000_000)
    scenes = scene_data(repeats, quiet_us)
    with tempfile.TemporaryDirectory(prefix="ebc-lunar-") as temporary:
        directory = Path(temporary)
        for profile in ("night", "day"):
            metrics, events, flashes = verify(exe, directory, scenes, profile, 500, quiet_us)
            print(json.dumps(metrics, sort_keys=True), flush=True)
            if not report:
                _, other_events, other_flashes = verify(exe, directory, scenes, profile, 1700, quiet_us)
                np.testing.assert_array_equal(events, other_events)
                # Availability/latency depends on block boundaries.
                columns = [0, 1, 2, 4, *range(6, 16)]
                np.testing.assert_array_equal(flashes[np.argsort(flashes[:, 0])][:, columns],
                                              other_flashes[np.argsort(other_flashes[:, 0])][:, columns])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path, nargs="?")
    parser.add_argument("--report", action="store_true")
    parser.add_argument("--evt3", type=Path, nargs=3, metavar=("REPLAY", "RAW", "PROFILE"))
    args = parser.parse_args()
    if args.evt3:
        verify_evt3(*(argument.resolve() for argument in args.evt3))
    elif args.executable:
        run(args.executable.resolve(), args.report)
    else:
        parser.error("supply the fixture executable or --evt3")
