"""Bounded integration checks for the five live recording modes on a camera."""

import argparse
import json
from pathlib import Path
import resource
import subprocess
import tempfile

import h5py
import numpy as np

from scientific import ScientificRecording


def bounded_run(args, *, include_stderr=False):
    def limit_file_size():
        resource.setrlimit(resource.RLIMIT_FSIZE, (128 << 20, 128 << 20))

    result = subprocess.run(args, text=True, capture_output=True,
                            timeout=30, preexec_fn=limit_file_size)
    if result.returncode:
        raise RuntimeError(f"{args[0]} exited with {result.returncode}\n{result.stderr}\n{result.stdout}")
    return result.stdout + result.stderr if include_stderr else result.stdout


def events(path):
    blocks = list(ScientificRecording(path).blocks())
    if not blocks:
        return np.empty(0, dtype=np.int64), np.empty((0, 4), dtype=np.int64)
    indices = np.concatenate([np.arange(block["source_index"], block["source_index"] +
                                       len(block["events"])) for block in blocks])
    return indices, np.concatenate([block["events"] for block in blocks])


def check_raw(root, benchmark):
    directory, = root.iterdir()
    assert json.loads((directory / "observation.json").read_text())["state"] == "complete"
    proof = json.loads((directory / "raw_verification.json").read_text())
    path, = directory.glob("*.raw")
    metrics = dict(item.split("=", 1) for item in bounded_run([benchmark, "read", path, "raw"]).split())
    file_hash = proof.get("file_tuple_fingerprint_fnv64", proof["tuple_fingerprint_fnv64"])
    assert int(metrics["events"]) == proof["events"] and metrics["hash"] == file_hash
    return path, proof, directory / "detection_configuration.json"

def raw_events_in_camera_epoch(reference, proof):
    indices, decoded = events(reference)
    decoded[:, 0] += proof.get("file_to_camera_offset_us", 0)
    return indices, decoded


def write_validation_profile(base, profile_path):
    raw_profile = json.loads(base.read_text())
    profile = raw_profile.get("profile", raw_profile)
    # The storage mode fixture deliberately generates large numbers of
    # candidates. Lunar classification has dedicated replay fixtures.
    profile.update(id="mode-validation", name="Mode validation", kind="custom", builtin=False)
    # The independent RAW writer starts after streaming. Delay detection
    # until the RAW and HDF5 writers are both active.
    profile["detection"].update(bin_origin_us=250_000, bin_us=20_000, spatial_radius_px=8,
        cluster_radius_px=8, temporal_radius_us=50_000, minimum_neighbours=1, minimum_unique_pixels=2,
        minimum_cluster_events=2, polarity="both")
    profile["recording"].update(pre_trigger_us=0, post_trigger_us=0)
    profile_path.write_text(json.dumps(profile))


def run(app, bench, parent, source=None):
    with tempfile.TemporaryDirectory(dir=parent, prefix="ebc-modes-") as temporary:
        root = Path(temporary)

        def capture(*options):
            fixture = ("--validation-camera-raw", source) if source else ()
            return bounded_run([app, *fixture, "--auto-exit-ms", "1000", *options])

        status = capture("--start-preview")
        assert "scientific_hdf5_enabled=0" in status and "RAW verified" not in status
        assert int(status.split("preview_accepted_events=")[1].split()[0]) > 0
        print("Preview only: preview received events, no writer enabled", flush=True)

        raw_only = root / "raw-only"
        raw_only.mkdir()
        capture("--raw-recording-root", raw_only)
        _, proof, base = check_raw(raw_only, bench)
        print(f"RAW only: {proof['events']} tuples independently replayed", flush=True)

        profile_path = root / "mode-profile.json"
        write_validation_profile(base, profile_path)

        continuous = root / "continuous.h5"
        status = capture("--continuous-hdf5", continuous, "--hdf5-compression", "6")
        with h5py.File(continuous) as handle:
            count = len(handle["events/data"])
            assert handle["events/data"].compression_opts == 6
        assert count > 0 and count == int(status.split("received_events=")[1].split()[0])
        print(f"Continuous HDF5: {count} events, deflate level 6", flush=True)

        triggered = root / "triggered.h5"
        capture("--scientific-hdf5", triggered, "--detection-profile", profile_path,
                "--hdf5-compression", "1")
        with h5py.File(triggered) as handle:
            count = len(handle["events/data"])
            assert handle["events/data"].compression_opts == 1
        assert count > 0 and len(ScientificRecording(triggered).trigger_windows()) > 0
        print(f"Triggered HDF5: {count} selected events, deflate level 1", flush=True)

        combined = root / "combined-raw"
        combined.mkdir()
        selected = root / "combined.h5"
        combined_status = capture("--scientific-hdf5", selected, "--detection-profile", profile_path,
                "--raw-recording-root", combined, "--hdf5-compression", "none")
        assert "continuous_fallback=0" in combined_status, combined_status
        raw, proof, _ = check_raw(combined, bench)
        reference = root / "reference.h5"
        bounded_run([bench, "write", raw, reference, "none"])
        with h5py.File(selected) as handle:
            assert handle["events/data"].compression is None
        indices, selected_events = events(selected)
        reference_indices, source_events = raw_events_in_camera_epoch(reference, proof)
        assert len(indices) and np.all(np.diff(indices) > 0)
        np.testing.assert_array_equal(reference_indices, np.arange(proof["events"]))
        file_indices = indices - proof["first_source_index"]
        assert np.all((file_indices >= 0) & (file_indices < proof["events"]))
        np.testing.assert_array_equal(selected_events, source_events[file_indices])
        # Derive the full expected subset independently from the half-open
        # camera-time windows. Matching selected rows alone misses omissions.
        expected = np.zeros(len(source_events), dtype=bool)
        for segment, begin, _, available_end, *_ in ScientificRecording(selected).trigger_windows():
            assert segment == 0, "short live validation expects one shared clock segment"
            left = np.searchsorted(source_events[:, 0], begin)
            right = np.searchsorted(source_events[:, 0], available_end)
            expected[left:right] = True
        np.testing.assert_array_equal(file_indices, reference_indices[expected])
        print(f"RAW + triggered HDF5: {len(indices)} exact tuples at original source indices", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("app", type=Path)
    parser.add_argument("benchmark", type=Path)
    parser.add_argument("--temp-parent", type=Path, default=None)
    parser.add_argument("--offline-source", type=Path)
    args = parser.parse_args()
    run(args.app.resolve(), args.benchmark.resolve(), args.temp_parent, args.offline_source)
