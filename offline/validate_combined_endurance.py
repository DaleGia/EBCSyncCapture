"""Bounded physical-camera rehearsal with RAW left open across HDF5 rearming."""
import argparse
import json
from pathlib import Path
import subprocess
import tempfile
import time

import h5py
import numpy as np

from benchmark_combined_capture import fields, limit_output
from benchmark_window_margin import chunks
from validate_hdf5_rearm import check_hdf5, use_private_settings
from validate_recording_modes import check_raw, write_validation_profile


def launch(app, args, log, root, check_published=False):
    reopened = set()
    peak_bytes = 0
    with log.open("w") as out:
        worker = subprocess.Popen([app, "--headless", "--bias-mode", "locked", *args],
                                  stdout=out, stderr=subprocess.STDOUT, preexec_fn=limit_output)
        try:
            deadline = time.monotonic() + 36
            while worker.poll() is None:
                if time.monotonic() >= deadline:
                    raise TimeoutError("bounded combined capture timed out")
                size = 0
                for item in root.rglob("*"):
                    try:
                        if item.is_file():
                            size += item.stat().st_size
                    except FileNotFoundError:
                        # Atomic publication can rename a file during inspection.
                        continue
                peak_bytes = max(peak_bytes, size)
                if check_published:
                    for path in (root / "capture").glob("*.h5"):
                        if path in reopened:
                            continue
                        with h5py.File(path) as file:
                            assert file.attrs["complete"] == b"yes" and len(file["events/blocks"]) > 0
                        reopened.add(path)
                if size >= 1 << 30:
                    raise RuntimeError("combined rehearsal reached the 1 GiB storage budget")
                time.sleep(0.1)
        finally:
            if worker.poll() is None:
                worker.terminate()
                try:
                    worker.wait(timeout=8)
                except subprocess.TimeoutExpired:
                    worker.kill()
                    worker.wait(timeout=5)
        if worker.returncode:
            raise RuntimeError(f"combined capture exited {worker.returncode}, see {log}")
    return len(reopened), peak_bytes


def run(app, bench, results, trial):
    with tempfile.TemporaryDirectory(prefix="ebc-combined-endurance-") as temporary:
        root = Path(temporary)
        use_private_settings(root)
        seed = root / "seed"
        seed.mkdir()
        launch(app, ["--auto-exit-ms", "900", "--raw-recording-root", seed],
               results / f"trial-{trial}-seed.log", root)
        _, _, base = check_raw(seed, bench)
        profile = root / "fixture.json"
        write_validation_profile(base, profile)
        fixture = json.loads(profile.read_text())
        # A permissive, transport-only fixture gives repeatable triggers on
        # the covered scene without changing camera biases.
        fixture["detection"].update(spatial_radius_px=4, cluster_radius_px=4,
                                    temporal_radius_us=8000, bin_us=10_000, bin_origin_us=0)
        profile.write_text(json.dumps(fixture))

        capture = root / "capture"
        capture.mkdir()
        audit = root / "observation.windows.jsonl"
        performance = root / "performance.json"
        performance.write_text('{"policy":"preserve","report_interval_ms":1000}')
        log = results / f"trial-{trial}.log"
        active_reopens, peak_bytes = launch(app, [
            "--auto-exit-ms", "24500", "--raw-recording-root", capture,
            "--validation-hdf5-cycle-ms", "2400", "--detection-profile", profile,
            "--performance-config", performance, "--recovery-audit", audit,
        ], log, root, check_published=True)
        hdf5 = sorted(capture.glob("*.h5"))
        assert len(hdf5) == 4 and not list(capture.glob("*.partial"))
        assert active_reopens >= 3
        raw_dir, = (path for path in capture.iterdir() if path.is_dir())
        proof = json.loads((raw_dir / "raw_verification.json").read_text())
        raw, = raw_dir.glob("*.raw")
        decoded = root / "reference.h5"
        subprocess.run([bench, "write", raw, decoded, "none"], timeout=65,
                       preexec_fn=limit_output, check=True)
        with h5py.File(decoded) as file:
            assert len(file["events/data"]) == proof["events"] <= 30_000_000
            original = np.concatenate([rows for _, rows in chunks(file)])
        original[:, 0] += proof.get("file_to_camera_offset_us", 0)
        counts = []
        end = proof["first_source_index"]
        for index, path in enumerate(hdf5):
            mode = "triggered_unfiltered" if index % 2 else "continuous_unfiltered"
            first, stop, _, count = check_hdf5(path, raw, proof, original, mode, 0)
            assert first >= end
            end = stop
            counts.append(count)
        metrics = fields(log, "Live processing summary: ", float)
        assert metrics["segments"] == 1
        assert all(metrics[field] == 0 for field in ("pool_rejected_events", "science_rejected_events",
                                                     "ring_rejected_events", "skipped_detection_bins",
                                                     "scientific_rejected_events"))
        samples = [json.loads(line.removeprefix("Performance sample ")) for line in log.read_text().splitlines()
                   if line.startswith("Performance sample ")]
        report = {"trial": trial, "duration_ms": 24_500, "live_reopens": active_reopens,
                  "raw_events": len(original), "exact_hdf5_counts": counts,
                  "peak_capture_storage_bytes": peak_bytes,
                  "peak_rss_bytes": max(sample["rss_bytes"] for sample in samples),
                  "summary": metrics}
        (results / f"trial-{trial}.json").write_text(json.dumps(report, indent=2) + "\n")
        (results / f"trial-{trial}.windows.jsonl").write_bytes(audit.read_bytes())
        print(f"trial {trial} | {active_reopens} live reopens | {sum(counts):,} exact HDF5 events | "
              f"{len(original):,} RAW events", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("app", type=Path)
    parser.add_argument("storage_bench", type=Path)
    parser.add_argument("results", type=Path)
    parser.add_argument("--trials", type=int, choices=(1, 2, 3), default=2)
    args = parser.parse_args()
    args.results.mkdir()
    for trial in range(1, args.trials + 1):
        run(args.app.resolve(strict=True), args.storage_bench.resolve(strict=True), args.results, trial)


if __name__ == "__main__":
    main()
