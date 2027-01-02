"""Bounded synthetic benchmark for the EBC-scientific-1 writer and reader."""

import argparse
import resource
import subprocess
import sys
import tempfile
import time
from pathlib import Path

import h5py
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from scientific import ScientificRecording


def verify(path, event_count, compression):
    count = 0
    for block in ScientificRecording(path).blocks():
        observed = block["events"]
        if block["source_index"] != count or block["segment"] != 0:
            raise ValueError(f"unexpected source index or segment at {count}")
        indices = np.arange(count, count + len(observed), dtype=np.int64)
        expected = np.column_stack((indices // 10, indices * 73 % 1280,
                                    indices * 151 % 720, indices % 2))
        np.testing.assert_array_equal(observed, expected)
        count += len(observed)
    with h5py.File(path) as handle:
        data = handle["events/data"]
        if (data.compression, data.compression_opts) != (
                (None, None) if compression == -1 else ("gzip", compression)):
            raise ValueError(f"unexpected HDF5 compression for level {compression}")
    if count != event_count:
        raise ValueError(f"event count mismatch: {count} != {event_count}")
    return count


def child_cpu():
    usage = resource.getrusage(resource.RUSAGE_CHILDREN)
    return usage.ru_utime + usage.ru_stime


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("writer", type=Path)
    parser.add_argument("--events", type=int, default=2_000_000)
    parser.add_argument("--trials", type=int, default=3)
    parser.add_argument("--compression", type=int, nargs="+", default=[-1, 1, 6])
    parser.add_argument("--directory", type=Path)
    parser.add_argument("--async-verify", action="store_true",
                        help="benchmark the asynchronous production writer and verify source indices and tuples")
    args = parser.parse_args()
    if args.events <= 0 or args.trials <= 0:
        parser.error("--events and --trials must be positive")
    if args.async_verify and (args.events > 10_000_000 or args.directory):
        parser.error("--async-verify allows up to 10 million events in temporary storage")

    temporary = None
    directory = args.directory
    if directory is None:
        temporary = tempfile.TemporaryDirectory()
        directory = Path(temporary.name)
    directory.mkdir(parents=True, exist_ok=True)

    print(
        "compression,trial,events,write_wall_s,write_cpu_s,write_mev_s,bytes_per_event,"
        "read_wall_s,read_mev_s,deflate_available"
    )
    try:
        for level in args.compression:
            for trial in range(1, args.trials + 1):
                output = directory / f"scientific-c{level}-r{trial}.h5"
                before_cpu = child_cpu()
                before_wall = time.perf_counter()
                subprocess.run(
                    [args.writer, output, str(args.events), str(level),
                     *(["--async"] if args.async_verify else [])],
                    check=True, timeout=120,
                    stdout=subprocess.DEVNULL,
                )
                write_wall = time.perf_counter() - before_wall
                write_cpu = child_cpu() - before_cpu
                before_read = time.perf_counter()
                if args.async_verify:
                    count = verify(output, args.events, level)
                else:
                    with h5py.File(output, "r") as handle:
                        count = 0
                        data = handle["events/data"]
                        for begin in range(0, data.shape[0], 1_000_000):
                            count += len(data[begin : begin + 1_000_000])
                read_wall = time.perf_counter() - before_read
                if count != args.events:
                    raise RuntimeError(f"event count mismatch: {count} != {args.events}")
                print(
                    f"{level},{trial},{count},{write_wall:.6f},{write_cpu:.6f},"
                    f"{count / write_wall / 1e6:.3f},"
                    f"{output.stat().st_size / count:.4f},{read_wall:.6f},"
                    f"{count / read_wall / 1e6:.3f},"
                    f"{int(h5py.h5z.filter_avail(h5py.h5z.FILTER_DEFLATE))}",
                    flush=True,
                )
                if args.async_verify:
                    output.unlink()
    finally:
        if temporary is not None:
            temporary.cleanup()


if __name__ == "__main__":
    main()
