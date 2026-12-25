"""One file per observation. Integer camera microseconds and Unix nanoseconds."""

import json

import h5py
import numpy as np

SECOND = 1_000_000
NS = 1_000_000_000


def utc_ns(sec, nsec):
    if not 0 <= nsec < NS:
        raise ValueError("nanoseconds out of range")
    return int(sec) * NS + int(nsec)


def pulses(camera_us, matched_utc_ns):
    """Input UTC must already be associated with a physical edge. -1 = unknown."""
    ts = np.asarray(camera_us, dtype="i8")
    utc = np.asarray(matched_utc_ns, dtype="i8")
    if len(ts) != len(utc) or np.any(ts < 0) or np.any(np.diff(ts) <= 0):
        raise ValueError("invalid PPS sequence")
    dt = np.diff(ts, prepend=-2 * SECOND)
    valid = np.abs(dt - SECOND) <= 1000
    return np.column_stack((ts, utc, np.where(valid, dt - SECOND, 0), valid))


def interpolate(t, anchors):
    """Only between two known adjacent PPS edges. No extrapolation or epoch float."""
    out = np.full(len(t), -1, dtype="i8")
    if len(anchors) < 2:
        return out
    p, u, _, valid = anchors.T
    j = np.clip(np.searchsorted(p, t, side="right") - 1, 0, len(p) - 2)
    dt = p[j + 1] - p[j]
    good = (
        (u[j] >= 0)
        & (u[j + 1] - u[j] == NS)
        & (valid[j + 1] == 1)
        & (t >= p[j])
        & (t <= p[j + 1])
    )
    out[good] = u[j[good]] + ((t[good] - p[j[good]]) * NS + dt[good] // 2) // dt[good]
    return out


def table(f, name, rows, cols):
    data = np.asarray(rows, dtype="i8").reshape(-1, len(cols.split()))
    f.create_dataset(name, data=data).attrs["columns"] = cols


class Archive:
    def __init__(self, path, profile, metadata=None):
        self.f = h5py.File(path, "x")
        self.f.attrs.update(
            schema="EBC-offline-1",
            complete=False,
            profile=json.dumps(profile),
            metadata=json.dumps(metadata or {}),
        )
        self.data = self.f.create_dataset(
            "events/data",
            (0, 3),
            maxshape=(None, 3),
            dtype="<u2",
            chunks=(8192, 3),
            compression="gzip",
            compression_opts=1,
            shuffle=True,
        )
        self.data.attrs["columns"] = "x y_with_p_bit15 dt_us"
        self.blocks = []
        self.anchors = []
        self.segments = []
        self.index = 0
        self.system = []
        self.current = None

    def __enter__(self):
        return self

    def segment(self, sid, origin, session_start, pps):
        if self.current is not None and sid <= self.current:
            raise ValueError("segment order")
        self.current = sid
        self.last = -1
        self.source_end = 0
        self.segments.append((sid, origin, session_start))
        self.anchors.extend((sid, *row) for row in pps)

    def append(self, a, first, receipt=None):
        if not len(a):
            return
        if (
            self.current is None
            or first < self.source_end
            or a.dtype != np.int64
            or a.shape[1] != 4
        ):
            raise ValueError("segment or source order")
        t, x, y, p = a.T
        if (
            t[0] < self.last
            or np.any(t[1:] < t[:-1])
            or np.any(a < 0)
            or x.max() > 65535
            or y.max() > 32767
            or p.max() > 1
        ):
            raise ValueError("event range")
        self.last = int(t[-1])
        self.source_end = first + len(a)

        packed = np.empty((len(a), 3), dtype="<u2")
        packed[:, 0] = x
        packed[:, 1] = y | (p << 15)
        i = 0
        while i < len(a):
            k = np.searchsorted(t, int(t[i]) + 10000)
            packed[i:k, 2] = t[i:k] - t[i]
            if receipt is not None:
                self.system.append((self.current, first + i, k - i, t[-1], *receipt))
            self.blocks.append((self.current, self.index + i, first + i, k - i, t[i]))
            i = k
        self.data.resize(self.index + len(a), axis=0)
        self.data[self.index :] = packed
        self.index += len(a)

    def __exit__(self, kind, *_):
        try:
            table(
                self.f,
                "events/blocks",
                self.blocks,
                "segment offset source count base_us",
            )
            table(
                self.f, "timing/segments", self.segments, "segment origin_us session_us"
            )
            table(
                self.f,
                "timing/pps",
                self.anchors,
                "segment camera_us utc_ns jitter_us jitter_valid",
            )
            table(
                self.f,
                "timing/system",
                self.system,
                "segment source count last_us monotonic_ns receipt_utc_ns",
            )
            self.f.flush()
            if kind is None:
                self.f.attrs["complete"] = True
        finally:
            self.f.close()


def read(path):
    """Yield blocks with event rows, source index and reconstructed clocks."""
    with h5py.File(path) as f:
        if f.attrs["schema"] != "EBC-offline-1" or not f.attrs["complete"]:
            raise ValueError("unknown or incomplete file")
        seg = {s: start - origin for s, origin, start in f["timing/segments"][:]}
        pp = f["timing/pps"][:]
        anchors = {s: pp[pp[:, 0] == s, 1:] for s in seg}
        host = {(s, i): (last, ns) for s, i, n, last, mono, ns in f["timing/system"][:]}
        receipt = None
        for s, offset, i, n, base in f["events/blocks"][:]:
            x, yp, dt = f["events/data"][offset : offset + n].astype("i8").T
            t = base + dt
            receipt = host.get((s, i))
            system = None if receipt is None else receipt[1] + (t - receipt[0]) * 1000
            yield {
                "segment": s,
                "source": i,
                "events": np.column_stack((t, x, yp & 32767, yp >> 15)),
                "session_us": t + seg[s],
                "gnss_ns": interpolate(t, anchors[s]),
                "host_ns": system,
            }
