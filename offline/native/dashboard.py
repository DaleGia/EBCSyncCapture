"""Interactive native acquisition emulator. Run after building the parent module."""

import argparse
import csv
import os
import subprocess
import threading
import time
from collections import deque

import matplotlib.pyplot as plt
import numpy as np
from ebc_native import PID
from matplotlib.widgets import Button, Slider

from experiment import flash, noise


class Emulator:
    def __init__(self, exe, out, seed=31):
        self.rng = np.random.default_rng(seed)
        self.target = 200000
        self.factor = 1.0
        self.bias = 40
        self.auto = True
        self.inject = False
        self.pid = PID(1, 0.1, 0, 0.1, 0, 100, 2)
        self.stats = (0, 0, 0, 0, 0, 0)
        self.hits = 0
        self.last_hit = -(10**9)
        self.history = deque(maxlen=300)
        self.error = ""
        self.now = 0
        self.last_control = 0
        self.rates = []
        self.preview = np.zeros((180, 320))
        self.file = open(str(out) + ".csv", "x", newline="")  # noqa: SIM115 - closed after the acquisition thread joins
        self.log = None
        self.proc = subprocess.Popen(
            [
                exe,
                out,
                "10000",
                "10",
                "25",
                "2",
                "2000",
                "2",
                "1",
                "6",
                "4",
                "-1",
                "0",
                "0",
                "20000000",
            ],
            env={**os.environ, "EBC_PROGRESS": "1"},
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        self.thread = threading.Thread(target=self.monitor)
        self.thread.start()

    def monitor(self):
        for line in self.proc.stderr:
            try:
                stats = tuple(map(int, line.split()))
                if len(stats) != 6:
                    raise ValueError
            except ValueError:
                self.error = line.decode(errors="replace")
                continue
            self.stats = stats
            self.hits += stats[-1]
            if stats[-1]:
                self.last_hit = stats[0]

    def tick(self):
        rate = 200000 * self.factor * np.exp(0.09 * (50 - self.bias))
        n = min(200000, self.rng.poisson(rate * 0.1))
        a = noise(self.rng, n, 100000)
        burst = self.inject
        self.inject = False
        if burst:
            a = np.vstack((a, flash(self.rng, 5) + [1000, 914, 605, 0]))
        a = a[a[:, 0] < 100000]
        a = a[a[:, 0].argsort(kind="stable")]
        self.preview = np.histogram2d(
            a[:, 2], a[:, 1], bins=(180, 320), range=((0, 720), (0, 1280))
        )[0]
        a[:, 0] += self.now
        self.now += 100000
        self.proc.stdin.write(a.tobytes())
        self.proc.stdin.flush()
        if not burst:
            self.rates.append(n * 10)
        else:
            self.last_control = self.now
        if self.now % 1000000 == 0:
            _t, lag, iq, oq, saved, _ = self.stats
            freeze = (
                not self.auto
                or self.now - max(self.last_hit, self.last_control) <= 1000000
                or not self.rates
            )
            r = float(np.median(self.rates)) if self.rates else 0.0
            d = self.pid.update(r, self.target, 1, self.bias, freeze)
            row = dict(
                t=self.now / 1e6,
                rate=r,
                target=self.target,
                bias=self.bias,
                lag_ms=lag / 1000,
                input_q=iq,
                writer_q=oq,
                saved=saved,
                seeds=self.hits,
                **d,
            )
            if self.log is None:
                self.log = csv.DictWriter(self.file, fieldnames=row)
                self.log.writeheader()
            self.log.writerow(row)
            self.file.flush()
            self.history.append(row)
            self.bias = d["requested"]
            self.rates.clear()

    def close(self):
        try:
            self.proc.stdin.close()
        except BrokenPipeError:
            pass
        self.thread.join()
        self.file.close()
        if self.proc.wait():
            raise RuntimeError(self.error)
        return self.proc.stdout.read().decode().strip()


def dashboard(sim, frames=0):
    fig = plt.figure(figsize=(12, 7))
    fig.suptitle("EBCSyncCapture   /   simulated acquisition", fontweight="bold")
    axes = [fig.add_axes([0.53, y, 0.43, 0.16]) for y in (0.73, 0.515, 0.30, 0.085)]
    image = fig.add_axes([0.05, 0.51, 0.42, 0.38])
    image.axis("off")
    im = image.imshow(sim.preview, vmin=0, vmax=5, cmap="inferno")
    status = fig.text(0.05, 0.405, "", fontsize=10)
    sliders = [
        Slider(fig.add_axes([0.16, y, 0.24, 0.032]), name, lo, hi, valinit=start)
        for y, name, lo, hi, start in [
            (0.32, "Target kEv/s", 50, 600, 200),
            (0.25, "Light factor", 0.2, 3, 1),
        ]
    ]
    flash_button = Button(fig.add_axes([0.05, 0.105, 0.19, 0.075]), "Inject flash")
    auto = Button(fig.add_axes([0.26, 0.105, 0.19, 0.075]), "Lock bias")

    def toggle(_):
        sim.auto = not sim.auto
        auto.label.set_text("Lock bias" if sim.auto else "Resume PID")

    auto.on_clicked(toggle)
    flash_button.on_clicked(lambda _: setattr(sim, "inject", True))

    def draw():
        sim.target = int(sliders[0].val * 1000)
        sim.factor = sliders[1].val
        im.set_data(sim.preview)
        _t, lag, iq, oq, saved, _ = sim.stats
        status.set_text(
            f"Bias {sim.bias}    |    Trigger seeds {sim.hits}    |    Saved events {saved:,}\nDetector backlog {lag / 1000:.1f} ms    |    Queues {iq}/8 and {oq}/8\n{sim.error or ('Backlog warning' if lag > 50000 or max(iq, oq) >= 4 else 'Simulation running')}"
        )
        history = list(sim.history)
        if history:
            for ax, keys in zip(
                axes,
                [
                    ("rate", "target"),
                    ("bias", "requested"),
                    ("p", "i", "d"),
                    ("lag_ms",),
                ],
            ):
                ax.clear()
                for k in keys:
                    ax.plot([r["t"] for r in history], [r[k] for r in history], label=k)
                ax.legend(fontsize=8, ncol=3)
                ax.grid(alpha=0.2)
            axes[-1].set_xlabel("Simulated time (s)")
        fig.canvas.draw_idle()

    if frames:
        for k in range(frames):
            sim.inject = k == frames // 2
            sim.tick()
        draw()
        fig.savefig(str(sim.file.name) + ".png")
        plt.close(fig)
        return
    stop = threading.Event()

    def loop():
        try:
            while not stop.is_set():
                begin = time.monotonic()
                sim.tick()
                stop.wait(max(0, 0.1 - time.monotonic() + begin))
        except (OSError, ValueError, RuntimeError) as err:
            sim.error = str(err)

    worker = threading.Thread(target=loop)
    worker.start()
    timer = fig.canvas.new_timer(interval=350)
    timer.add_callback(draw)
    timer.start()
    try:
        plt.show()
    finally:
        stop.set()
        worker.join()


if __name__ == "__main__":
    p = argparse.ArgumentParser()
    p.add_argument("exe")
    p.add_argument("output")
    p.add_argument("--frames", type=int, default=0)
    a = p.parse_args()
    s = Emulator(a.exe, a.output)
    try:
        dashboard(s, a.frames)
    finally:
        print(s.close())
