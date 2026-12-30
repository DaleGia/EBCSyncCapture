"""Read native RAW sidecar clocks; no RAW decoding or implicit index alignment.

Callers must supply original (unshifted) camera timestamps and verified global
source indices. Host receipt interpolation is not a measurement of UTC accuracy.
"""

import bisect
import csv
import json
import mmap
import struct
from pathlib import Path

if __package__:
    from .timing_limits import MAX_PPS_BRACKET_SECONDS, PPS_DRIFT_US_PER_NS
else:
    from timing_limits import MAX_PPS_BRACKET_SECONDS, PPS_DRIFT_US_PER_NS


_RECEIPT_MAGIC = b"EBC-RAW-RECEIPTS-1\n"
_RECEIPT = struct.Struct("<QQQqqqQ")


class RawTimingAudit:
    def __init__(self, directory):
        directory = Path(directory)
        self.manifest = json.loads((directory / "observation.json").read_text())
        proof = directory / "raw_verification.json"
        self.raw_verification = json.loads(proof.read_text()) if proof.exists() else None
        if (directory.name.endswith(".partial")
                or self.manifest.get("schema") != "EBC-observation-session-1"
                or self.manifest.get("state") != "complete"):
            raise ValueError("observation is incomplete or has unknown schema")
        self.segments = {}
        previous_end = None
        for row in self._rows(directory / "timing_segments.csv"):
            sid, origin, start, first, end = (
                row[name] for name in ("segment", "origin_camera_us", "session_start_us",
                                      "start_source_index", "end_source_index"))
            if (min(sid, origin, start, first) < 0 or end <= first
                    or sid in self.segments
                    or (previous_end is not None and first != previous_end)):
                raise ValueError("invalid timing segment bounds")
            self.segments[sid] = (origin, start, first, end)
            previous_end = end
        self.anchors = {sid: [] for sid in self.segments}
        for row in self._rows(directory / "system_clock.csv"):
            sid = row["segment"]
            if sid not in self.segments:
                raise ValueError("anchor references unknown segment")
            origin, _, first, end = self.segments[sid]
            index, camera, mono, utc, step = (row[name] for name in (
                "source_index", "camera_us", "receipt_monotonic_ns",
                "receipt_utc_ns", "host_step_detected"))
            anchors = self.anchors[sid]
            if (not first <= index < end or camera < origin or min(mono, utc) < 0
                    or step not in (0, 1)
                    or (anchors and (index <= anchors[-1][0]
                                     or camera < anchors[-1][1]
                                     or mono < anchors[-1][2]))):
                raise ValueError("invalid system clock anchor")
            anchors.append((index, camera, mono, utc, step))
        self.indices = {sid: [row[0] for row in rows]
                        for sid, rows in self.anchors.items()}

        self.pps = {sid: [] for sid in self.segments}
        pps_path = directory / "pps.csv"
        if pps_path.exists():
            with pps_path.open(newline="") as handle:
                for row in csv.DictReader(handle):
                    if row.get("association_status") != "matched" or row.get("quality") not in (
                        "ACQUIRING", "LOCKED", "HOLDOVER"
                    ):
                        continue
                    try:
                        sid, camera, utc, uncertainty = (int(row[name]) for name in (
                            "segment", "camera_us", "utc_ns", "uncertainty_ns"))
                    except (KeyError, ValueError, TypeError) as error:
                        raise ValueError("invalid matched PPS anchor in RAW audit") from error
                    if min(sid, camera, utc, uncertainty) < 0:
                        raise ValueError("invalid matched PPS anchor in RAW audit")
                    if sid in self.pps:
                        self.pps[sid].append((camera, utc, uncertainty, row["quality"]))
        for anchors in self.pps.values():
            anchors.sort(key=lambda anchor: anchor[0])
            for (c0, u0, *_), (c1, u1, *_) in zip(anchors, anchors[1:]):
                if c0 >= c1 or u0 >= u1:
                    raise ValueError("ambiguous PPS anchors in RAW audit")
        self.pps_times = {sid: [row[0] for row in rows] for sid, rows in self.pps.items()}

        self._receipts = None
        self._cached_receipt = None
        receipt_path = directory / "block_receipts.bin"
        if receipt_path.exists():
            with receipt_path.open("rb") as stream:
                if stream.read(len(_RECEIPT_MAGIC)) != _RECEIPT_MAGIC:
                    raise ValueError("invalid RAW receipt header")
                self._receipts = mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_READ)
            extent = len(self._receipts) - len(_RECEIPT_MAGIC)
            exact, remainder = divmod(extent, _RECEIPT.size)
            if remainder or (self.segments and not exact):
                raise ValueError("truncated RAW receipt table")
            self._receipt_count = exact

    def _block_receipt(self, source):
        if self._receipts is None:
            return None
        cached = self._cached_receipt
        if cached and cached[1] <= source < cached[1] + cached[2]:
            return cached
        lo, hi = 0, self._receipt_count
        while lo < hi:
            middle = (lo + hi) // 2
            row = _RECEIPT.unpack_from(self._receipts, len(_RECEIPT_MAGIC) + middle * _RECEIPT.size)
            segment, first, count, camera_us, monotonic_ns, utc_ns, host_step = row
            if not count or min(camera_us, monotonic_ns) < 0 or utc_ns < -1 or host_step not in (0, 1):
                raise ValueError("invalid RAW block receipt")
            if source < first:
                hi = middle
            elif source >= first + count:
                lo = middle + 1
            else:
                self._cached_receipt = row
                return row
        raise ValueError("RAW event index lacks its block receipt")

    @staticmethod
    def _rows(path):
        with path.open(newline="") as handle:
            for row in csv.DictReader(handle):
                try:
                    yield {name: int(value) for name, value in row.items()}
                except (ValueError, TypeError) as error:
                    raise ValueError(f"invalid integer timing row in {path.name}") from error

    def _gnss_time(self, segment, camera_us):
        anchors = self.pps[segment]
        at = bisect.bisect_left(self.pps_times[segment], camera_us)
        if at < len(anchors) and anchors[at][0] == camera_us:
            _, utc, uncertainty, quality = anchors[at]
            return utc, uncertainty, quality
        if 0 < at < len(anchors):
            c0, u0, err0, _ = anchors[at - 1]
            c1, u1, err1, _ = anchors[at]
            seconds, fraction = divmod(u1 - u0, 1_000_000_000)
            if (0 < seconds <= MAX_PPS_BRACKET_SECONDS and not fraction
                    and abs(c1 - c0 - seconds * 1_000_000) <= seconds * 1000):
                span = c1 - c0
                age = min(camera_us - c0, c1 - camera_us)
                drift_ns = (age + PPS_DRIFT_US_PER_NS - 1) // PPS_DRIFT_US_PER_NS if seconds > 1 else 0
                uncertainty = max(err0, err1) + drift_ns
                if uncertainty >= 1 << 63:
                    return None, None, "UNAVAILABLE"
                return (u0 + ((camera_us - c0) * (u1 - u0) + span // 2) // span,
                        uncertainty, "RETROSPECTIVE")
        return None, None, "UNAVAILABLE"

    def event_time(self, segment, source_index, camera_us):
        """Map one verified event; unavailable absolute clocks are None.

        Source indices are acquisition-global, not automatically RAW-file-local.
        The SDK writer and sidecar start boundaries must be aligned externally.
        PPS times use only explicit matched anchors.
        """
        if any(type(value) is not int for value in (segment, source_index, camera_us)):
            raise ValueError("segment, source index and camera time must be integers")
        origin, start, first, end = self.segments[segment]
        if not first <= source_index < end or camera_us < origin:
            raise ValueError("event is outside audited segment")
        utc, uncertainty, quality = self._gnss_time(segment, camera_us)
        result = dict(camera_us=camera_us, session_us=start + camera_us - origin,
                      host_utc_ns=None, host_uncertainty_ns=None,
                      gnss_utc_ns=utc, gnss_uncertainty_ns=uncertainty, gnss_quality=quality,
                      timing_quality="UNAVAILABLE")
        receipt = self._block_receipt(source_index)
        if receipt is not None:
            sid, _, _, last_us, monotonic_ns, utc_ns, host_step = receipt
            if sid != segment or last_us < camera_us:
                raise ValueError("camera timestamp disagrees with its RAW block receipt")
            result.update(receipt_monotonic_ns=monotonic_ns, host_step_before_block=bool(host_step))
            if utc_ns >= 0:
                estimate = utc_ns - 1000 * (last_us - camera_us)
                if estimate >= 0:
                    result.update(host_utc_ns=estimate, timing_quality="HOST_RECEIPT")
            return result
        rows = self.anchors[segment]
        at = bisect.bisect_left(self.indices[segment], source_index)
        if at < len(rows) and rows[at][0] == source_index:
            if rows[at][1] != camera_us:
                raise ValueError("camera timestamp disagrees with audited source index")
            result.update(host_utc_ns=rows[at][3], timing_quality="HOST_RECEIPT")
        elif 0 < at < len(rows):
            left, right = rows[at - 1], rows[at]
            if not left[1] <= camera_us <= right[1]:
                raise ValueError("camera timestamp disagrees with bracketing anchors")
            dc, dm, du = right[1] - left[1], right[2] - left[2], right[3] - left[3]
            if dc > 0 and dm > 0 and du >= 0 and not right[4] and abs(du - dm) <= 1_000_000:
                result.update(host_utc_ns=left[3] + ((camera_us - left[1]) * du + dc // 2) // dc,
                              timing_quality="HOST_INTERPOLATED")
        return result

    def raw_event_time(self, file_index, camera_us):
        """Use the replay-verified file-to-acquisition index mapping.

        Pass the preserve-time decoder's file timestamp. The certificate
        supplies any whole EVT3 epoch missing at the start of the RAW file.

        This certificate describes publication-time verification. Re-run
        ebc_validate_raw if the RAW file might have changed since publication.
        """
        proof = self.raw_verification
        if (not proof or proof.get("schema") != "EBC-raw-verification-1"
                or proof.get("verified") is not True
                or proof.get("timestamp_shift") != "preserve"):
            raise ValueError("RAW file alignment has not been verified")
        if type(file_index) is not int or not 0 <= file_index < proof["events"]:
            raise ValueError("RAW file index out of bounds")
        offset = proof.get("file_to_camera_offset_us", 0)
        if type(offset) is not int or offset < 0 or offset % (1 << 24):
            raise ValueError("invalid RAW file-to-camera epoch")
        if type(camera_us) is not int or camera_us < 0 or camera_us + offset >= 1 << 63:
            raise ValueError("invalid RAW file timestamp")
        source = proof["first_source_index"] + file_index
        for sid, (_, _, first, end) in self.segments.items():
            if first <= source < end:
                return self.event_time(sid, source, camera_us + offset)
        raise ValueError("RAW file index is not covered by the audit")
