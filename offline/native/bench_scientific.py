"""Bounded synthetic benchmark for the EBC-scientific-1 writer and reader."""

import argparse
import resource
import subprocess
import tempfile
import time
from pathlib import Path

import h5py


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
    args = parser.parse_args()
    if args.events <= 0 or args.trials <= 0:
        parser.error("--events and --trials must be positive")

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
                    [args.writer, output, str(args.events), str(level)],
                    check=True,
                    stdout=subprocess.DEVNULL,
                )
                write_wall = time.perf_counter() - before_wall
                write_cpu = child_cpu() - before_cpu
                before_read = time.perf_counter()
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
                    f"{int(h5py.h5z.filter_avail(h5py.h5z.FILTER_DEFLATE))}"
                )
    finally:
        if temporary is not None:
            temporary.cleanup()


if __name__ == "__main__":
    main()
