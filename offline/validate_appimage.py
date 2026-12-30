"""Check the packaged desktop using its default XCB platform in an X session."""

import argparse
import os
from pathlib import Path
import re
import tempfile

import h5py
import numpy as np

from validate_hdf5_rearm import use_private_settings, write_replay_fixture
from validate_recording_modes import bounded_run, events


def run(image):
    if not os.environ.get("DISPLAY"):
        raise RuntimeError("Run this check in an X session, such as xvfb-run")
    for name in ("QT_QPA_PLATFORM", "QT_PLUGIN_PATH", "LD_LIBRARY_PATH", "MV_HAL_PLUGIN_PATH"):
        os.environ.pop(name, None)
    os.environ["APPIMAGE_EXTRACT_AND_RUN"] = "1"
    # Qt's loader trace makes the platform choice directly checkable.
    os.environ["QT_DEBUG_PLUGINS"] = "1"
    with tempfile.TemporaryDirectory(prefix="ebc-appimage-") as directory:
        root = Path(directory)
        use_private_settings(root)
        source = root / "fixture.raw"
        expected = write_replay_fixture(source)
        recording = root / "capture.h5"
        pid_log = root / "pid.jsonl"
        status = bounded_run([image, "--validation-replay", source, "--validation-ui-delay-ms", "200",
                              "--auto-exit-ms", "6000", "--continuous-hdf5", recording, "--pid-log", pid_log],
                             include_stderr=True)
        assert re.search(r'libqxcb\.so"? loaded library|loaded library .*libqxcb\.so', status), status
        frames = int(re.search(r"Qt replay presented (\d+) preview frames", status)[1])
        assert frames > 0
        indices, decoded = events(recording)
        np.testing.assert_array_equal(indices, np.arange(len(expected)))
        np.testing.assert_array_equal(decoded, expected)
        with h5py.File(recording) as handle:
            assert handle.attrs["complete"] == b"yes"
        print(f"XCB painted {frames} preview frames and finalized {len(expected):,} exact events")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("appimage", type=Path)
    run(parser.parse_args().appimage.resolve(strict=True))
