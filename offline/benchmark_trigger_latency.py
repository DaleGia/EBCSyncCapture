"""Measure when the live worker arms a trigger and verify its unfiltered HDF5."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile

import h5py
import numpy as np

from benchmark_combined_capture import fields, limit_output, reference_pattern


ONSETS = np.array([102_100, 122_800, 143_500, 164_200, 184_900, 205_600, 226_300, 247_000])
PROFILES = {"night": (10_000, 100_000, 250_000), "day": (2_000, 50_000, 150_000)}
RATES = {"quiet": 1_000_000, "burst": 20_000_000}


def verify(path, pattern, profile, rate):
    """Derive the union of selected bins from candidates and original source time."""
    bin_us, pre, post = PROFILES[profile]
    offered = rate // 2
    per_us = rate // 1_000_000
    with h5py.File(path) as file:
        assert file.attrs["complete"] == b"yes"
        candidates = file["detections/candidates"][:]
        assert len(candidates) and np.all(candidates[:, 0] == 0)
        wanted = np.zeros(offered, dtype=bool)
        for time in candidates[:, 1]:
            begin = int(time) // bin_us * bin_us
            wanted[max(0, begin - pre) * per_us:(begin + bin_us + post) * per_us] = True
        selected = np.flatnonzero(wanted)
        data = file["events/data"]
        blocks = file["events/blocks"]
        assert len(selected) == len(data)
        offset = 0
        for start in range(0, len(blocks), 512):
            segment, index, source, count, base, _, _ = blocks[start:start + 512].T
            assert np.all(segment == 0) and np.all(count > 0)
            assert index[0] == offset and np.all(index[1:] == index[:-1] + count[:-1])
            stop = int(index[-1] + count[-1])
            indices = np.arange(offset, stop) + np.repeat(source - index, count)
            np.testing.assert_array_equal(indices, selected[offset:stop])
            expected = pattern[indices % len(pattern)]
            for onset in ONSETS:
                delta = indices - onset * per_us
                stride = 5 * per_us
                injected = (delta >= 0) & (delta < 80 * stride) & (delta % stride == 0)
                shot = delta[injected] // stride
                expected[injected] = np.column_stack((912 + shot % 5, 603 + shot // 5 % 5,
                                                       np.ones(len(shot), dtype=np.int64)))
            x, yp, delta = data[offset:stop].T
            np.testing.assert_array_equal(x, expected[:, 0])
            np.testing.assert_array_equal(yp & 32767, expected[:, 1])
            np.testing.assert_array_equal(yp >> 15, expected[:, 2])
            np.testing.assert_array_equal(np.repeat(base, count) + delta, indices // per_us)
            offset = stop
        assert offset == len(selected)
        decisions = hashlib.sha256()
        for dataset in ("candidates", "lunar_flashes", "lunar_fits", "lunar_trials",
                        "windows", "window_candidates", "missing_coverage"):
            decisions.update(file[f"detections/{dataset}"][:].tobytes())
    return len(selected), decisions.hexdigest()


def measure(app, results, pattern, profile, scenario):
    label = f"{profile}-{scenario}"
    log = results / f"{label}.log"
    with tempfile.TemporaryDirectory(prefix="ebc-trigger-latency-") as temporary:
        output = Path(temporary) / "triggered.h5"
        with log.open("w") as stream:
            subprocess.run([app, "--benchmark-trigger-latency", profile, scenario, output],
                           stdout=stream, stderr=subprocess.STDOUT, timeout=90,
                           preexec_fn=limit_output, check=True)
        rate = RATES[scenario]
        metrics = fields(log, "Live processing summary: ", float)
        assert metrics["received_events"] == metrics["processed_events"] == rate // 2
        assert metrics["skipped_detection_bins"] == 0 and metrics["scientific_finalized"] == 1
        saved, digest = verify(output, pattern, profile, rate)

    seeds = [tuple(map(float, line.split()[1:])) for line in log.read_text().splitlines()
             if line.startswith("Seed ")]
    samples = []
    for onset in ONSETS:
        matched = [row for row in seeds
                   if onset <= row[1] < onset + 400 and 912 <= row[2] <= 916 and 603 <= row[3] <= 607]
        assert matched, f"{label}: no armed trigger for injection at {onset} us"
        boundary, _, _, _, receipt, armed = min(matched, key=lambda row: row[-1])
        samples.append((boundary - onset, receipt / 1000 - boundary,
                        (armed - receipt) / 1000, armed / 1000 - onset))
    columns = ["bin_wait", "boundary_to_receipt", "receipt_to_arm", "onset_to_arm"]
    percentiles = dict(zip(columns, np.percentile(samples, [50, 95], axis=0).T.round(1).tolist()))
    (results / f"{label}.json").write_text(json.dumps({
        "seed_count": len(seeds), "matched_injections": len(samples), "exact_events": saved,
        "decision_digest": digest,
        "p50_p95_us": percentiles, "measurements_us": [dict(zip(columns, row)) for row in samples],
    }, indent=2) + "\n")
    print(f"| {label} | {len(samples)}/{len(ONSETS)} | {saved:,} | " +
          " | ".join(f"{p50 / 1000:.2f} / {p95 / 1000:.2f}"
                     for p50, p95 in percentiles.values()) + " |", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("app", type=Path)
    parser.add_argument("results", type=Path)
    parser.add_argument("--compare", type=Path, help="baseline report directory for exact decision parity")
    parser.add_argument("--scenario", choices=RATES, help="run only this input rate")
    args = parser.parse_args()
    args.results.mkdir()
    pattern = reference_pattern()
    stripe = (pattern[:, 0] >= 880) & (pattern[:, 0] < 950)
    pattern[stripe, 0] = (pattern[stripe, 0] * 31 + pattern[stripe, 1] * 17) % 880
    print("| Fixture | Armed shots | Exact selected events | Bin wait ms | Boundary to callback ms | Callback to arm ms | Onset to arm ms |")
    print("| --- | ---: | ---: | ---: | ---: | ---: | ---: |", flush=True)
    for profile in PROFILES:
        for scenario in (args.scenario,) if args.scenario else RATES:
            measure(args.app.resolve(strict=True), args.results, pattern, profile, scenario)
            if args.compare:
                name = f"{profile}-{scenario}.json"
                before = json.loads((args.compare / name).read_text())
                after = json.loads((args.results / name).read_text())
                assert before["decision_digest"] == after["decision_digest"], name
                assert before["exact_events"] == after["exact_events"], name
    if args.compare:
        print("All decision tables and exact selected event counts match the baseline.", flush=True)


if __name__ == "__main__":
    main()
