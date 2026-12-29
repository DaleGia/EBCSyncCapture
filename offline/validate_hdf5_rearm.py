"""Compare runtime HDF5 captures and post-reconnect output with independent RAW."""

import argparse
import json
import os
import struct
from pathlib import Path
import tempfile

import h5py
import numpy as np

from raw_timing import RawTimingAudit
from scientific import ScientificRecording
from validate_recording_modes import (bounded_run, check_raw, events,
                                      raw_events_in_camera_epoch, write_validation_profile)


def use_private_settings(root):
    os.environ["XDG_CONFIG_HOME"] = str(root / "config")
    os.environ["XDG_STATE_HOME"] = str(root / "state")
    settings = root / "config" / "EBCSyncCapture" / "settings.json"
    settings.parent.mkdir(parents=True, exist_ok=True)
    settings.write_text(json.dumps({"version": 1, "compression": -1,
                                    "preview_window_us": 100_000, "preview_fps": 10,
                                    "selected_tab": 0, "raw_directory": "",
                                    "overload_policy": "preserve"}))


def reference(raw_root, benchmark, destination):
    raw, proof, _ = check_raw(raw_root, benchmark)
    bounded_run([benchmark, "write", raw, destination, "none"])
    _, original = raw_events_in_camera_epoch(destination, proof)
    return raw, proof, original


def check_hdf5(path, raw, proof, original, mode, segment):
    with h5py.File(path) as handle:
        metadata = json.loads(handle["observation"].attrs["metadata_json"])
        assert metadata["recording_mode"] == mode, metadata
        (sid, camera_origin, session_origin, first, end), = handle["timing/segments"][:]
    assert sid == segment
    recording = ScientificRecording(path)
    indices, recorded = events(path)
    assert len(indices) and np.all(np.diff(indices) > 0)
    offset = proof["first_source_index"]
    assert offset <= first <= indices[0] <= indices[-1] < end <= offset + len(original)
    expected = np.arange(first, end)
    if mode == "triggered_unfiltered":
        expected_mask = np.zeros(end - first, dtype=bool)
        windows = recording.trigger_windows()
        assert len(windows)
        for window_segment, begin, _, available_end, *_ in windows:
            assert window_segment == segment
            bounded = original[first - offset:end - offset, 0]
            left, right = np.searchsorted(bounded, [begin, available_end])
            expected_mask[left:right] = True
        expected = expected[expected_mask]
    np.testing.assert_array_equal(indices, expected)
    np.testing.assert_array_equal(recorded, original[expected - offset])
    np.testing.assert_array_equal(camera_origin, original[first - offset, 0])

    blocks = list(recording.blocks())
    assert all(np.all(block["host_valid"]) for block in blocks)
    assert not any(np.any(block["utc_valid"]) for block in blocks)
    clock = RawTimingAudit(raw.parent)
    nonempty = [block for block in blocks if len(block["events"])]
    for block in [nonempty[0], nonempty[-1]]:
        source = block["source_index"]
        camera_us = int(block["events"][0, 0])
        file_us = camera_us - proof.get("file_to_camera_offset_us", 0)
        mapped = clock.raw_event_time(source - offset, file_us)
        assert mapped["camera_us"] == camera_us
        assert mapped["host_utc_ns"] == block["host_ns"][0]
        assert block["session_us"][0] == session_origin + camera_us - camera_origin
    return int(first), int(end), int(session_origin), len(indices)


