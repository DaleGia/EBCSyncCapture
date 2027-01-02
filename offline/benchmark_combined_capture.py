"""Verify paced production acquisition, detection and continuous HDF5 together."""

import argparse
import json
from pathlib import Path
import resource
import subprocess
import tempfile
import time

import h5py
import numpy as np

RATES = {"sustained": (10_000_000, 100_000_000), "burst": (20_000_000, 10_000_000)}
PATTERN_LENGTH = 262_144
MAX_FILE_BYTES = 768 << 20


def reference_pattern():
    """Generate the published fixture from its seed, independently of the app."""
    mask = (1 << 64) - 1
    state = 0x45424353594E43
    pattern = np.empty((PATTERN_LENGTH, 3), dtype=np.uint16)
    for i in range(PATTERN_LENGTH):
        state ^= state >> 12
        state ^= (state << 25) & mask
        state ^= state >> 27
        word = (state * 0x2545F4914F6CDD1D) & mask
        pattern[i] = word % 1280, (word >> 16) % 720, (word >> 32) & 1
    return pattern


def fields(log, prefix, numeric_type):
    with log.open() as stream:
        for line in stream:
            if line.startswith(prefix):
                return {key: numeric_type(value) for key, value in
                        (field.split("=", 1) for field in line[len(prefix):].split())
                        if key not in ("scenario", "transport_loss")}
    raise ValueError(f"{log}: missing {prefix}")


