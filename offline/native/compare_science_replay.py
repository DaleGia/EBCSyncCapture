"""Compare candidate decisions and saved source rows before and after optimization."""

import argparse
from pathlib import Path
import tempfile

import h5py
import numpy as np

from validate_lunar_replay import scene_data, verify


def compare(baseline, optimized):
    quiet = 2_000_000
    scenes = scene_data(1, quiet)
    with tempfile.TemporaryDirectory(prefix="ebc-science-parity-") as directory:
        root = Path(directory)
        old, new = root / "old", root / "new"
        old.mkdir()
        new.mkdir()
        for profile in ("night", "day"):
            old_metrics, old_rows, _ = verify(baseline, old, scenes, profile, 500, quiet)
            new_metrics, new_rows, _ = verify(optimized, new, scenes, profile, 500, quiet)
            np.testing.assert_array_equal(old_rows, new_rows)
            with h5py.File(old / f"{profile}-500.h5") as before, h5py.File(new / f"{profile}-500.h5") as after:
                tables = []

                def collect(path, obj):
                    if isinstance(obj, h5py.Dataset):
                        tables.append(path)

                before["detections"].visititems(collect)
                for table in tables:
                    key = f"detections/{table}"
                    np.testing.assert_array_equal(before[key][:], after[key][:], err_msg=key)
                assert len(after["detections/candidates"]) > 0 and len(new_rows) > 0
            assert old_metrics["scenes"] == new_metrics["scenes"]
            print(f"{profile}: identical detection tables and {len(new_rows):,} original source rows", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("baseline", type=Path)
    parser.add_argument("optimized", type=Path)
    args = parser.parse_args()
    compare(args.baseline.resolve(), args.optimized.resolve())