def rearm(app, benchmark, root, delay):
    use_private_settings(root)
    seed = root / "seed"
    seed.mkdir()
    bounded_run([app, "--auto-exit-ms", "650", "--raw-recording-root", seed])
    _, _, initial = check_raw(seed, benchmark)
    profile = root / "fixture.json"
    write_validation_profile(initial, profile)
    fixture = json.loads(profile.read_text())
    fixture["detection"].update(spatial_radius_px=1, cluster_radius_px=1,
                                temporal_radius_us=2_000, bin_us=10_000,
                                bin_origin_us=0)
    profile.write_text(json.dumps(fixture))
    output = root / "capture"
    raw_folder = root / "only-raw"
    output.mkdir()
    raw_folder.mkdir()
    render = ["--validation-ui-delay-ms", str(delay)] if delay else ["--start-preview"]
    status = bounded_run([app, "--auto-exit-ms", "10500", "--raw-recording-root", output,
                          "--detection-profile", profile, "--validation-hdf5-cycle-ms", "650",
                          *render], include_stderr=True)
    assert "continuous_fallback=0" in status, status
    assert ("preview_accepted_events=0" not in status) == (delay == 0), status
    outputs = sorted(output.glob("*.h5"))
    assert len(outputs) == 4 and not list(output.glob("*.partial")), status
    for directory in output.iterdir():
        if directory.is_dir():
            directory.rename(raw_folder / directory.name)
    raw, proof, original = reference(raw_folder, benchmark, root / "reference.h5")
    counts = []
    last = proof["first_source_index"]
    for index, path in enumerate(outputs):
        mode = "continuous_unfiltered" if index % 2 == 0 else "triggered_unfiltered"
        first, end, session, count = check_hdf5(path, raw, proof, original, mode, 0)
        assert first > last and session > 0
        last = end
        history = list(ScientificRecording(path).detection_profile_history())
        assert len(history) == (2 if index == 1 else 1), history
        assert all(row["profile"]["id"] == fixture["id"] for row in history), history
        assert history[-1]["profile"]["name"].endswith(" revised") == (index >= 1), history
        assert all(first <= row["source_index"] < end for row in history), history
        counts.append(count)
    assert last < proof["first_source_index"] + proof["events"]
    settings = json.loads((root / "config/EBCSyncCapture/settings.json").read_text())
    assert settings["triggered_hdf5"] and settings["compression"] == -1
    print(f"GUI delay {delay} ms: exact HDF5 counts {counts}; continuous RAW {len(original):,}",
          flush=True)


def reconnect(app, benchmark, root):
    use_private_settings(root)
    output = root / "raw"
    output.mkdir()
    interrupted = root / "interrupted.h5"
    status = bounded_run([app, "--auto-exit-ms", "6200", "--raw-recording-root", output,
                          "--continuous-hdf5", interrupted, "--hdf5-compression", "none",
                          "--validation-reconnect", "--validation-ui-delay-ms", "200"],
                         include_stderr=True)
    assert "Camera reconnected" in status and "injected camera transport loss" in status, status
    assert not interrupted.exists() and Path(f"{interrupted}.partial").exists()
    with h5py.File(f"{interrupted}.partial") as handle:
        assert handle.attrs["complete"] == b"no"
    partial, = output.glob("*.partial")
    assert json.loads((partial / "observation.json").read_text())["state"] == "failed"
    partial.rename(root / partial.name)
    raw, proof, original = reference(output, benchmark, root / "reference.h5")
    _, _, session, count = check_hdf5(root / "recovered.h5", raw, proof, original,
                                      "continuous_unfiltered", 1)
    assert session > 0 and proof["first_source_index"] > 0
    print(f"Injected disconnect: both files incomplete; recovered segment 1 with {count:,} exact tuples",
          flush=True)


def simulated_pps(app, root):
    use_private_settings(root)
    output = root / "simulated-pps.h5"
    status = bounded_run([app, "--auto-exit-ms", "10000", "--continuous-hdf5", output,
                         "--hdf5-compression", "none", "--validation-pps",
                         "--validation-ui-delay-ms", "200"], include_stderr=True)
    transitions = [line.rsplit(" ", 1)[-1] for line in status.splitlines()
                   if line.startswith("Simulated PPS ")]
    expected = ["LOCKED", "HOLDOVER", "LOCKED"]
    for quality in transitions:
        if expected and quality == expected[0]:
            expected.pop(0)
    assert not expected and "preview_accepted_events=0" in status, status
    with h5py.File(output) as handle:
        meta = json.loads(handle["observation"].attrs["metadata_json"])
        assert meta["absolute_utc_status"] == "simulated PPS validation only"
        pulses = handle["timing/pps"][:]
    np.testing.assert_array_equal(pulses[:, 2], 1_700_000_000_000_000_000 +
                                  np.array([0, 1, 2, 5, 6, 7]) * 1_000_000_000)
    np.testing.assert_array_equal(pulses[:, 3], 5000)
    print(f"Preview disabled: simulated GUI timing transitions {transitions}", flush=True)


