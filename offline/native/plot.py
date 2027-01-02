"""Plot measured synthetic recovery with Wilson intervals and high-rate stress results."""

import sys
from pathlib import Path

import matplotlib.pyplot as plt
import numpy as np

root = Path(sys.argv[1])
data = np.genfromtxt(
    root / "injections.csv", delimiter=",", names=True, dtype=None, encoding="utf8"
)
paired = np.loadtxt(root / "paired.txt", usecols=(0, 2, 3))
fig, axes = plt.subplots(1, 2, figsize=(12, 5.8))
fig.subplots_adjust(left=0.08, right=0.97, bottom=0.23, top=0.74, wspace=0.25)
fig.text(
    0.08, 0.91, "Synthetic flash recovery", fontsize=21, weight="bold", color="#142b45"
)
fig.text(
    0.08,
    0.84,
    "Native multiscale trigger  /  1280 × 720 pixels  /  500 µs to 20 ms windows",
    fontsize=12,
    color="#46607a",
)
ax, bx = axes
for a in axes:
    a.set_ylim(-4, 110)
    a.set_yticks(range(0, 101, 20))
    a.grid(axis="y", color="#d7dfe6")
    a.spines[["top", "right"]].set_visible(False)
    a.set_ylabel("Recovered (%)")
ax.set_title("10,000 background events/s", loc="left", weight="bold")
for i, (lo, hi) in enumerate(zip([0, 6, 10, 20, 40, 80], [6, 10, 20, 40, 80, 10**6])):
    group = data["detected"][(data["on"] >= lo) & (data["on"] < hi)]
    n = len(group)
    if not n:
        continue
    p = group.mean()
    z = 1.96
    m = (p + z * z / (2 * n)) / (1 + z * z / n)
    h = z * np.sqrt(p * (1 - p) / n + z * z / (4 * n * n)) / (1 + z * z / n)
    ax.bar(i, 100 * p, color="#137e80", width=0.65)
    ax.vlines(i, 100 * (m - h), 100 * (m + h), color="#102a43", lw=2)
    ax.text(
        i,
        6 if p > 0.2 else 12,
        f"{group.sum()}/{n}",
        ha="center",
        fontsize=8,
        color="white" if p > 0.2 else "#142b45",
    )
ax.set_xticks(range(6), ["0–5", "6–9", "10–19", "20–39", "40–79", "80+"])
ax.set_xlabel("Simulated ON events per flash")
bx.set_title("20 million background events/s", loc="left", weight="bold")
for i, label, color, style in [
    (0, "Fixed", "#137e80", "o-"),
    (1, "Adaptive", "#c15722", "s--"),
]:
    x = paired[2 + i :: 2]
    bx.plot(x[:, 0], x[:, 1], style, label=label, color=color, lw=2)
bx.set_xticks(paired[2::2, 0])
bx.set_xlabel("Injected ON events per compact burst")
bx.legend(loc="lower right", frameon=False)
fig.text(
    0.08,
    0.096,
    "Left: 2,000 model flashes with 95% Wilson intervals.   Right: 100 controlled bursts per level on one shared noise sample.",
    fontsize=10,
)
fig.text(
    0.08,
    0.045,
    "The two experiments use different sources. Neither measures sensitivity on sky.",
    color="#46607a",
    fontsize=10,
)
fig.savefig(root / "recovery.png", dpi=150)
