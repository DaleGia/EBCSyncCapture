"""Inject short worker stalls in the live application and verify the RAW reference."""

import argparse
import errno
import os
import subprocess
import time
import json
from pathlib import Path
import tempfile

import numpy as np

from scientific import ScientificRecording
from validate_recording_modes import bounded_run, check_raw, events, raw_events_in_camera_epoch, write_validation_profile


def run(app, bench, parent, gui_delay=0):
    with tempfile.TemporaryDirectory(dir=parent, prefix="ebc-overload-") as temp:
        root = Path(temp).resolve()
        os.environ["XDG_CONFIG_HOME"] = str(root / "config")
        os.environ["XDG_STATE_HOME"] = str(root / "state")
        seed = root / "seed"
        seed.mkdir()
        bounded_run([app, "--auto-exit-ms", "1000", "--raw-recording-root", seed])
        _, _, base = check_raw(seed, bench)
        profile = root / "test-profile.json"
        write_validation_profile(base, profile)
        ui = ["--validation-ui-delay-ms", str(gui_delay)] if gui_delay else []
        stall_ms = "900"
        if gui_delay:
            # The GUI check needs backlog and recovery with the covered
            # camera's variable rate. Keep this fixture below the command
            # exhaustion regime measured by the larger stall.
            stall_ms = "450"
            fixture = json.loads(profile.read_text())
            fixture["detection"].update(spatial_radius_px=1, cluster_radius_px=1,
                                        temporal_radius_us=2_000)
            profile.write_text(json.dumps(fixture))
        for policy in ("preserve", "realtime"):
            config = root / f"{policy}.json"
            config.write_text(json.dumps({"policy": policy, "lag_threshold_us": [20_000, 50_000, 150_000]}))
            raw_root = root / policy
            raw_root.mkdir()
            output = root / f"{policy}.h5"
            bias_mode, mode_code = ("manual", 0) if policy == "preserve" else ("locked", 2)
            pid_log = root / f"{policy}-{bias_mode}.jsonl"
            preview_options = ["--start-preview"] if policy == "preserve" else []
            log = bounded_run([app, *preview_options, *ui, "--auto-exit-ms", "3300", "--validation-science-stall-ms",
                               stall_ms, "--performance-config", config, "--raw-recording-root", raw_root,
                               "--detection-profile", profile, "--scientific-hdf5", output,
                               "--hdf5-compression", "none", "--pid-log", pid_log,
                               "--bias-mode", bias_mode], include_stderr=True)
            transitions = [line for line in log.splitlines() if line.startswith("Performance transition")]
            assert any("warning=3" in transition and "preview_shed=1" in transition for transition in transitions), log
            assert any("warning=0" in transition and "preview_shed=0" in transition for transition in transitions), log
            pressure = next((index for index, row in enumerate(transitions)
                             if "bias_pressure=1" in row), None)
            assert pressure is not None, log
            assert any("preview_shed=1" in row and "bias_pressure=0" in row for row in transitions[:pressure]), log
            assert any("bias_pressure=0" in row for row in transitions[pressure + 1:]), log
            iterations = [json.loads(row) for row in pid_log.read_text().splitlines()[1:]]
            assert iterations and all(
                row["type"] == "iteration" and row["decision"]["mode"] == mode_code and
                not row["decision"]["write_attempted"] and
                row["decision"]["effective_total_target_eps"] == row["decision"]["requested_total_target_eps"]
                for row in iterations), pid_log
            summary = next(line for line in log.splitlines() if line.startswith("Live processing summary"))
            print(summary, flush=True)
            if policy == "preserve":
                metrics = dict(field.split("=", 1) for field in summary.split()[3:])
                assert 0 < int(metrics["preview_accepted_events"]) < int(metrics["received_events"]), summary
            raw, proof, _ = check_raw(raw_root, bench)
            audit = ScientificRecording(output).overload_audit()
            changes = audit["overload_changes"]
            gaps = audit["detection_gaps"]
            assert len(gaps) and len(changes), audit
            assert np.all(gaps[:, 4] > gaps[:, 3]) and np.all(gaps[:, 5] > 0), gaps
            reference = root / f"{policy}-reference.h5"
            bounded_run([bench, "write", raw, reference, "none"])
            indices, decoded = events(output)
            ref_ids, source = raw_events_in_camera_epoch(reference, proof)
            np.testing.assert_array_equal(ref_ids, np.arange(proof["events"]))
            assert (np.diff(indices) > 0).all()
            raw_offset = proof["first_source_index"]
            expected = np.zeros(len(source), dtype=bool)
            for segment, begin, _, end, *_ in ScientificRecording(output).trigger_windows():
                assert segment == 0
                expected[np.searchsorted(source[:, 0], begin):np.searchsorted(source[:, 0], end)] = True
            if policy == "preserve":
                fallback, = changes[changes[:, 5] == 2]
                first = fallback[2] - raw_offset
                assert 0 <= first < len(source), fallback
                expected[first:] = True
                assert indices[-1] == raw_offset + len(source) - 1
            else:
                assert set(changes[:, 5]) == {0, 1} and expected.any(), changes
            file_indices = indices - raw_offset
            np.testing.assert_array_equal(file_indices, ref_ids[expected])
            np.testing.assert_array_equal(decoded, source[expected])
            print(f"{policy}: {len(gaps)} gap ranges / {gaps[:, 5].sum()} bins, "
                  f"{len(indices)} exact original tuples", flush=True)

        output = root / "slow-writer.h5"
        log = bounded_run([app, "--auto-exit-ms", "2500", "--continuous-hdf5", output,
                           "--performance-config", config,
                           "--validation-writer-stall-ms", "700", "--hdf5-compression", "none", *ui],
                          include_stderr=True)
        assert "scientific_finalized=1" in log and "scientific_rejected_events=0" in log
        assert "continuous_fallback=0" in log and "skipped_detection_bins=0" in log
        transitions = [line for line in log.splitlines() if line.startswith("Performance transition")]
        assert any("warning=3" in line and "preview_shed=1" in line for line in transitions), log
        assert any("warning=0" in line and "preview_shed=0" in line for line in transitions), log
        if gui_delay:
            assert any(line.startswith("GUI status Critical") and line.endswith("preview=0")
                       for line in log.splitlines()), log
        indices, decoded = events(output)
        assert len(decoded) > 0
        np.testing.assert_array_equal(indices, np.arange(len(decoded)))
        print(f"slow writer: {len(decoded)} contiguous events recovered with preview disabled", flush=True)


