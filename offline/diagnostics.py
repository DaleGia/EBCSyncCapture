"""Offline controller experiment and overload decisions, no device commands."""

import csv
from collections import deque

import numpy as np
from ebc_native import PID


class Monitor:
    def __init__(self):
        self.level = 0

    def sample(
        self,
        lag_ms,
        fill,
        history_ms,
        pre_ms,
        policy="preserve",
        locked=True,
        writer_failed=False,
        stalled=False,
    ):
        if (
            lag_ms < 0
            or not 0 <= fill <= 1
            or policy not in ("preserve", "realtime", "adaptive")
        ):
            raise ValueError("monitor sample")

        def level(scale):
            return sum(
                lag_ms >= d * scale or fill >= f * scale
                for d, f in zip((50, 250, 1000), (0.5, 0.75, 0.9))
            )

        self.level = max(level(1), min(self.level, level(0.85)))
        if writer_failed:
            return 3, "recording failed"
        if stalled:
            return 3, "input stalled"
        if history_ms <= pre_ms + lag_ms:
            self.level = 3
        if self.level < 3:
            return self.level, ("normal", "reduce refresh", "disable preview")[
                self.level
            ]
        if policy == "adaptive" and not locked:
            return 3, "reduce target"
        if policy == "realtime":
            return 3, "skip and log detection interval"
        return 3, "protect recording and flag coverage risk"


def simulate():
    pid = PID(1, 0.1, 0, 0.1, 0, 100, 2)
    bias = 38
    target = 1e6
    history = deque(maxlen=5)
    for t in range(150):
        rate = target * np.exp((50 - bias) * 0.12)
        burst = 80 <= t < 83
        if burst:
            rate *= 25
        else:
            history.append(rate)
        smooth = float(np.median(history)) if history else target
        d = pid.update(smooth, target, 1, bias, burst)
        yield dict(second=t, rate=rate, smooth=smooth, target=target, bias=bias, **d)
        if bias != d["requested"]:
            # Discard stale rates collected at other thresholds.
            history.clear()
        bias = d["requested"]


def report(prefix):
    import matplotlib.pyplot as plt

    rows = list(simulate())
    with open(str(prefix) + ".csv", "x", newline="") as f:
        w = csv.DictWriter(f, fieldnames=rows[0])
        w.writeheader()
        w.writerows(rows)
    fig, axes = plt.subplots(4, 1, sharex=True, figsize=(10, 8), layout="constrained")
    for ax, keys, title in zip(
        axes,
        [
            ("rate", "target", "smooth"),
            ("bias", "requested"),
            ("p", "i", "d"),
            ("error",),
        ],
        ["Events/s", "Threshold index", "PID terms", "Log rate ratio"],
    ):
        for key in keys:
            ax.plot([r[key] for r in rows], label=key)
        ax.axvspan(80, 83, alpha=0.15, color="orange")
        ax.set_ylabel(title)
        ax.legend(loc="upper right", ncols=3)
    axes[0].set_yscale("log")
    axes[-1].set_xlabel("Time (s)")
    fig.suptitle("Simulated automatic bias response • orange marks inhibition")
    fig.savefig(str(prefix) + ".png")
    plt.close(fig)


if __name__ == "__main__":
    report("pid")
