"""Verify profile persistence and rejection against one unshifted Metavision RAW."""

import argparse
from copy import deepcopy
import json
from pathlib import Path
import subprocess
import tempfile

import h5py
import numpy as np

from scientific import ScientificRecording


def compare(left, right):
    tables = ("events/data", "events/blocks", "detections/candidates",
              "detections/windows", "detections/window_candidates")
    with h5py.File(left) as a, h5py.File(right) as b:
        for table in tables:
            np.testing.assert_array_equal(a[table][:], b[table][:], err_msg=table)
    assert list(ScientificRecording(left).detection_profile_history()) == list(
        ScientificRecording(right).detection_profile_history())


def validate(executable, raw, base, change_us):
    with tempfile.TemporaryDirectory(prefix="ebc-profile-raw-") as temporary:
        root = Path(temporary)
        baseline = json.loads(base.read_text())
        baseline = baseline.get("profile", baseline)
        # Exercise a permissive policy so a covered camera still produces
        # candidates. These settings are for transport tests only.
        baseline.update(id="replay-test", name="Replay test", builtin=False)
        baseline["detection"].update(spatial_radius_px=3, temporal_radius_us=3000,
                                     minimum_neighbours=1, minimum_unique_pixels=2,
                                     minimum_cluster_events=2, polarity="both")
        baseline["recording"].update(pre_trigger_us=0, post_trigger_us=0)
        initial = root / "initial.json"
        initial.write_text(json.dumps(baseline))
        saved = root / "saved.json"

        def replay(profile, filename, *arguments):
            output = root / filename
            result = subprocess.run([executable, raw, profile, output, *map(str, arguments)],
                                    text=True, capture_output=True, timeout=40)
            if result.returncode:
                raise RuntimeError(result.stderr or result.stdout)
            return output, result.stderr

        original, _ = replay(initial, "original.h5", "--save-copy", saved)
        reloaded, _ = replay(saved, "reloaded.h5")
        compare(original, reloaded)
        with h5py.File(original) as result:
            candidate_count = len(result["detections/candidates"])
            event_count = len(result["events/data"])
        assert candidate_count and event_count, "RAW fixture needs detectable events"

        override = deepcopy(baseline)
        override["name"] = "Replay override"
        override["detection"].update(temporal_radius_us=4000, polarity="off")
        override["recording"]["post_trigger_us"] = 15_000
        changed = root / "override.json"
        changed.write_text(json.dumps(override))
        recording, _ = replay(saved, "changed.h5", "--change", change_us, changed)
        history = list(ScientificRecording(recording).detection_profile_history())
        assert [row["revision"] for row in history] == [1, 2], history
        assert history[1]["source_index"] > history[0]["source_index"]
        assert history[1]["camera_us"] > history[0]["camera_us"]
        assert history[1]["camera_us"] % baseline["detection"]["bin_us"] == 0
        override["configuration_revision"] = 2
        assert history[1]["profile"] == override, history[1]
        with h5py.File(recording) as result:
            assert set(result["detections/candidates"][:][:, 7]) == {1, 2}, "both revisions must emit candidates"

        invalid = root / "invalid.json"
        for name, error, text in (
            ("malformed", "invalid detection profile JSON", "{"),
            ("version", "version", json.dumps(dict(override, version=999))),
            ("history", "pre_trigger_us", json.dumps(dict(override, recording={
                "pre_trigger_us": 2_000_001, "post_trigger_us": 0}))),
        ):
            invalid.write_text(text)
            rejected, stderr = replay(saved, name + ".h5", "--change", change_us, invalid)
            assert "Profile change rejected" in stderr and error in stderr, stderr
            compare(original, rejected)
        return candidate_count, event_count, history[1]["camera_us"], history[1]["source_index"]


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("replay_executable", type=Path)
    parser.add_argument("raw", type=Path)
    parser.add_argument("base_profile", type=Path)
    parser.add_argument("change_us", type=int, help="time inside the unshifted RAW stream")
    args = parser.parse_args()
    candidates, events, camera, source = validate(args.replay_executable, args.raw,
                                                  args.base_profile, args.change_us)
    print(f"PASS: {candidates} candidates and {events} event rows replayed identically; "
          f"override at camera_us={camera}, source_index={source}; three invalid edits rejected")
