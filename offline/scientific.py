"""Reader for EBC-scientific-1 files. All time arithmetic is integer."""

from pathlib import Path

import h5py
import numpy as np


def _attribute_text(value):
    return value.decode() if isinstance(value, bytes) else str(value)


class ScientificRecording:
    def __init__(self, path):
        self.path = Path(path)

    def _open(self):
        if not self.path.exists() and Path(str(self.path) + ".partial").exists():
            raise ValueError("recording is incomplete")
        handle = h5py.File(self.path, "r")
        try:
            if _attribute_text(handle.attrs.get("schema", "")) != "EBC-scientific-1":
                raise ValueError("unknown scientific recording schema")
            if _attribute_text(handle.attrs.get("complete", "no")) != "yes":
                raise ValueError("recording is incomplete")
            required = {"events", "timing", "camera", "processing", "detections", "observation"}
            if not required.issubset(handle):
                raise ValueError("recording hierarchy is incomplete")
            datasets = {
                "events/data",
                "events/blocks",
                "timing/segments",
                "timing/pps",
                "timing/system",
                "timing/gnss",
                "camera/bias_history",
                "camera/configuration/history",
                "processing/statistics",
                "processing/filter_configuration/history",
                "detections/candidates",
                "detections/event_ranges",
            }
            if any(name not in handle for name in datasets):
                raise ValueError("recording datasets are incomplete")
            return handle
        except Exception:
            handle.close()
            raise

    def blocks(self):
        """Yield exact events and reconstructed clocks for each stored block."""
        with self._open() as handle:
            segment_rows = handle["timing/segments"][:].astype("i8")
            if segment_rows.ndim != 2 or segment_rows.shape[1] != 5:
                raise ValueError("invalid timing segment table")
            segment_bounds = {}
            for segment, origin, session_start, first_source, last_source in segment_rows:
                key = int(segment)
                if (
                    key in segment_bounds
                    or min(key, int(origin), int(session_start), int(first_source)) < 0
                    or last_source < first_source
                ):
                    raise ValueError("invalid timing segment row")
                segment_bounds[key] = (int(first_source), int(last_source))
            segment_offset = {
                int(segment): int(session_start - origin)
                for segment, origin, session_start, _, _ in segment_rows
            }
            pps_rows = handle["timing/pps"][:].astype("i8")
            pps = {
                segment: pps_rows[pps_rows[:, 0] == segment]
                for segment in segment_offset
            }
            system_rows = handle["timing/system"][:].astype("i8")
            system = {}
            for segment, source, count, last, _, receipt_utc in system_rows:
                system.setdefault(int(segment), []).append(
                    (int(source), int(count), int(last), int(receipt_utc))
                )
            for rows in system.values():
                rows.sort(key=lambda row: (row[1], row[0]))
            data = handle["events/data"]
            geometry = _attribute_text(handle["camera"].attrs.get("geometry", ""))
            try:
                width, height = (int(value) for value in geometry.split("x", 1))
            except (TypeError, ValueError) as error:
                raise ValueError("invalid camera geometry") from error
            if width <= 0 or height <= 0 or height > 32768:
                raise ValueError("invalid camera geometry")
            expected_offset = 0
            for row in handle["events/blocks"][:].astype("i8"):
                segment, offset, source, count, base, coverage_begin, coverage_end = map(int, row)
                if (
                    segment not in segment_offset
                    or offset != expected_offset
                    or min(offset, source, count, base, coverage_begin) < 0
                    or coverage_end < coverage_begin
                    or not (
                        segment_bounds[segment][0]
                        <= source
                        <= segment_bounds[segment][1]
                    )
                    or source + count > segment_bounds[segment][1]
                ):
                    raise ValueError("invalid event block index")
                packed = data[offset : offset + count].astype("i8")
                if packed.shape != (count, 3):
                    raise ValueError("truncated event data")
                if count:
                    x, yp, delta = packed.T
                    camera = base + delta
                    if (
                        np.any(x >= width)
                        or np.any((yp & 32767) >= height)
                        or np.any(camera < coverage_begin)
                        or np.any(camera > coverage_end)
                        or np.any(camera[1:] < camera[:-1])
                    ):
                        raise ValueError("invalid packed event")
                    events = np.column_stack((camera, x, yp & 32767, yp >> 15))
                else:
                    camera = np.empty(0, dtype="i8")
                    events = np.empty((0, 4), dtype="i8")
                expected_offset += count
                utc, uncertainty, valid = self._pps_time(camera, pps.get(segment, np.empty((0, 7), dtype="i8")))
                host = np.full(count, -1, dtype="i8")
                # A receipt describes one acquisition callback. The compact
                # event representation may split that callback at a uint16 dt
                # boundary, so apply the receipt to any fully contained block.
                for receipt_source, receipt_count, receipt_last, receipt_utc in system.get(
                    segment, ()
                ):
                    if (
                        receipt_utc >= 0
                        and source >= receipt_source
                        and source + count <= receipt_source + receipt_count
                    ):
                        host = receipt_utc + (camera - receipt_last) * 1000
                        break
                yield {
                    "segment": segment,
                    "source_index": source,
                    "coverage_begin_us": coverage_begin,
                    "coverage_end_us": coverage_end,
                    "events": events,
                    "session_us": camera + segment_offset[segment],
                    "utc_ns": utc,
                    "utc_uncertainty_ns": uncertainty,
                    "utc_valid": valid,
                    "host_ns": host,
                    "host_valid": host >= 0,
                }
            if expected_offset != data.shape[0]:
                raise ValueError("unindexed event data")

    def trigger_windows(self):
        """Return audited trigger-window rows; older version-1 files may omit them."""
        with self._open() as handle:
            if "detections/windows" not in handle:
                return np.empty((0, 9), dtype="i8")
            rows = handle["detections/windows"][:].astype("i8")
            if rows.ndim != 2 or rows.shape[1] != 9:
                raise ValueError("invalid trigger window table")
            for row in rows:
                (segment, begin, requested_end, available_end, first_source,
                 last_source, flags, termination, candidate_count) = map(int, row)
                if (
                    min(segment, begin, flags, termination) < 0
                    or requested_end <= begin
                    or not begin <= available_end <= requested_end
                    or candidate_count <= 0
                    or first_source < -1
                    or last_source < -1
                    or ((first_source < 0) != (last_source < 0))
                    or (first_source >= 0 and last_source < first_source)
                ):
                    raise ValueError("invalid trigger window row")
            return rows

    @staticmethod
    def _pps_time(camera, anchors):
        utc = np.full(len(camera), -1, dtype="i8")
        uncertainty = np.full(len(camera), -1, dtype="i8")
        valid = np.zeros(len(camera), dtype=bool)
        if len(camera) == 0 or len(anchors) < 2:
            return utc, uncertainty, valid
        anchors = anchors[
            (anchors[:, 1] >= 0)
            & (anchors[:, 2] >= 0)
            & (anchors[:, 3] >= 0)
            & (anchors[:, 6] > 0)
        ]
        if len(anchors) < 2:
            return utc, uncertainty, valid
        anchors = anchors[np.argsort(anchors[:, 1], kind="stable")]
        edge, epoch, error = anchors[:, 1], anchors[:, 2], anchors[:, 3]
        index = np.searchsorted(edge, camera, side="right") - 1
        candidate = (index >= 0) & (index < len(edge) - 1)
        selected = np.flatnonzero(candidate)
        left = index[selected]
        delta_camera = edge[left + 1] - edge[left]
        good = (
            (delta_camera > 0)
            & (epoch[left] >= 0)
            & (epoch[left + 1] > epoch[left])
            & (camera[selected] <= edge[left + 1])
        )
        selected = selected[good]
        left = left[good]
        delta_camera = delta_camera[good]
        delta_utc = epoch[left + 1] - epoch[left]
        relative = camera[selected] - edge[left]
        quotient, remainder = np.divmod(delta_utc, delta_camera)
        largest_product = max(
            (int(value) * int(rem) for value, rem in zip(relative, remainder)),
            default=0,
        )
        if largest_product <= np.iinfo("i8").max:
            fraction = (relative * remainder + delta_camera // 2) // delta_camera
            utc[selected] = epoch[left] + relative * quotient + fraction
        else:
            # Pathological long anchor gaps can overflow the vectorised
            # intermediate even when the interpolated UTC itself fits int64.
            utc[selected] = np.asarray(
                [
                    int(start)
                    + (
                        int(position) * int(span) + int(camera_span) // 2
                    )
                    // int(camera_span)
                    for start, position, span, camera_span in zip(
                        epoch[left], relative, delta_utc, delta_camera
                    )
                ],
                dtype="i8",
            )
        uncertainty[selected] = np.maximum(error[left], error[left + 1])
        valid[selected] = True
        # An event on the final anchor has no following interval but its stored
        # epoch and uncertainty are still directly valid.
        exact_index = np.searchsorted(edge, camera, side="left")
        possible = exact_index < len(edge)
        exact_events = np.flatnonzero(possible)
        exact_anchors = exact_index[exact_events]
        is_exact = edge[exact_anchors] == camera[exact_events]
        exact_events = exact_events[is_exact]
        exact_anchors = exact_anchors[is_exact]
        utc[exact_events] = epoch[exact_anchors]
        uncertainty[exact_events] = error[exact_anchors]
        valid[exact_events] = True
        return utc, uncertainty, valid


def read(path):
    return ScientificRecording(path).blocks()