def deterministic_replay(app, benchmark, pid_replay, root):
    use_private_settings(root)
    seed = root / "seed"
    seed.mkdir()
    bounded_run([app, "--auto-exit-ms", "650", "--raw-recording-root", seed])
    source, _, _ = check_raw(seed, benchmark)
    header = bytearray()
    with source.open("rb") as handle:
        while len(header) < 16384:
            line = handle.readline(4096)
            assert line.startswith(b"%")
            if not line.startswith((b"% date ", b"% serial_number ")):
                header.extend(line)
            if line == b"% end\n":
                break
        else:
            raise ValueError("camera RAW header has no terminator")
    assert b"EVT3" in header
    expected = []
    payload = bytearray()
    for index in range(9600):
        time = 11_000 + (index // 2) * 1000
        x, y, polarity = index % 37, index % 51, index % 3 == 0
        expected.append((time, x, y, polarity))
        payload.extend(struct.pack("<HHHH", 0x8000 | (time >> 12), 0x6000 | (time & 4095),
                                   y, 0x2000 | (polarity << 11) | x))
    source = root / "deterministic.raw"
    source.write_bytes(header + payload)
    outputs = []
    reports = []
    for label, render in [("headless", []), ("gui", ["--validation-ui-delay-ms", "200"])]:
        capture = root / f"{label}.h5"
        log = root / f"{label}.jsonl"
        bounded_run([app, "--auto-exit-ms", "3000", "--validation-replay", source,
                     "--continuous-hdf5", capture, "--pid-log", log, *render])
        bounded_run([pid_replay, log])
        reports.append(log.read_text().splitlines())
        outputs.append(capture)
    assert reports[0] == reports[1]
    iterations = [json.loads(line) for line in reports[0][1:]]
    assert len(iterations) == 47
    assert any(row["decision"]["write_succeeded"] for row in iterations)
    indices, decoded = events(outputs[0])
    np.testing.assert_array_equal(indices, np.arange(len(expected)))
    np.testing.assert_array_equal(decoded, expected)
    with h5py.File(outputs[0]) as left, h5py.File(outputs[1]) as right:
        for name in ("events/blocks", "events/data", "timing/segments", "timing/system",
                     "timing/pps", "timing/external_triggers"):
            if name == "timing/external_triggers" and name not in left:
                continue
            np.testing.assert_array_equal(left[name][:], right[name][:], err_msg=name)
    print(f"Same RAW with no render and 200 ms GUI delay: {len(expected)} identical events, "
          f"timing tables, and {len(iterations)} identical simulated PID decisions", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("application", type=Path)
    parser.add_argument("storage_bench", type=Path)
    parser.add_argument("--temp-parent", type=Path)
    parser.add_argument("--case", choices=("rearm", "reconnect", "pps", "replay"), required=True)
    parser.add_argument("--pid-replay", type=Path)
    parser.add_argument("--delay", type=int, choices=(0, 200), default=0)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(dir=args.temp_parent, prefix="ebc-hdf5-runtime-") as temp:
        root = Path(temp).resolve()
        if args.case == "rearm":
            rearm(args.application.resolve(), args.storage_bench.resolve(), root, args.delay)
        elif args.case == "reconnect":
            reconnect(args.application.resolve(), args.storage_bench.resolve(), root)
        elif args.case == "pps":
            simulated_pps(args.application.resolve(), root)
        else:
            if args.pid_replay is None:
                parser.error("--case replay requires --pid-replay")
            deterministic_replay(args.application.resolve(), args.storage_bench.resolve(),
                                 args.pid_replay.resolve(), root)
