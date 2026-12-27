# RAW replay and deterministic fault scenarios

The replay path feeds the same immutable `EventBlock` type and bounded queues as
live acquisition. It cannot issue hardware bias writes. The core has no OpenEB
dependency, so callback framing, resets, logical bins and overload behaviour are
covered in CI even when a camera SDK is unavailable.

## Timestamp policy

`ebc_raw_replay` defaults to `--time-shift preserve`. This passes
`FileConfigHints.time_shift(false)` to OpenEB and retains decoded camera-local
timestamps. `--time-shift zero` requests OpenEB's per-file decoder shift and is
provided only for explicit comparison with older workflows. A shifted replay is
not a substitute for the original camera-local timestamp.

Any backwards decoded timestamp starts a new timing segment. Source event
indices remain observation-wide and increasing. Logical detection bins are
anchored to the first timestamp in each segment and are independent of SDK
callback boundaries. External-trigger events are retained with their assigned
segment; a trigger that arrives before a segment can be associated is counted
as unassociated rather than silently paired.

## RAW commands

After installing OpenEB/Metavision and building the camera tools:

```sh
./build/ebc_raw_replay /private/path/observation.raw \
  --time-shift preserve --pace fast --max-read-bytes 4194304
```

The tool reports decoded, queue-accepted, queue-rejected and consumed event
counts, segments, external triggers, queue high-water mark and an event hash. It
returns failure on a decoder runtime error, any queue rejection, or a consumed
count mismatch. It does not write beside or modify the source RAW file.

To check decoder callback-boundary invariance, run the same file with several
read sizes and compare decoded count, segment table and hash:

```sh
./build/ebc_raw_replay /private/path/observation.raw --max-read-bytes 4096
./build/ebc_raw_replay /private/path/observation.raw --max-read-bytes 65536
./build/ebc_raw_replay /private/path/observation.raw --max-read-bytes 4194304
```

Use `--pace realtime` for SDK real-time playback, `--pace scaled --speed 10`
for ten-times accelerated replay, and `--pace step` to advance one decoded
callback per Enter key. `--pace fast` is unpaced. The read size controls decoder
I/O and is not guaranteed to produce an exact event count per callback.

Queue pressure can be reproduced without a camera by combining a deliberately
small queue with a worker delay. Rejections are expected and make the command
fail; the printed rejected count and queue loss intervals are the audit trail.

```sh
./build/ebc_raw_replay /private/path/observation.raw \
  --pace fast --queue-blocks 2 --queue-bytes 1048576 --worker-delay-us 5000
```

For private observations, pass their existing absolute path. Do not copy or
commit the recording into the repository. `LIFEBC_7.raw` has not been found on
this computer, so its regression remains pending.

## Deterministic CI scenario

`generate_fault_scenario()` uses the fixed default seed
`0x45424353594e43` and creates a small three-second decoded stream containing:

- sparse background events;
- a stationary mixed-polarity flash;
- a 100 ms event-rate burst;
- a moving mixed-polarity track;
- a camera timestamp reset and two timing segments;
- one explicitly missing PPS pulse;
- a one-second GNSS dropout;
- a 100 ms host-clock step; and
- a worker-delay interval aligned with the rate burst.

Every event is labelled with its injection class and continuous session time.
The decoded timestamp deliberately resets. Tests repeat the same seed, compare
a different seed, replay the reset using varied callback boundaries, and verify
event order, multiplicity, segment/source indices and logical bins exactly.

This scenario tests software behaviour. It is not evidence of astronomical
sensitivity, camera transport completeness, PPS accuracy or on-sky false-alarm
rate.

## Pending physical checks

The OpenEB RAW adapter passes a C++17 `-Werror` syntax check against the pinned
4.6.2 headers. It has not yet decoded a local RAW file because the host SDK and
camera permissions are not installed for the current user. Once available,
repeat boundary/hash comparisons on native IMX636 RAW, compare decoder shift
policies, replay external triggers, and feed the output through simultaneous
RAW/scientific-HDF5 validation.

