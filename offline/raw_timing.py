"""Read native RAW sidecar clocks; no RAW decoding or implicit index alignment.

Callers must supply original (unshifted) camera timestamps and verified global
source indices. Host receipt interpolation is not a measurement of UTC accuracy.
"""

import bisect
import csv
import json
from pathlib import Path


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

    @staticmethod
    def _rows(path):
        with path.open(newline="") as handle:
            for row in csv.DictReader(handle):
                try:
                    yield {name: int(value) for name, value in row.items()}
                except (ValueError, TypeError) as error:
                    raise ValueError(f"invalid integer timing row in {path.name}") from error

    def event_time(self, segment, source_index, camera_us):
        """Map one verified event; unavailable absolute clocks are None.

        Source indices are acquisition-global, not automatically RAW-file-local.
        The SDK writer and sidecar start boundaries must be aligned externally.
        This version intentionally does not infer PPS UTC from generic GNSS rows.
        """
        if any(type(value) is not int for value in (segment, source_index, camera_us)):
            raise ValueError("segment, source index and camera time must be integers")
        origin, start, first, end = self.segments[segment]
        if not first <= source_index < end or camera_us < origin:
            raise ValueError("event is outside audited segment")
        result = dict(camera_us=camera_us, session_us=start + camera_us - origin,
                      host_utc_ns=None, host_uncertainty_ns=None,
                      gnss_utc_ns=None, gnss_uncertainty_ns=None,
                      timing_quality="UNAVAILABLE")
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
        source = proof["first_source_index"] + file_index
        for sid, (_, _, first, end) in self.segments.items():
            if first <= source < end:
                return self.event_time(sid, source, camera_us)
        raise ValueError("RAW file index is not covered by the audit")
