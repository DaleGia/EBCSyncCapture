"""Replay a memory-mapped decoded observation through native acquisition."""

import argparse
import json
import subprocess
import time
from pathlib import Path

import h5py
import numpy as np


def playback(
    exe,
    input_path,
    path,
    profile=None,
    continuous=False,
    adaptive=False,
    speed=0,
    compress=False,
):
    rows = np.load(input_path, allow_pickle=False, mmap_mode="r")
    if (
        rows.dtype != np.int64
        or rows.ndim != 2
        or rows.shape[1] != 4
        or not rows.flags.c_contiguous
    ):
        raise ValueError("C contiguous int64 (t,x,y,p) required")
    if speed < 0:
        raise ValueError("speed must be nonnegative")
    cfg = {
        "version": 1,
        "bin_us": 10000,
        "pre_us": 100000,
        "post_us": 250000,
        "radius": 2,
        "lookback_us": 2000,
        "neighbours": 2,
        "polarity": 1,
        "events": 6,
        "unique": 4,
        "cluster_radius": 5,
        "motion": False,
    }
    if profile:
        updates = json.loads(Path(profile).read_text())
        if set(updates) - set(cfg):
            raise ValueError("unknown profile option")
        cfg.update(updates)
    if (
        cfg["version"] != 1
        or min(cfg["pre_us"], cfg["post_us"]) < 0
        or cfg["bin_us"] <= 0
        or cfg["cluster_radius"] != 5
        or cfg["motion"]
    ):
        raise ValueError(
            "native trigger supports radius 5 and stationary seeds only, use tracks.associate for motion"
        )
    b = cfg["bin_us"]
    args = [
        exe,
        path,
        b,
        -(-cfg["pre_us"] // b),
        -(-cfg["post_us"] // b),
        cfg["radius"],
        cfg["lookback_us"],
        cfg["neighbours"],
        cfg["polarity"],
        cfg["events"],
        cfg["unique"],
        1 if compress else -1,
        int(continuous),
        int(adaptive),
        20000000,
    ]
    with subprocess.Popen(
        list(map(str, args)), stdin=subprocess.PIPE, stdout=subprocess.PIPE
    ) as proc:
        try:
            start = time.monotonic()
            for i in range(0, len(rows), 16384):
                if speed:
                    time.sleep(
                        max(
                            0,
                            (int(rows[i, 0]) - int(rows[0, 0])) * 1e-6 / speed
                            + start
                            - time.monotonic(),
                        )
                    )
                proc.stdin.write(rows[i : i + 16384].tobytes())
            proc.stdin.close()
            result = proc.stdout.read().decode().strip()
            if proc.wait():
                raise RuntimeError("recorder failed")
        except BaseException:
            proc.kill()
            raise
    with h5py.File(path, "r+") as f:
        f.attrs["profile"] = json.dumps(cfg)
        f.attrs["input_count"] = len(rows)
    return result


if __name__ == "__main__":
    p = argparse.ArgumentParser()
    for key in ["exe", "input_path", "path"]:
        p.add_argument(key)
    p.add_argument("--profile")
    p.add_argument("--speed", type=float, default=0)
    for key in ["continuous", "adaptive", "compress"]:
        p.add_argument("--" + key, action="store_true")
    print(playback(**vars(p.parse_args())))
