"""Replay measured covered-camera events with scheduled flashes and writer stalls."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile
import time

import h5py
import numpy as np

from benchmark_combined_capture import fields, limit_output
from scientific import ScientificRecording
from window_audit import load_window_audit, replay_window_mask, unknown_window_spans


HEADER = (b"% camera_integrator_name Prophesee\n"
          b"% format EVT3;width=1280;height=720\n"
          b"% plugin_integrator_name Prophesee\n"
          b"% plugin_name hal_plugin_prophesee\n"
          b"% serial_number window-margin-fixture\n"
          b"% end\n")
BURST_BEGIN, BURST_END = 1_400_000, 1_650_000
BURST_EVENTS = 4_000_000
ONSETS = (1_000_500, 1_520_500, 1_900_500, 2_290_500)
TESTS = {"burst": (0, None), "slow-writer": (260, None), "long-stall": (950, None),
         "stop-in-window": (0, 2_370_000), "writer-overload": (950, None)}
FAULT_COMMAND_LIMIT = 32
BIN_US, PRE_US, POST_US = 10_000, 100_000, 250_000


def chunks(file):
    """Decode packed events and source indices directly from packet tables."""
    blocks = file["events/blocks"]
    packed = file["events/data"]
    offset = 0
    for start in range(0, len(blocks), 512):
        segment, index, source, count, base, _, _ = blocks[start:start + 512].T
        assert np.all(segment == 0) and np.all(count >= 0)
        assert index[0] == offset and np.all(index[1:] == index[:-1] + count[:-1])
        stop = int(index[-1] + count[-1])
        assert stop <= len(packed)
        ids = np.arange(offset, stop) + np.repeat(source - index, count)
        x, yp, delta = packed[offset:stop].T
        yield ids, np.column_stack((np.repeat(base, count) + delta, x, yp & 32767, yp >> 15))
        offset = stop
    # A failed append can leave a trailing data extent that has no index.
    if file.attrs["complete"] == b"yes":
        assert offset == len(packed)


def make_fixture(source, burst_events=BURST_EVENTS):
    before = np.searchsorted(source[:, 0], BURST_BEGIN)
    after = before + burst_events
    if after >= len(source):
        raise ValueError("more decoded background is needed for the burst")
    last = np.searchsorted(source[:, 0], source[after, 0] + 1_150_000)
    if last == len(source):
        raise ValueError("more decoded background is needed for the post-burst tail")
    result = source[:last].copy()
    elapsed = result[before:after, 0] - result[before, 0]
    if elapsed[-1] <= 0:
        raise ValueError("the background burst must span a positive camera time")
    result[before:after, 0] = BURST_BEGIN + elapsed * (BURST_END - BURST_BEGIN - 1) // elapsed[-1]
    result[after:, 0] += BURST_END - result[after, 0]
    injections = []
    for onset in ONSETS:
        on = np.arange(80)
        off = np.arange(85)
        injections.extend([np.column_stack((onset + 5 * on, 912 + on % 5,
                                            603 + on // 5 % 5, np.ones(80, dtype=np.int64))),
                           np.column_stack((onset + 2000 + 325 * off, 912 + off % 5,
                                            603 + off // 5 % 5, np.zeros(85, dtype=np.int64)))])
    all_events = np.concatenate([result, *injections])
    return all_events[np.argsort(all_events[:, 0], kind="stable")]


def encode(path, events):
    """Write address events with explicit high and low timestamp words."""
    with path.open("wb") as output:
        output.write(HEADER)
        for start in range(0, len(events), 65536):
            timestamp, x, y, polarity = events[start:start + 65536].T
            words = np.column_stack((0x8000 | (timestamp >> 12),
                                     0x6000 | (timestamp & 4095),
                                     y, 0x2000 | (polarity << 11) | x))
            output.write(words.astype("<u2").tobytes())


def requested_mask(events, candidates):
    selected = np.zeros(len(events), dtype=bool)
    for time in candidates[:, 1]:
        boundary = time // BIN_US * BIN_US
        left, right = np.searchsorted(events[:, 0], [max(0, boundary - PRE_US),
                                                    boundary + BIN_US + POST_US])
        selected[left:right] = True
    return selected


def missing_ranges(expected, recorded, events):
    absent = np.flatnonzero(expected & ~recorded)
    if not len(absent):
        return []
    missing = []
    for gap in np.split(absent, np.flatnonzero(np.diff(absent) != 1) + 1):
        first, last = int(gap[0]), int(gap[-1])
        missing.append({"source": [first, last + 1],
                        "camera_us": [int(events[first, 0]), int(events[last, 0]) + 1]})
    return missing


def run_case(app, root, results, label, events, baseline, overload_ms, *, compare_lunar=False):
    reference = label == "reference-history"
    stall, cut = TESTS["burst" if reference else label]
    if label == "writer-overload":
        stall = overload_ms
    offered = len(events) if cut is None else int(np.searchsorted(events[:, 0], cut))
    fixture = root / "paced.raw"
    encode(fixture, events[:offered])
    path = root / "selected.h5"
    fault = label == "writer-overload"
    journal_path = results / f"{label}.windows.jsonl"
    command = [app, "--benchmark-window-margin", fixture, path, str(stall),
               str(FAULT_COMMAND_LIMIT if fault else 0), journal_path]
    if reference:
        command.append("--reference-lunar-history")
    log = results / f"{label}.log"
    with log.open("w") as output:
        process = subprocess.run(command, stdout=output, stderr=subprocess.STDOUT, timeout=45,
                                 preexec_fn=limit_output)
    log_text = log.read_text()
    metrics = fields(log, "Live processing summary: ", float)
    replay = fields(log, "Window margin replay: ", float)
    assert metrics["received_events"] == replay["offered_events"] == offered, log
    assert metrics["science_rejected_events"] == metrics["pool_rejected_events"] == 0, log
    assert metrics["continuous_fallback"] == metrics["skipped_detection_bins"] == 0, log

    audit = None
    partial = Path(f"{path}.partial")
    if fault:
        assert process.returncode == 1 and not path.exists() and partial.is_file(), log
        assert "scientific writer queue capacity exceeded" in log_text, log
        audit = ScientificRecording(path).incomplete_writer_audit()
        assert audit["reason"] == "scientific writer queue capacity exceeded"
        assert not audit["tail_coverage_known"] and audit["unlisted_ranges"] == 0
        assert audit["rejected_commands"] == metrics["scientific_rejected_commands"]
        assert metrics["scientific_queue_high_water_commands"] == FAULT_COMMAND_LIMIT
        path = partial
    else:
        assert process.returncode == 0 and path.is_file() and not partial.exists(), log
        assert metrics["processed_events"] == offered, log

    with h5py.File(path) as file:
        assert file.attrs["complete"] == (b"no" if fault else b"yes")
        receipts = file["timing/system"][:]
        segment, start, count, last_time, monotonic, utc = receipts.T
        assert len(receipts) and np.all(segment == 0) and np.all(count > 0)
        assert start[0] == 0 and np.all(start[1:] == start[:-1] + count[:-1])
        receipt_end = int(start[-1] + count[-1])
        assert receipt_end <= offered and np.all(np.diff(monotonic) >= 0) and np.all(utc > 0)
        np.testing.assert_array_equal(last_time, events[start + count - 1, 0])
        if fault:
            dropped_receipts = [entry for entry in audit["abandoned"] if entry["kind"] == "timing_receipts"]
            assert dropped_receipts
            next_source = receipt_end
            for entry in dropped_receipts:
                end_source = entry["last_source_index_exclusive"]
                assert entry["first_source_index"] == next_source < end_source <= offered
                assert entry["last_camera_us_inclusive"] == events[end_source - 1, 0]
                next_source = end_source
        else:
            assert receipt_end == offered
        candidates = file["detections/candidates"][:]
        requested = baseline if fault else requested_mask(events, candidates)
        recorded = np.zeros(len(events), dtype=bool)
        end = 0
        for ids, tuples in chunks(file):
            if not len(ids):
                continue
            assert ids[0] >= end and np.all(np.diff(ids) > 0) and ids[-1] < offered
            np.testing.assert_array_equal(tuples, events[ids])
            assert np.all(requested[ids])
            recorded[ids] = True
            end = ids[-1] + 1

        missing = missing_ranges(requested, recorded, events)
        windows = file["detections/windows"][:]
        missing_rows = file["detections/missing_coverage"][:]
        lunar = None
        if compare_lunar:
            lunar = {name: file[f"detections/{name}"][:].tolist()
                     for name in ("candidates", "lunar_flashes", "lunar_fits", "lunar_trials")}
        if not fault:
            assert all(np.any((candidates[:, 1] >= onset) & (candidates[:, 1] < (onset // BIN_US + 1) * BIN_US) &
                              (np.abs(candidates[:, 2] - 914) <= 2) & (np.abs(candidates[:, 3] - 605) <= 2))
                       for onset in ONSETS), (label, candidates)
            expected = requested.copy()
            expected[offered:] = False
            np.testing.assert_array_equal(recorded, expected)
            if cut is None:
                assert not missing and not len(missing_rows)
                assert np.all(windows[:, 2] == windows[:, 3]) and np.all(windows[:, 6] & 1)
            else:
                assert missing and np.all(windows[-1, 6] & 8)
                assert windows[-1, 3] == events[offered - 1, 0] + 1
                assert any(begin == windows[-1, 3] and end == windows[-1, 2]
                           for _, begin, end, _, _ in missing_rows)
            if label in ("slow-writer", "long-stall"):
                np.testing.assert_array_equal(requested, baseline)
        else:
            assert missing and metrics["scientific_rejected_commands"] > 0

    journal = load_window_audit(journal_path)
    assert journal["closed"] and journal["tail_known"]
    np.testing.assert_array_equal(replay_window_mask(events[:, 0], journal, 0), requested)
    available = np.flatnonzero(replay_window_mask(events[:offered, 0], journal, 0, available_only=True))
    if not fault:
        np.testing.assert_array_equal(available, np.flatnonzero(recorded))
    unknown = unknown_window_spans(journal, 0, [(int(events[0, 0]), int(events[offered - 1, 0]) + 1)])
    assert bool(unknown) == (cut is not None)
    result = {"journal": journal, "journal_recoverable_events": len(available),
              "journal_unknown_camera_spans": unknown,
              "offered_events": offered, "exact_selected_events": int(recorded.sum()),
              "missing_requested_events": sum(last - first for first, last in (row["source"] for row in missing)),
              "missing_reference_ranges": missing, "window_rows": windows.tolist(),
              "hdf5_missing_coverage": missing_rows.tolist(), "file_complete": not fault,
              "timing_receipt_rows": len(receipts), "writer_failure_audit": audit,
              "replay": replay, "metrics": metrics}
    if compare_lunar:
        result["lunar_tables"] = lunar
    (results / f"{label}.json").write_text(json.dumps(result, indent=2) + "\n")
    print(f"{label} | {recorded.sum():,} exact events | {result['missing_requested_events']:,} "
          f"missing requested events | HDF5 {'incomplete' if fault else 'finalized'}", flush=True)
    path.unlink()
    return requested


def interrupted_run(app, root, results, events, baseline):
    fixture = root / "interrupt.raw"
    encode(fixture, events)
    journal_path = results / "interrupted.windows.jsonl"
    command = [app, "--benchmark-window-margin", fixture, root / "interrupted.h5", "0", "0", journal_path]
    with (results / "interrupted.log").open("w") as output:
        worker = subprocess.Popen(command, stdout=output, stderr=subprocess.STDOUT, preexec_fn=limit_output)
        try:
            deadline = time.monotonic() + 15
            while time.monotonic() < deadline and worker.poll() is None:
                if journal_path.is_file() and journal_path.stat().st_size > 128:
                    if load_window_audit(journal_path)["windows"]:
                        break
                time.sleep(0.01)
            else:
                raise RuntimeError("the interrupt fixture never journaled a completed window")
        finally:
            if worker.poll() is None:
                worker.kill()
            worker.wait(timeout=10)
    journal = load_window_audit(journal_path)
    prefix = replay_window_mask(events[:, 0], journal, 0)
    assert not journal["closed"] and not journal["tail_known"]
    assert np.any(prefix) and not np.any(prefix & ~baseline) and np.any(baseline & ~prefix)
    (results / "interrupted.json").write_text(json.dumps({
        "recoverable_prefix_events": int(prefix.sum()),
        "unresolved_reference_events": int((baseline & ~prefix).sum()),
        "journal": journal,
    }, indent=2) + "\n")
    print(f"interrupted | {prefix.sum():,} events selected by surviving journal | tail unknown", flush=True)


def disk_full_run(app, root, results, events, baseline):
    fixture = root / "disk-full.raw"
    encode(fixture, events)
    journal_path = results / "disk-full.windows.jsonl"
    copied_partial = root / "disk-full.partial"
    helper = root / "private-volume-test"
    helper.write_text("""#!/bin/bash
