"""Compare runtime HDF5 captures and post-reconnect output with independent RAW."""

import argparse
import json
import os
import struct
import subprocess
from pathlib import Path
import tempfile

import h5py
import numpy as np

from raw_timing import RawTimingAudit
from scientific import ScientificRecording
from validate_recording_modes import (bounded_run, check_raw, events,
                                      raw_events_in_camera_epoch, run as validate_modes, write_validation_profile)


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


def rearm(app, benchmark, root, delay, source_options=()):
    use_private_settings(root)
    seed = root / "seed"
    seed.mkdir()
    bounded_run([app, *source_options, "--auto-exit-ms", "650", "--raw-recording-root", seed])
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
    status = bounded_run([app, *source_options, "--auto-exit-ms", "10500", "--raw-recording-root", output,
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


def reconnect(app, benchmark, root, source_options=()):
    use_private_settings(root)
    output = root / "raw"
    output.mkdir()
    interrupted = root / "interrupted.h5"
    status = bounded_run([app, *source_options, "--auto-exit-ms", "6200", "--raw-recording-root", output,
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


def simulated_pps(app, root, source_options=()):
    use_private_settings(root)
    output = root / "simulated-pps.h5"
    status = bounded_run([app, *source_options, "--auto-exit-ms", "10000", "--continuous-hdf5", output,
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


def write_replay_fixture(path, realtime=False):
    header = (b"% camera_integrator_name Prophesee\n"
              b"% format EVT3;width=1280;height=720\n"
              b"% plugin_integrator_name Prophesee\n"
              b"% plugin_name hal_plugin_prophesee\n"
              b"% serial_number validation\n"
              b"% end\n")
    expected = []
    payload = bytearray()
    repetitions = 16 if realtime else 2
    for index in range(16_000 * repetitions if realtime else 9600):
        time = 11_000 + (index // repetitions) * 1000
        x, y, polarity = index % 37, index % 51, index % 3 == 0
        if realtime and index % repetitions < 12:
            x, y = 320 + index % 2, 200 + (index // 2) % 2
        expected.append((time, x, y, polarity))
        payload.extend(struct.pack("<HHHH", 0x8000 | (time >> 12), 0x6000 | (time & 4095),
                                   y, 0x2000 | (polarity << 11) | x))
    path.write_bytes(header + payload)
    return expected


def deterministic_replay(app, pid_replay, root):
    use_private_settings(root)
    source = root / "deterministic.raw"
    expected = write_replay_fixture(source)
    outputs = []
    reports = []
    for label, render in [("headless", []), ("gui", ["--validation-ui-delay-ms", "200"])]:
        capture = root / f"{label}.h5"
        log = root / f"{label}.jsonl"
        status = bounded_run([app, "--auto-exit-ms", "3000", "--validation-replay", source,
                              "--continuous-hdf5", capture, "--pid-log", log, *render])
        if render:
            print(next(line for line in status.splitlines() if line.startswith("Qt replay presented")), flush=True)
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
    print(f"Same RAW with headless and 200 ms Qt rendering delay: {len(expected)} identical events, "
          f"timing tables, and {len(iterations)} identical simulated PID decisions", flush=True)


    fault = root / "fault.h5"
    result = subprocess.run([app, "--auto-exit-ms", "3000", "--validation-replay", source,
                             "--continuous-hdf5", fault, "--pid-log", root / "fault.jsonl",
                             "--validation-ui-delay-ms", "200", "--validation-replay-fault"],
                            capture_output=True, text=True, timeout=15)
    assert result.returncode != 0 and not fault.exists(), result
    assert "Camera disconnected | Incomplete HDF5 preview=0" in result.stderr, result.stderr
    assert "injected replay transport loss: recording incomplete" in result.stderr, result.stderr
    with h5py.File(f"{fault}.partial") as handle:
        assert handle.attrs["complete"] == b"no"
        assert 0 < len(handle["events/data"]) < len(expected)
    print("Injected replay transport loss remained visible with preview off and left an incomplete file",
          flush=True)


def masked_replay(app, benchmark, root):
    use_private_settings(root)
    source = root / "hot-pixels.raw"
    header = (b"% camera_integrator_name Prophesee\n% format EVT3;width=1280;height=720\n"
              b"% plugin_integrator_name Prophesee\n% plugin_name hal_plugin_prophesee\n"
              b"% serial_number validation\n% end\n")
    bad_pixels = [(10, 10), (11, 10), (10, 11), (11, 11)]
    good_pixels = [(320, 200), (321, 200), (320, 201), (321, 201)]
    payload = bytearray()
    for time in range(1_000, 7_000_000, 1_000):
        points = [(1000, 650, False)]
        if time % 500_000 == 0:
            points += [(x, y, p) for p in (True, True, False) for x, y in bad_pixels]
        if time in (1_000_000, 2_000_000):
            points += [(x, y, p) for p in (True, True, False) for x, y in good_pixels]
        for x, y, polarity in points:
            payload.extend(struct.pack("<HHHH", 0x8000 | (time >> 12), 0x6000 | (time & 4095),
                                       y, 0x2000 | (polarity << 11) | x))
    source.write_bytes(header + payload)
    reference_path = root / "independent.h5"
    bounded_run([benchmark, "write", source, reference_path, "none"])
    original_indices, original = events(reference_path)
    np.testing.assert_array_equal(original_indices, np.arange(len(original)))
    base = root / "base.json"
    bounded_run([app, "--validation-camera-raw", source, "--auto-exit-ms", "350",
                 "--raw-recording-root", root])
    observation, = (p for p in root.iterdir() if p.is_dir() and (p / "detection_configuration.json").exists())
    write_validation_profile(observation / "detection_configuration.json", base)
    profile = json.loads(base.read_text())
    profile["detection"].update(bin_origin_us=0, bin_us=10_000, minimum_unique_pixels=2)
    profile["recording"].update(pre_trigger_us=10_000, post_trigger_us=10_000)
    base.write_text(json.dumps(profile))
    mask = {"schema": "EBC-hot-pixels-1", "serial": "validation", "width": 1280, "height": 720,
            "biases": {}, "created_utc_ns": 1, "window_us": 10_000_000, "windows": 3, "minimum_rate_eps": 50,
            "pixels": [[x, y, 3, 500, 500] for x, y in bad_pixels]}
    from scientific import ScientificRecording
    masked_outputs = []
    for name in ("baseline", "mask", "reload"):
        output = root / f"{name}.h5"
        if name != "baseline":
            profile["hot_pixels"]["mask"] = mask
        base.write_text(json.dumps(profile))
        bounded_run([app, "--headless", "--auto-exit-ms", "2700", "--validation-camera-raw", source,
                     "--detection-profile", base, "--scientific-hdf5", output, "--hdf5-compression", "none"])
        ids, data = events(output)
        reader = ScientificRecording(output)
        selected = np.zeros(len(original), dtype=bool)
        for segment, begin, _, available_end, *_ in reader.trigger_windows():
            assert segment == 0
            selected |= (original[:, 0] >= begin) & (original[:, 0] < available_end)
        np.testing.assert_array_equal(ids, original_indices[selected])
        np.testing.assert_array_equal(data, original[selected])
        with h5py.File(output) as file:
            candidates = file["detections/candidates"][:]
            assert len(candidates)
            # A masked dark cluster still contributes both polarities to a
            # recording when an independent cluster triggers the same bin.
            if name != "baseline":
                assert np.all(candidates[:, 2] > 100)
                assert set(data[data[:, 1] == 10, 3]) == {0, 1}
                revisions = list(reader.detection_profile_history())
                assert revisions[0]["profile"]["hot_pixels"]["mask"] == mask
                profile = revisions[0]["profile"]
                masked_outputs.append((candidates, ids, data))
            else:
                assert np.any(candidates[:, 2] < 50)
    for first, second in zip(*masked_outputs):
        np.testing.assert_array_equal(first, second)
    print(f"Masked replay: exact reference comparison for {len(masked_outputs[0][1])} selected events, "
          "both masked polarities retained and saved mask reproduced the same candidates")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("application", type=Path)
    parser.add_argument("storage_bench", type=Path)
    parser.add_argument("--temp-parent", type=Path)
    parser.add_argument("--case", choices=("modes", "rearm", "reconnect", "pps", "replay", "mask"), required=True)
    parser.add_argument("--pid-replay", type=Path)
    parser.add_argument("--offline-source", action="store_true")
    parser.add_argument("--delay", type=int, choices=(0, 200), default=0)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(dir=args.temp_parent, prefix="ebc-hdf5-runtime-") as temp:
        root = Path(temp).resolve()
        source_options = ()
        fixture = None
        if args.offline_source and args.case not in ("replay", "mask"):
            fixture = root / "transport.raw"
            write_replay_fixture(fixture, realtime=True)
            source_options = ("--validation-camera-raw", fixture)
        if args.case == "modes":
            use_private_settings(root)
            validate_modes(args.application.resolve(), args.storage_bench.resolve(), root, fixture)
        elif args.case == "rearm":
            rearm(args.application.resolve(), args.storage_bench.resolve(), root, args.delay, source_options)
        elif args.case == "reconnect":
            reconnect(args.application.resolve(), args.storage_bench.resolve(), root, source_options)
        elif args.case == "pps":
            simulated_pps(args.application.resolve(), root, source_options)
        elif args.case == "mask":
            masked_replay(args.application.resolve(), args.storage_bench.resolve(), root)
        else:
            if args.pid_replay is None:
                parser.error("--case replay requires --pid-replay")
            deterministic_replay(args.application.resolve(), args.pid_replay.resolve(), root)
