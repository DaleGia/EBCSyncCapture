"""Bounded live capture, slow rendering, settings reload and PID-log replay."""
import argparse
import json
import os
from pathlib import Path
import tempfile

import numpy as np

from scientific import ScientificRecording
from raw_timing import RawTimingAudit
from validate_recording_modes import bounded_run, check_raw, events, raw_events_in_camera_epoch


def run(app, storage_bench, pid_replay, parent):
    with tempfile.TemporaryDirectory(dir=parent, prefix="ebc-gui-validation-") as directory:
        root = Path(directory).resolve()
        os.environ["XDG_CONFIG_HOME"] = str(root / "config")
        os.environ["XDG_STATE_HOME"] = str(root / "state")
        settings = root / "config" / "EBCSyncCapture" / "settings.json"
        settings.parent.mkdir(parents=True)
        settings.write_text(json.dumps({
            "version": 1,
            "preview_window_us": 75_000,
            "preview_fps": 15,
            "selected_tab": 4,
            "raw_directory": str(root),
            "overload_policy": "preserve",
        }))
        intervals = {}
        for delay in (0, 200):
            raw_root = root / f"raw-{delay}"
            raw_root.mkdir()
            output = root / f"capture-{delay}.h5"
            pid_log = root / f"pid-{delay}.jsonl"
            options = ["--validation-ui-delay-ms", str(delay)] if delay else []
            bounded_run([app, "--auto-exit-ms", "2300", "--start-preview",
                         "--raw-recording-root", raw_root, "--continuous-hdf5", output,
                         "--pid-log", pid_log, *options])
            raw, proof, _ = check_raw(raw_root, storage_bench)
            reference = root / f"reference-{delay}.h5"
            bounded_run([storage_bench, "write", raw, reference, "none"])
            _, original = raw_events_in_camera_epoch(reference, proof)
            indices, recorded = events(output)
            start = int(np.searchsorted(indices, proof["first_source_index"]))
            tail = start + len(original)
            assert tail <= len(indices) and len(original)
            np.testing.assert_array_equal(indices[start:tail],
                                          np.arange(len(original)) + proof["first_source_index"])
            np.testing.assert_array_equal(recorded[start:tail], original)
            blocks = list(ScientificRecording(output).blocks())
            assert {block["segment"] for block in blocks} == {0}
            assert all(np.all(block["host_valid"]) for block in blocks)
            assert not any(np.any(block["utc_valid"]) for block in blocks)

            audit = RawTimingAudit(raw.parent)
            host = np.concatenate([block["host_ns"] for block in blocks])
            session = np.concatenate([block["session_us"] for block in blocks])
            session_offset = None
            for file_index in (0, len(original) // 2, len(original) - 1):
                file_timestamp = int(original[file_index, 0]) - proof.get("file_to_camera_offset_us", 0)
                clocks = audit.raw_event_time(file_index, file_timestamp)
                assert clocks["host_utc_ns"] == host[start + file_index], clocks
                difference = session[start + file_index] - clocks["session_us"]
                assert session_offset is None or session_offset == difference
                session_offset = difference

            rows = [json.loads(line) for line in pid_log.read_text().splitlines()[1:]]
            iterations = [row for row in rows if row["type"] == "iteration"]
            assert len(iterations) >= 15 and all(
                not row["decision"]["write_attempted"] for row in iterations)
            clocks = [row["sample"]["monotonic_ns"] for row in iterations]
            intervals[delay] = np.median(np.diff(clocks)) / 1e6
            report = bounded_run([pid_replay, pid_log])
            assert str(len(iterations)) in report
            saved = json.loads(settings.read_text())
            assert saved["preview_window_us"] == 75_000 and saved["preview_fps"] == 15
            assert saved["selected_tab"] == 4 and saved["raw_directory"] == str(raw_root)
            print(f"UI delay {delay} ms: {len(original)} exact RAW/HDF5 tuples, "
                  f"{len(iterations)} reproduced PID decisions, "
                  f"median cadence {intervals[delay]:.1f} ms", flush=True)
        assert all(80 <= interval <= 150 for interval in intervals.values()), intervals
        assert abs(intervals[0] - intervals[200]) < 25, intervals


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("application", type=Path)
    parser.add_argument("storage_benchmark", type=Path)
    parser.add_argument("pid_replay", type=Path)
    parser.add_argument("--temp-parent", type=Path)
    args = parser.parse_args()
    run(args.application.resolve(), args.storage_benchmark.resolve(),
        args.pid_replay.resolve(), args.temp_parent)