def run_enospc(app, mount, gui_delay=0):
    space = os.statvfs(mount)
    if not os.path.ismount(mount) or space.f_blocks * space.f_frsize > 4 * 1024 * 1024 or any(mount.iterdir()):
        raise ValueError("ENOSPC test requires an empty private filesystem of at most 4 MiB")
    output = mount / "enospc.h5"
    partial = output.with_suffix(".h5.partial")
    ui = ["--validation-ui-delay-ms", str(gui_delay)] if gui_delay else []
    process = subprocess.Popen([app, "--auto-exit-ms", "3000", "--continuous-hdf5", output,
                                "--hdf5-compression", "none", *ui],
                               stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    try:
        deadline = time.monotonic() + 12
        while not partial.exists() and process.poll() is None and time.monotonic() < deadline:
            time.sleep(0.01)
        assert partial.exists(), "live HDF5 never created its partial name"
        time.sleep(0.4)
        with (mount / "competing-allocation").open("wb") as filler:
            for offset in range(0, 4 * 1024 * 1024, 4096):
                try:
                    os.posix_fallocate(filler.fileno(), offset, 4096)
                except OSError as error:
                    if error.errno != errno.ENOSPC:
                        raise
                    break
            else:
                raise AssertionError("private volume did not report ENOSPC")
        log, _ = process.communicate(timeout=20)
        assert process.returncode != 0 and partial.exists() and not output.exists(), log
        assert any("failed=1" in line for line in log.splitlines()
                   if line.startswith("Performance transition")), log
        if gui_delay:
            assert any(line.startswith("GUI status Critical") and "FAILED" in line and
                       line.endswith("preview=0") for line in log.splitlines()), log
        print("ENOSPC: live failure warning with preview disabled; incomplete HDF5 retained", flush=True)
    finally:
        if process.poll() is None:
            process.kill()
            process.wait(timeout=5)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("app", type=Path)
    parser.add_argument("benchmark", type=Path)
    parser.add_argument("--temp-parent", type=Path, default=None)
    parser.add_argument("--enospc-mount", type=Path)
    parser.add_argument("--gui-delay", type=int, choices=(0, 200), default=0)
    args = parser.parse_args()
    if args.enospc_mount:
        with tempfile.TemporaryDirectory(dir=args.temp_parent, prefix="ebc-enospc-ui-") as temp:
            os.environ["XDG_CONFIG_HOME"] = str(Path(temp).resolve() / "config")
            os.environ["XDG_STATE_HOME"] = str(Path(temp).resolve() / "state")
            run_enospc(args.app.resolve(), args.enospc_mount.resolve(), args.gui_delay)
    else:
        run(args.app.resolve(), args.benchmark.resolve(), args.temp_parent, args.gui_delay)