set -euo pipefail
target="$1/selected.h5"
status=0
"$2" --benchmark-window-margin "$3" "$target" 0 0 "$4" || status=$?
[[ $status == 1 && ! -e $target && -f $target.partial ]]
cp -- "$target.partial" "$5"
""")
    helper.chmod(0o755)
    wrapper = Path(__file__).resolve().parent.parent / "scripts/test_recording_enospc.sh"
    log = results / "disk-full.log"
    with log.open("w") as output:
        process = subprocess.run(["bash", wrapper, helper, app, fixture, journal_path, copied_partial],
                                 stdout=output, stderr=subprocess.STDOUT, timeout=45)
    if process.returncode == 77:
        print("disk-full | skipped because private mount namespaces are unavailable", flush=True)
        return
    assert process.returncode == 0 and "insufficient free space" in log.read_text(), log
    journal = load_window_audit(journal_path)
    assert journal["tail_known"]
    np.testing.assert_array_equal(replay_window_mask(events[:, 0], journal, 0), baseline)
    recovered = 0
    with h5py.File(copied_partial) as file:
        assert file.attrs["complete"] == b"no"
        last = 0
        for ids, rows in chunks(file):
            if len(ids):
                assert ids[0] >= last and np.all(np.diff(ids) > 0) and np.all(baseline[ids])
                np.testing.assert_array_equal(rows, events[ids])
                last = ids[-1] + 1
                recovered += len(ids)
    result = {"exact_hdf5_events": recovered, "journal_recoverable_events": int(baseline.sum()),
              "journal": journal}
    (results / "disk-full.json").write_text(json.dumps(result, indent=2) + "\n")
    print(f"disk-full | {recovered:,} exact partial HDF5 events | "
          f"{baseline.sum():,} events selected by the separate journal", flush=True)


def compare_confirmation(app, root, results, fixture, overload_ms):
    production = run_case(app, root, results, "burst", fixture, None, overload_ms, compare_lunar=True)
    reference = run_case(app, root, results, "reference-history", fixture, None, overload_ms,
                         compare_lunar=True)
    np.testing.assert_array_equal(production, reference)
    left, right = (json.loads((results / f"{name}.json").read_text())
                   for name in ("burst", "reference-history"))
    rows = {name: left["lunar_tables"][name] == right["lunar_tables"][name]
            for name in left["lunar_tables"]}
    timings = []
    for run in (left, right):
        flashes = run["lunar_tables"]["lunar_flashes"]
        timings.append({"confirmed": sum(bool(row[15] & 1) for row in flashes),
                        "truncated": sum(bool(row[15] & 2) for row in flashes),
                        "history_evictions": int(run["metrics"]["lunar_history_budget_evictions"]),
                        "confirmation_available_camera_us": [row[5] for row in flashes]})
    assert timings[0]["history_evictions"] > 0 and timings[1]["history_evictions"] == 0
    comparison = {"identical_tables": rows, "production": timings[0], "reference": timings[1],
                  "exact_selected_events": int(production.sum())}
    (results / "confirmation-comparison.json").write_text(json.dumps(comparison, indent=2) + "\n")
    print(f"Confirmation table parity | {rows}", flush=True)
    if not all(rows.values()):
        raise AssertionError("the production history budget changed lunar results")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("app", type=Path)
    parser.add_argument("storage_bench", type=Path)
    parser.add_argument("camera_raw", type=Path)
    parser.add_argument("results", type=Path)
    parser.add_argument("--overload-ms", type=int, default=TESTS["writer-overload"][0],
                        help="fatal-stall probe duration, default 950 ms")
    parser.add_argument("--burst-mev-s", type=int, choices=(16, 20), default=16)
    parser.add_argument("--test-interruption", action="store_true")
    parser.add_argument("--test-disk-full", action="store_true")
    parser.add_argument("--compare-confirmation-history", action="store_true",
                        help="compare only the 20 MEv/s control run with a larger offline history")
    args = parser.parse_args()
    if args.compare_confirmation_history and args.burst_mev_s != 20:
        parser.error("the confirmation comparison requires --burst-mev-s 20")
    if args.compare_confirmation_history and (args.test_interruption or args.test_disk_full):
        parser.error("run the history comparison and fault fixtures separately")
    if not 1 <= args.overload_ms <= 2000:
        parser.error("--overload-ms must be in 1..2000")
    args.results.mkdir()
    app, bench, raw = (part.resolve(strict=True) for part in (args.app, args.storage_bench, args.camera_raw))
    if raw.stat().st_size > 96 << 20:
        raise ValueError("use a short covered-camera RAW of up to 96 MiB")
    with tempfile.TemporaryDirectory(prefix="ebc-window-margin-") as temporary:
        root = Path(temporary)
        extracted = root / "background.h5"
        subprocess.run([bench, "write", raw, extracted, "none"], timeout=45,
                       preexec_fn=limit_output, check=True)
        with h5py.File(extracted) as file:
            if len(file["events/data"]) > 15_000_000:
                raise ValueError("background decode exceeded 15 million events")
            background = np.concatenate([rows for _, rows in chunks(file)])
        extracted.unlink()
        background[:, 0] += 10_000 - background[0, 0]
        fixture = make_fixture(background, args.burst_mev_s * (BURST_END - BURST_BEGIN))
        digest = hashlib.sha256()
        with raw.open("rb") as stream:
            for block in iter(lambda: stream.read(1 << 20), b""):
                digest.update(block)
        (args.results / "fixture.json").write_text(json.dumps({
            "background_sha256": digest.hexdigest(),
            "background_events": len(background),
            "background_duration_us": int(background[-1, 0] - background[0, 0]),
            "replay_events": len(fixture),
            "burst_us": [BURST_BEGIN, BURST_END],
            "burst_events": int(((fixture[:, 0] >= BURST_BEGIN) & (fixture[:, 0] < BURST_END)).sum()),
            "peak_events_per_millisecond": int(np.bincount(fixture[:, 0] // 1000).max()),
            "injected_onsets_us": ONSETS,
        }, indent=2) + "\n")
        del background
        if args.compare_confirmation_history:
            compare_confirmation(app, root, args.results, fixture, args.overload_ms)
            return
        baseline = None
        for label in TESTS:
            selected = run_case(app, root, args.results, label, fixture, baseline, args.overload_ms)
            if label == "burst":
                baseline = selected
        if args.test_interruption:
            interrupted_run(app, root, args.results, fixture, baseline)
        if args.test_disk_full:
            disk_full_run(app, root, args.results, fixture, baseline)


if __name__ == "__main__":
    main()
