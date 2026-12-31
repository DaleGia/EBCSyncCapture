"""Reader for EBC-scientific-1 files. All time arithmetic is integer."""

from pathlib import Path
import json

import h5py
import numpy as np

if __package__:
    from .timing_limits import MAX_PPS_BRACKET_SECONDS, PPS_DRIFT_US_PER_NS
else:
    from timing_limits import MAX_PPS_BRACKET_SECONDS, PPS_DRIFT_US_PER_NS


def _attribute_text(value):
    return value.decode() if isinstance(value, bytes) else str(value)


class ScientificRecording:
    def __init__(self, path):
        self.path = Path(path)

    def _open(self):
        if self.path.name.endswith(".partial") or (
                not self.path.exists() and Path(str(self.path) + ".partial").exists()):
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

    def incomplete_writer_audit(self):
        """Read the best-effort failure ledger without opening partial event data."""
        path = self.path
        if not path.exists() and not path.name.endswith(".partial"):
            path = Path(f"{path}.partial")
        with h5py.File(path, "r") as handle:
            if _attribute_text(handle.attrs.get("schema", "")) != "EBC-scientific-1":
                raise ValueError("unknown scientific recording schema")
            if _attribute_text(handle.attrs.get("complete", "")) != "no":
                raise ValueError("recording is not marked incomplete")
            group = handle["performance"]
            if "writer_failure" not in group or "writer_abandoned" not in group:
                return None
            counts = group["writer_failure"][:]
            rows = group["writer_abandoned"][:]
            if counts.shape != (1, 3) or rows.ndim != 2 or rows.shape[1] != 6:
                raise ValueError("invalid writer failure audit")
            count, rejected, unlisted = map(int, counts[0])
            kinds = ("continuous_payload", "trigger_window", "timing_receipts")
            abandoned = []
            for kind, segment, first, last, begin, end in rows:
                if not 0 <= kind < len(kinds):
                    raise ValueError("invalid abandoned writer range kind")
                abandoned.append({"kind": kinds[int(kind)], "segment": int(segment),
                                  "first_source_index": int(first) if first >= 0 else None,
                                  "last_source_index_exclusive": int(last) if last >= 0 else None,
                                  "first_camera_us": int(begin) if begin >= 0 else None,
                                  "last_camera_us_inclusive": int(end) if end >= 0 else None})
            return {"reason": _attribute_text(group.attrs["writer_failure_reason"]),
                    "rejected_commands": count, "rejected_payload_events": rejected,
                    "unlisted_ranges": unlisted, "abandoned": abandoned,
                    "tail_coverage_known": _attribute_text(group.attrs["writer_tail_coverage"]) == "known"}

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
            if system_rows.ndim != 2 or system_rows.shape[1] != 6:
                raise ValueError("invalid system receipt table")
            system = {
                segment: system_rows[system_rows[:, 0] == segment]
                for segment in segment_offset
            }
            for segment, receipts in system.items():
                receipts = receipts[(receipts[:, 2] > 0) & (receipts[:, 3] >= 0) &
                                    (receipts[:, 4] >= 0) & (receipts[:, 5] >= 0)]
                system[segment] = receipts[np.argsort(receipts[:, 1], kind="stable")]
            for segment, anchors in pps.items():
                pps[segment] = self._valid_pps(anchors)
            data = handle["events/data"]
            geometry = _attribute_text(handle["camera"].attrs.get("geometry", ""))
            try:
                width, height = (int(value) for value in geometry.split("x", 1))
            except (TypeError, ValueError) as error:
                raise ValueError("invalid camera geometry") from error
            if width <= 0 or height <= 0 or height > 32768:
                raise ValueError("invalid camera geometry")
            expected_offset = 0
            last_source_end = 0
            last_camera = {}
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
                    if int(delta.max()) > np.iinfo("i8").max - base:
                        raise ValueError("packed camera timestamp overflows int64")
                    camera = base + delta
                    if (
                        np.any(x >= width)
                        or np.any((yp & 32767) >= height)
                        or np.any(camera < coverage_begin)
                        or np.any(camera > coverage_end)
                        or np.any(camera[1:] < camera[:-1])
                        or (segment in last_camera and camera[0] < last_camera[segment])
                        or source < last_source_end
                    ):
                        raise ValueError("invalid packed event")
                    events = np.column_stack((camera, x, yp & 32767, yp >> 15))
                    last_source_end = source + count
                    last_camera[segment] = camera[-1]
                else:
                    camera = np.empty(0, dtype="i8")
                    events = np.empty((0, 4), dtype="i8")
                expected_offset += count
                utc, uncertainty, valid, quality = self._pps_time(
                    camera, pps[segment], validated=True, with_quality=True)
                host = np.full(count, -1, dtype="i8")
                # A compact stored block can be a slice of the acquisition
                # block. Use its full callback receipt if it contains the slice.
                anchors = system[segment]
                if count and len(anchors):
                    at = int(np.searchsorted(anchors[:, 1], source, side="right")) - 1
                    if at >= 0:
                        _, receipt_source, receipt_count, receipt_last, _, receipt_utc = map(int, anchors[at])
                        if source + count <= receipt_source + receipt_count and camera[-1] <= receipt_last:
                            if (receipt_last - int(camera[0])) * 1000 <= receipt_utc:
                                host = receipt_utc - (receipt_last - camera) * 1000
                    if host[0] < 0:
                        # Narrow the legacy sparse-receipt search to the
                        # block's range and its nearest surrounding anchors.
                        endpoints = anchors[:, 3]
                        lo = max(0, int(np.searchsorted(endpoints, camera[0], side="left")) - 1)
                        hi = min(len(anchors), int(np.searchsorted(endpoints, camera[-1], side="right")) + 1)
                        host, _ = self._host_time(camera, anchors[lo:hi])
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
                    "utc_quality": quality,
                    "host_ns": host,
                    "host_valid": host >= 0,
                }
            if expected_offset != data.shape[0]:
                raise ValueError("unindexed event data")

    def host_clock_steps(self):
        """Return explicit system-clock steps aligned with source block indices."""
        with self._open() as handle:
            path = "timing/host_clock_steps"
            if path not in handle:
                return np.empty((0, 4), dtype="i8")
            rows = handle[path][:].astype("i8")
            if rows.ndim != 2 or rows.shape[1] != 4 or np.any(rows[:, :3] < 0):
                raise ValueError("invalid host clock steps")
            return rows

    def overload_audit(self):
        """Return policy boundary and skipped detection-bin tables, when present.

        See the group column attributes and docs/PERFORMANCE.md for definitions.
        A missing table is None, while a recorded empty table has zero rows.
        """
        with self._open() as handle:
            result = {}
            for name, columns in (("overload_changes", 7), ("detection_gaps", 6)):
                path = "performance/" + name
                rows = handle[path][:].astype("i8") if path in handle else None
                if rows is not None and (rows.ndim != 2 or rows.shape[1] != columns):
                    raise ValueError("invalid " + name + " table")
                if name == "detection_gaps" and rows is not None:
                    if np.any(rows < 0) or np.any(rows[:, 1] >= rows[:, 2]) or np.any(
                        rows[:, 3] >= rows[:, 4]
                    ) or np.any(rows[:, 5] == 0):
                        raise ValueError("invalid detection gap row")
                result[name] = rows
            return result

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

    def trigger_window_audit(self):
        """Return candidate links and missing coverage for each window row.

        An absent table is returned as None for older recordings. An empty
        table is a recorded empty result. Source indices of -1 mean unknown.
        """
        with self._open() as handle:
            result = {}
            window_count = len(handle["detections/windows"]) if "detections/windows" in handle else 0
            for name, columns in (("window_candidates", 2), ("missing_coverage", 5)):
                path = "detections/" + name
                if path not in handle:
                    result[name] = None
                    continue
                rows = handle[path][:].astype("i8")
                if (rows.ndim != 2 or rows.shape[1] != columns
                        or np.any(rows[:, 0] < 0) or np.any(rows[:, 0] >= window_count)):
                    raise ValueError(f"invalid {name} table")
                if name == "missing_coverage" and (
                    np.any(rows[:, 1] < 0) or np.any(rows[:, 2] <= rows[:, 1])
                    or np.any(~(((rows[:, 3] == -1) & (rows[:, 4] == -1))
                               | ((rows[:, 3] >= 0) & (rows[:, 4] > rows[:, 3]))))
                ):
                    raise ValueError("invalid missing coverage bounds")
                result[name] = rows
            return result

    def detection_profile_history(self):
        """Yield resolved profiles and their camera/source activation boundary."""
        with self._open() as handle:
            group = handle["processing/filter_configuration"]
            if "boundaries" not in group:
                return
            rows = group["boundaries"][:]
            if rows.ndim != 2 or rows.shape[1] != 4:
                raise ValueError("invalid detection profile boundary table")
            previous = -1
            for segment, camera, source, revision in rows:
                segment, camera, source, revision = map(int, (segment, camera, source, revision))
                if min(segment, camera, source) < 0 or revision <= previous:
                    raise ValueError("invalid detection profile revision")
                profile = json.loads(_attribute_text(group.attrs[f"revision_{revision}_json"]))
                if profile.get("configuration_revision") != revision:
                    raise ValueError("detection profile revision disagrees with boundary")
                yield dict(segment=segment, camera_us=camera, source_index=source,
                           revision=revision, profile=profile)
                previous = revision

    def meteor_tracks(self):
        """Return aligned integer track rows and floating-point fit rows."""
        with self._open() as handle:
            group = handle["detections"]
            if "meteor_tracks" not in group and "meteor_fits" not in group:
                return np.empty((0, 8), dtype="i8"), np.empty((0, 7), dtype="f8")
            tracks = group["meteor_tracks"][:].astype("i8")
            fits = group["meteor_fits"][:].astype("f8")
            if (tracks.shape != (len(fits), 8) or fits.shape != (len(tracks), 7)
                    or np.any(tracks < 0) or np.any(tracks[:, 3] < tracks[:, 2])
                    or np.any(~np.isfinite(fits))):
                raise ValueError("invalid meteor track or fit table")
            return tracks, fits

    def lunar_flashes(self):
        """Return aligned flash, fit and multi-scale trial rows, keyed by seed ID."""
        with self._open() as handle:
            group = handle["detections"]
            names = ("lunar_flashes", "lunar_fits", "lunar_trials")
            if not any(name in group for name in names):
                return (np.empty((0, 16), dtype="i8"), np.empty((0, 3), dtype="f8"),
                        np.empty((0, 3), dtype="i8"))
            flashes, fits, trials = (group[name][:] for name in names)
            if (flashes.shape != (len(fits), 16) or fits.shape != (len(flashes), 3)
                    or trials.ndim != 2 or trials.shape[1] != 3 or np.any(flashes < 0)
                    or np.any(trials < 0) or len(np.unique(flashes[:, 0])) != len(flashes)
                    or not np.all(np.isin(trials[:, 0], flashes[:, 0]))
                    or np.any(flashes[:, 3] < flashes[:, 2]) or np.any(flashes[:, 5] < flashes[:, 4])
                    or np.any(~np.isfinite(fits))):
                raise ValueError("invalid lunar flash audit table")
            return flashes, fits, trials

    def external_triggers(self):
        """Return original trigger edges in callback order, with segment hints.

        Columns are segment hint (-1 if unknown), camera µs, channel, polarity,
        monotonic receipt ns (-1 when unavailable). None indicates an older
        file without this table.
        The rows do not supply a pulse-to-UTC association.
        """
        with self._open() as handle:
            if "events/external_triggers" not in handle:
                return None
            rows = handle["events/external_triggers"][:].astype("i8")
            if (rows.ndim != 2 or rows.shape[1] != 5 or np.any(rows[:, 0] < -1)
                    or np.any(rows[:, 1:4] < 0) or np.any(rows[:, 2] > 32767)
                    or np.any(rows[:, 3] > 1) or np.any(rows[:, 4] < -1)):
                raise ValueError("invalid external trigger table")
            return rows

    @staticmethod
    def _host_time(camera, anchors, host_step_threshold_ns=1_000_000):
        """Interpolate host-system time only between trustworthy receipt pairs."""
        host = np.full(len(camera), -1, dtype="i8")
        valid = np.zeros(len(camera), dtype=bool)
        if len(camera) == 0 or len(anchors) == 0:
            return host, valid
        anchors = anchors[
            (anchors[:, 2] > 0)
            & (anchors[:, 3] >= 0)
            & (anchors[:, 4] >= 0)
            & (anchors[:, 5] >= 0)
        ]
        if len(anchors) == 0:
            return host, valid
        anchors = anchors[np.argsort(anchors[:, 3], kind="stable")]
        edge, monotonic, system = anchors[:, 3], anchors[:, 4], anchors[:, 5]

        # An event exactly at an observed callback endpoint needs no model.
        exact = np.searchsorted(edge, camera, side="left")
        for event_index, anchor_index in enumerate(exact):
            if anchor_index < len(edge) and camera[event_index] == edge[anchor_index]:
                host[event_index] = system[anchor_index]
                valid[event_index] = True

        if len(anchors) < 2:
            return host, valid
        left = np.searchsorted(edge, camera, side="right") - 1
        for event_index, anchor_index in enumerate(left):
            if valid[event_index] or anchor_index < 0 or anchor_index + 1 >= len(edge):
                continue
            delta_camera = int(edge[anchor_index + 1] - edge[anchor_index])
            delta_monotonic = int(monotonic[anchor_index + 1] - monotonic[anchor_index])
            delta_system = int(system[anchor_index + 1] - system[anchor_index])
            if (
                delta_camera <= 0
                or delta_monotonic <= 0
                or delta_system <= 0
                or abs(delta_system - delta_monotonic) > host_step_threshold_ns
            ):
                continue
            relative = int(camera[event_index] - edge[anchor_index])
            estimate = int(system[anchor_index]) + (
                relative * delta_system + delta_camera // 2
            ) // delta_camera
            if 0 <= estimate <= np.iinfo("i8").max:
                host[event_index] = estimate
                valid[event_index] = True
        return host, valid

    @staticmethod
    def _valid_pps(anchors):
        if anchors.ndim != 2 or anchors.shape[1] != 7:
            raise ValueError("invalid PPS anchor table")
        anchors = anchors[(anchors[:, 1] >= 0) & (anchors[:, 2] >= 0) &
                          (anchors[:, 3] >= 0) & (anchors[:, 6] > 0) & (anchors[:, 6] < 4)]
        anchors = anchors[np.argsort(anchors[:, 1], kind="stable")]
        if len(anchors) > 1 and (np.any(np.diff(anchors[:, 1]) <= 0)
                                 or np.any(np.diff(anchors[:, 2]) <= 0)):
            raise ValueError("ambiguous PPS anchors")
        return anchors

    @staticmethod
    def _pps_time(camera, anchors, *, validated=False, with_quality=False):
        utc = np.full(len(camera), -1, dtype="i8")
        uncertainty = np.full(len(camera), -1, dtype="i8")
        valid = np.zeros(len(camera), dtype=bool)
        # 0 is unavailable, 1–3 retain the recorded clock quality, and 5
        # denotes a retrospective interpolation between distinct anchors.
        quality = np.zeros(len(camera), dtype="i8")
        result = (utc, uncertainty, valid, quality) if with_quality else (utc, uncertainty, valid)
        if not validated:
            anchors = ScientificRecording._valid_pps(anchors)
        if len(camera) == 0 or len(anchors) == 0:
            return result
        edge, epoch, error = anchors[:, 1], anchors[:, 2], anchors[:, 3]
        index = np.searchsorted(edge, camera, side="right") - 1
        candidate = (index >= 0) & (index < len(edge) - 1)
        selected = np.flatnonzero(candidate)
        left = index[selected]
        delta_camera = edge[left + 1] - edge[left]
        utc_span = epoch[left + 1] - epoch[left]
        seconds = utc_span // 1_000_000_000
        good = (
            (delta_camera > 0)
            & (seconds > 0)
            & (seconds <= MAX_PPS_BRACKET_SECONDS)
            & (utc_span % 1_000_000_000 == 0)
            & (np.abs(delta_camera - seconds * 1_000_000) <= seconds * 1_000)
            & (camera[selected] <= edge[left + 1])
        )
        selected = selected[good]
        left = left[good]
        delta_camera = delta_camera[good]
        delta_utc = epoch[left + 1] - epoch[left]
        relative = camera[selected] - edge[left]
        quotient, remainder = np.divmod(delta_utc, delta_camera)
        largest_product = max(
            (int(value) * int(rem) + int(span) // 2
             for value, rem, span in zip(relative, remainder, delta_camera)),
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
        estimate_error = np.maximum(error[left], error[left + 1])
        age = np.minimum(relative, delta_camera - relative)
        drift = np.where(delta_utc > 1_000_000_000,
                         (age + PPS_DRIFT_US_PER_NS - 1) // PPS_DRIFT_US_PER_NS, 0)
        representable = estimate_error <= np.iinfo("i8").max - drift
        uncertainty[selected[representable]] = estimate_error[representable] + drift[representable]
        utc[selected[~representable]] = -1
        valid[selected[representable]] = True
        quality[selected[representable]] = 5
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
        quality[exact_events] = anchors[exact_anchors, 6]
        return result


def read(path):
    return ScientificRecording(path).blocks()
