"""Check compiled HAL handling of an EVT3 timer wrap using a local RAW header."""
import argparse
from pathlib import Path
import struct
import tempfile

import numpy as np

from scientific import ScientificRecording
from validate_recording_modes import bounded_run

WRAP_US = 1 << 24


def run(bench, header_source):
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
    words = []
    for timestamp, x, y, polarity in expected:
        words.extend((0x8000 | ((timestamp >> 12) & 4095), 0x6000 | (timestamp & 4095),
                      y, 0x2000 | (polarity << 11) | x))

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


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("benchmark", type=Path)
    parser.add_argument("header_source", type=Path)
    args = parser.parse_args()
    run(args.benchmark.resolve(), args.header_source.resolve())
