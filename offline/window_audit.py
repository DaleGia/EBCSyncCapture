"""Read a window journal with conservative handling of an interrupted tail."""
import json

import numpy as np


def load_window_audit(path):
    windows, gaps = [], []
    finished = False
    with open(path, "rb") as stream:
        if json.loads(stream.readline()) != {"record": "header", "schema": "EBC-window-audit-1"}:
            raise ValueError("invalid window audit header")
        for line in stream:
            # A killed process can leave an unfinished last record.
            if not line.endswith(b"\n"):
                break
            row = json.loads(line)
            if finished:
                raise ValueError("window audit contains records after its footer")
            kind = row["record"]
            if kind == "window":
                if not 0 <= row["begin_camera_us"] <= row["available_end_camera_us"] <= row["end_camera_us"]:
                    raise ValueError("invalid window interval")
                windows.append(row)
            elif kind == "detection_gap":
                gaps.append(row)
            elif kind == "end":
                finished = True
                coverage_known = row["coverage_known"]
            else:
                raise ValueError(f"unknown window audit record {kind}")
    return {"windows": windows, "detection_gaps": gaps, "closed": finished,
            "tail_known": finished and coverage_known and not gaps}


def replay_window_mask(camera_times, journal, segment, *, available_only=False):
    """Select the union of journaled windows in an independent source segment.

    Requested coverage can include data missing from the scientific writer.
    Bounds describe only the supplied source events. An absent RAW interval
    cannot be reconstructed with this function.
    """
    selected = np.zeros(len(camera_times), dtype=bool)
    for row in journal["windows"]:
        if row["segment"] != segment:
            continue
        end = row["available_end_camera_us"] if available_only else row["end_camera_us"]
        first, stop = np.searchsorted(camera_times, [row["begin_camera_us"], end])
        selected[first:stop] = True
    return selected


def unknown_window_spans(journal, segment, verified_camera_intervals):
    """Return requested time outside caller-supplied verified RAW coverage.

    Intervals are half-open. Supply only spans independently known continuous.
    Event timestamps alone cannot establish continuous sensor coverage.
    """
    known = sorted(verified_camera_intervals)
    missing = []
    for row in journal["windows"]:
        if row["segment"] != segment:
            continue
        cursor, stop = row["begin_camera_us"], row["end_camera_us"]
        for begin, end in known:
            if end <= cursor:
                continue
            if begin >= stop:
                break
            if cursor < begin:
                missing.append((cursor, begin))
            cursor = max(cursor, end)
        if cursor < stop:
            missing.append((cursor, stop))
    union = []
    for begin, end in sorted(missing):
        if union and begin <= union[-1][1]:
            union[-1] = (union[-1][0], max(end, union[-1][1]))
        else:
            union.append((begin, end))
    return union