def check_events(path, complete, rate, offered, pattern, codec):
    """Verify every indexed row and return the complement of known source ranges."""
    source_end = data_end = 0
    missing = []
    with h5py.File(path) as handle:
        tag = lambda group, label: np.bytes_(group.attrs[label])
        assert tag(handle, "schema") == b"EBC-scientific-1"
        assert tag(handle, "complete") == (b"yes" if complete else b"no")
        data = handle["events/data"]
        blocks = handle["events/blocks"]
        # These HDF5 packet tables are one-dimensional arrays of fixed-size rows.
        assert data.ndim == 1 and data.dtype.shape == (3,)
        assert blocks.ndim == 1 and blocks.dtype.shape == (7,)
        assert data.compression == (None if codec == "none" else "gzip")
        if codec != "none":
            assert data.compression_opts == int(codec)
        receipts = handle["timing/system"]
        # In this fixture each acquisition block fits in one HDF5 index row.
        # Require its timing receipt even in the deliberately aborted output.
        assert len(receipts) == len(blocks)
        for start in range(0, len(blocks), 1024):
            segment, offset, source, count, base, begin, end = blocks[start:start + 1024].astype(np.int64).T
            assert np.all(segment == 0) and np.all(count > 0)
            assert offset[0] == data_end and np.all(offset[1:] == offset[:-1] + count[:-1])
            assert source[0] >= source_end and np.all(source[1:] >= source[:-1] + count[:-1])
            assert np.all(source + count <= offered)
            assert np.all(base >= begin) and np.all(end >= base)
            first_times = source * 1_000_000 // rate
            last_times = (source + count - 1) * 1_000_000 // rate
            assert np.all(first_times >= begin) and np.all(last_times <= end)
            receipt = receipts[start:start + 1024]
            np.testing.assert_array_equal(receipt[:, :4].T, (segment, source, count, last_times))
            assert np.all(receipt[:, 4] >= 0) and np.all(np.diff(receipt[:, 4]) >= 0)
            assert np.all(receipt[:, 5] > 0)
            for next_source, next_end in zip(source.tolist(), (source + count).tolist()):
                if next_source > source_end:
                    missing.append([source_end, next_source])
                source_end = next_end
            next_data_end = int(offset[-1] + count[-1])
            assert next_data_end <= len(data)
            item = np.arange(data_end, next_data_end, dtype=np.int64)
            item += np.repeat(source - offset, count)
            coordinates = pattern[item % PATTERN_LENGTH]
            x, yp, delta = data[data_end:next_data_end].T
            np.testing.assert_array_equal(x, coordinates[:, 0])
            np.testing.assert_array_equal(yp & 32767, coordinates[:, 1])
            np.testing.assert_array_equal(yp >> 15, coordinates[:, 2])
            np.testing.assert_array_equal(np.repeat(base, count) + delta, item * 1_000_000 // rate)
            data_end = next_data_end
        if source_end < offered:
            missing.append([source_end, offered])
        unindexed_rows = len(data) - data_end
        if complete:
            assert not missing and not unindexed_rows and data_end == offered
            np.testing.assert_array_equal(handle["timing/segments"][:], [[0, 0, 0, 0, offered]])
    return data_end, unindexed_rows, missing


def limit_output():
    resource.setrlimit(resource.RLIMIT_FSIZE, (MAX_FILE_BYTES, MAX_FILE_BYTES))


def run_case(app, scenario, codec, forced, results, pattern):
    rate, offered = RATES[scenario]
    label = f"{scenario}-{codec}" + ("-forced" if forced else "")
    with tempfile.TemporaryDirectory(prefix="ebc-combined-") as temporary:
        output = Path(temporary) / "benchmark.h5"
        log = results / f"{label}.log"
        command = [app, "--benchmark-throughput", scenario, output, codec]
        if forced:
            command.append("--force-writer-overload")
        with log.open("w") as stream:
            completed = subprocess.run(command, stdout=stream, stderr=subprocess.STDOUT,
                                       timeout=120, preexec_fn=limit_output)
        info = fields(log, "Live processing summary: ", float)
        timing = fields(log, "Throughput benchmark: ", float)
        assert timing["offered_events"] == info["received_events"] == offered
        assert info["scientific_hdf5_enabled"] == 1 and info["detection_enabled"] == 1
        complete = completed.returncode == 0
        assert bool(info["scientific_finalized"]) == complete
        assert output.is_file() == complete
        if complete:
            assert not forced and not Path(f"{output}.partial").exists()
            assert info["processed_events"] == info["scientific_written_events"] == offered
        else:
            assert completed.returncode == 1 and not output.exists(), log
            contents = log.read_text()
            assert "benchmark recording remained incomplete" in contents, log
            assert "HDF5 incomplete" in contents, log
            if forced:
                assert "scientific writer queue capacity exceeded" in contents, log
            output = Path(f"{output}.partial")
        verify_start = time.monotonic()
        verified, unindexed, missing = check_events(output, complete, rate, offered, pattern, codec)
        verify_seconds = time.monotonic() - verify_start
        if forced:
            assert missing and info["scientific_rejected_events"] > 0
        record = {
            "scenario": label, "state": "complete" if complete else "incomplete",
            "verified_events": verified, "source_ranges_missing_from_index": missing,
            "unindexed_packed_rows": unindexed, "recording_bytes": output.stat().st_size,
            "verify_seconds": round(verify_seconds, 3), "timing": timing, "metrics": info,
        }
        (results / f"{label}.json").write_text(json.dumps(record, indent=2) + "\n")
        missing_count = sum(end - begin for begin, end in missing)
        input_rate = offered / timing["feed_wall_s"] / 1e6
        print(f"| {label} | {record['state']} | {input_rate:.2f} | {verified:,} | {missing_count:,} | "
              f"{info['peak_sampled_processing_lag_us'] / 1000:.1f} | "
              f"{info['peak_sampled_recording_lag_us'] / 1000:.1f} | "
              f"{info['scientific_queue_high_water_bytes'] / 1e6:.1f} |", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("app", type=Path)
    parser.add_argument("report", type=Path)
    args = parser.parse_args()
    args.report.mkdir()
    pattern = reference_pattern()
    print("| Scenario | Result | Offered MEv/s | Verified events | Missing from index | Peak processing lag ms | Peak writer lag ms | Writer queue peak MB |")
    print("| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |", flush=True)
    for scenario in RATES:
        for codec in ("none", "1", "6"):
            run_case(args.app.resolve(strict=True), scenario, codec, False, args.report, pattern)
    run_case(args.app.resolve(strict=True), "burst", "none", True, args.report, pattern)


if __name__ == "__main__":
    main()
