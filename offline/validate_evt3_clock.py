"""Check compiled HAL handling of an EVT3 timer wrap using a local RAW header."""
import argparse
from pathlib import Path
import struct
import tempfile

import numpy as np

from scientific import ScientificRecording
from validate_recording_modes import bounded_run

WRAP_US = 1 << 24


def run(bench, header_source, profile_replay=None, profile=None):
    with header_source.open("rb") as source:
        header = bytearray()
        while len(header) < 16_384:
            line = source.readline(4096)
            if not line.startswith(b"%"):
                raise ValueError("invalid RAW header")
            if not line.startswith((b"% serial_number ", b"% date ")):
                header.extend(line)
            if line == b"% end\n":
                break
        else:
            raise ValueError("RAW header terminator missing")
    if b"EVT3" not in header:
        raise ValueError("the fixture needs a local EVT3 RAW header")

    expected = [(WRAP_US - 5000, 20, 30, 0), (WRAP_US - 1, 21, 30, 1),
                (WRAP_US, 22, 30, 1), (WRAP_US, 22, 30, 1),
                (WRAP_US + 8, 23, 31, 0), (WRAP_US + 5000, 24, 31, 1)]
    encoded = []
    for timestamp, x, y, polarity in expected:
        encoded.append((timestamp, (y, 0x2000 | (polarity << 11) | x)))
    trigger_reference = [(WRAP_US - 1, 0, 1), (WRAP_US, 0, 0),
                         (WRAP_US, 0, 0), (WRAP_US + 8, 1, 1)]
    if profile_replay:
        encoded.extend((time, (0xA000 | (channel << 8) | polarity,))
                       for time, channel, polarity in trigger_reference)
    words = []
    for timestamp, payload in sorted(encoded, key=lambda row: row[0]):
        words.extend((0x8000 | ((timestamp >> 12) & 4095), 0x6000 | (timestamp & 4095), *payload))

    with tempfile.TemporaryDirectory(prefix="ebc-evt3-wrap-") as temporary:
        raw = Path(temporary) / "wrap.raw"
        path = Path(temporary) / "wrap.h5"
        raw.write_bytes(header + struct.pack(f"<{len(words)}H", *words))
        bounded_run([bench, "write", raw, path, "none"])
        blocks = list(ScientificRecording(path).blocks())
        assert {block["segment"] for block in blocks} == {0}
        np.testing.assert_array_equal(np.concatenate([block["events"] for block in blocks]), expected)
        np.testing.assert_array_equal(np.concatenate([block["session_us"] for block in blocks]),
                                      np.asarray(expected)[:, 0] - expected[0][0])
        assert not any(np.any(block["utc_valid"]) for block in blocks)
        print(f"EVT3 wrap at {WRAP_US} us preserved all six events in one timing segment")
        if profile_replay:
            triggers = Path(temporary) / "triggers.h5"
            bounded_run([profile_replay, raw, profile, triggers])
            rows = ScientificRecording(triggers).external_triggers()
            np.testing.assert_array_equal(rows[:, 1:4], trigger_reference)
            print("Four EVT3 trigger tuples preserved through wrap, including a duplicate")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("benchmark", type=Path)
    parser.add_argument("header_source", type=Path)
    parser.add_argument("--profile-replay", type=Path)
    parser.add_argument("--profile", type=Path)
    args = parser.parse_args()
    if bool(args.profile_replay) != bool(args.profile):
        parser.error("--profile-replay and --profile are required together")
    run(args.benchmark.resolve(), args.header_source.resolve(), args.profile_replay, args.profile)
