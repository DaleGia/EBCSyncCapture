"""Seeded injection/recovery and native binary I/O. No hardware dependency."""

import argparse
import csv
import subprocess
import tempfile
from pathlib import Path

import h5py
import numpy as np


def run(
    exe,
    rows,
    path,
    continuous=False,
    adaptive=False,
    compression=-1,
    pre=10,
    post=25,
    threshold=6,
    limit=20000000,
    bin_us=10000,
    polarity=1,
):
    if rows.dtype != np.int64 or rows.ndim != 2 or rows.shape[1] != 4:
        raise ValueError("int64 t x y p required")
    args = [
        exe,
        path,
        bin_us,
        pre,
        post,
        2,
        2000,
        2,
        polarity,
        threshold,
        4,
        compression,
        int(continuous),
        int(adaptive),
        limit,
    ]
    with tempfile.TemporaryFile() as f:
        rows.tofile(f)
        f.seek(0)
        p = subprocess.run(
            list(map(str, args)), stdin=f, capture_output=True, check=True
        )
    return list(map(float, p.stdout.split()))


def read(path):
    with h5py.File(path) as f:
        if f.attrs.get("complete") != b"yes":
            raise ValueError("incomplete")
        for n, offset, i, count, base in f["blocks"][:]:
            x, yp, dt = f["events"][offset : offset + count].astype("i8").T
            yield i, np.column_stack((dt + base, x, yp & 32767, yp >> 15))


def flash(
    rng,
    contrast,
    rise=500,
    decay=25000,
    fwhm=3,
    shape="gaussian",
    on=0.25,
    off=0.25,
    latency=300,
    refractory=80,
    seeing=0.12,
    spread=0.08,
):
    """Uncalibrated log-contrast crossing model on a 17x17 patch. Times in µs."""
    y, x = np.mgrid[-8:9, -8:9]
    t = np.unique(
        np.r_[np.linspace(0, rise, 32), rise + np.geomspace(1, 4 * decay, 100)]
    ).astype(int)
    tail = np.maximum(0, t - rise)
    light = np.minimum(1, t / rise) * (
        0.65 * np.exp(-tail / 1500) + 0.35 * np.exp(-tail / decay)
    )
    dx, dy = rng.normal(0, seeing, (2, 1, 1))
    r2 = (x - dx) ** 2 + (y - dy) ** 2
    psf = (
        np.exp(-4 * np.log(2) * r2 / fwhm**2)
        if shape == "gaussian"
        else (1 + 4 * (2 ** (1 / 3) - 1) * r2 / fwhm**2) ** -3
    )
    thresholds = (
        rng.lognormal(0, spread, (2, 17, 17)) * np.array([off, on])[:, None, None]
    )
    # Monotone phases permit direct threshold crossing lookup using searchsorted.
    peak = np.log1p(contrast * psf)
    hits = []
    for j, i in np.argwhere(peak >= thresholds[1]):
        signal = np.log1p(contrast * psf[j, i] * light)
        top = signal.argmax()
        ref = 0
        last = -1
        for pol, values, times in [
            (1, signal[: top + 1], t[: top + 1]),
            (0, -signal[top:], t[top:]),
        ]:
            sign = 2 * pol - 1
            while True:
                level = ref + sign * thresholds[pol, j, i]
                k = np.searchsorted(values, sign * level)
                if k >= len(times):
                    break
                when = max(
                    int(times[k] + rng.exponential(latency / (1 + np.expm1(level)))),
                    last + refractory,
                )
                if pol and when > rise + 1500:
                    break
                hits.append((when, i - 8, j - 8, pol))
                last = when
                ref = level
    return np.asarray(hits, dtype="i8").reshape(-1, 4)


def noise(rng, n, span):
    return rng.integers([0, 0, 0, 0], [span, 1280, 720, 2], (n, 4), dtype="i8")


def monte(exe, directory, trials=2000, seed=731, background=10000):
    rng = np.random.default_rng(seed)
    result = []
    with tempfile.TemporaryDirectory() as tmp:
        for first in range(0, trials, 100):
            size = min(100, trials - first)
            span = size * 300000
            parts = [noise(rng, int(span * background / 1e6), span)]
            truth = []
            for k in range(size):
                contrast = float(10 ** rng.uniform(-0.65, 1.4))
                rise = int(10 ** rng.uniform(2, 4))
                decay = int(10 ** rng.uniform(3, 4.65))
                fwhm = rng.uniform(1.5, 6)
                shape = rng.choice(["gaussian", "moffat"])
                onset = k * 300000 + rng.integers(20000, 30000)
                x, y = rng.integers([20, 20], [1260, 700])
                inj = flash(rng, contrast, rise, decay, fwhm, shape)
                parts.append(inj + [onset, x, y, 0])
                truth.append(
                    (
                        onset,
                        x,
                        y,
                        contrast,
                        rise,
                        decay,
                        fwhm,
                        shape,
                        int(inj[:, 3].sum()),
                        len(inj),
                    )
                )
            a = np.vstack(parts)
            a = a[a[:, 0].argsort(kind="stable")]
            out = Path(tmp) / f"{first}.h5"
            run(exe, a, out, pre=1, post=1)
            with h5py.File(out) as f:
                c = f["candidates"][:].reshape(-1, 6)
            for row in truth:
                t, x, y = row[:3]
                match = c[
                    (c[:, 0] >= t)
                    & (c[:, 0] < t + 20000)
                    & ((c[:, 1] - x) ** 2 + (c[:, 2] - y) ** 2 <= 100)
                ]
                result.append(
                    (
                        *row,
                        int(bool(len(match))),
                        int(match[0, 0] - t) if len(match) else -1,
                    )
                )
    with open(Path(directory) / "injections.csv", "x", newline="") as f:
        w = csv.writer(f)
        w.writerow(
            [
                "onset_us",
                "x",
                "y",
                "contrast",
                "rise_us",
                "decay_us",
                "fwhm",
                "shape",
                "on",
                "total",
                "detected",
                "delay_us",
            ]
        )
        w.writerows(result)
    for lo, hi in zip([0, 6, 10, 20, 40, 80], [6, 10, 20, 40, 80, 10**6]):
        group = [r[-2] for r in result if lo <= r[-4] < hi]
        print(lo, len(group), sum(group))


if __name__ == "__main__":
    p = argparse.ArgumentParser()
    p.add_argument("exe")
    p.add_argument("--trials", type=int, default=2000)
    p.add_argument("--directory", default=".")
    p.add_argument("--background", type=int, default=10000)
    a = p.parse_args()
    monte(a.exe, a.directory, a.trials, background=a.background)
