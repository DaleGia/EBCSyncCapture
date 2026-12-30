# RAW replay and deterministic fault scenarios

The replay path feeds the same immutable `EventBlock` type and bounded queues as
live acquisition. It cannot issue hardware bias writes. The core has no OpenEB
dependency, so callback framing, resets, logical bins and overload behaviour are
covered in CI even when a camera SDK is unavailable.

## Timestamp policy

`ebc_raw_replay` defaults to `--time-shift preserve`. This passes
`RawFileConfig::do_time_shifting_ = false` directly to the HAL file decoder and
retains decoded camera-local timestamps. `--time-shift zero` explicitly enables
OpenEB's per-file decoder shift and is provided only for comparison with older
workflows. A shifted replay is not a substitute for the original camera-local
timestamp.

Any backwards decoded timestamp starts a new timing segment. Source event
indices remain observation-wide and increasing. Logical detection bins are
anchored to the first timestamp in each segment and are independent of SDK
callback boundaries. External-trigger events are retained with their assigned
segment; a trigger that arrives before a segment can be associated is counted
as unassociated rather than silently paired.

Software coverage is continuous between sequential decoded callbacks in the
same segment. A callback boundary is an implementation detail, not evidence of
missing time or events. Only an explicit queue/ring rejection, source-index gap,
segment boundary or known transport fault makes coverage incomplete.

## RAW commands

After installing OpenEB/Metavision and building the camera tools:

```sh
./build/ebc_raw_replay /private/path/observation.raw \
  --time-shift preserve --pace fast --max-read-bytes 4194304
```

The tool uses HAL directly rather than the high-level camera driver, so headless
replay does not acquire the camera application's OpenCV/UI dependency chain. It
reports decoded, queue-accepted, queue-rejected and consumed event counts,
segments, external triggers, queue high-water mark and an event hash. It returns
failure on a decode exception, any queue rejection, or a consumed count
mismatch. It does not write beside or modify the source RAW file.

To check decoder callback-boundary invariance, run the same file with several
read sizes and compare decoded count, segment table and hash:

```sh
./build/ebc_raw_replay /private/path/observation.raw --max-read-bytes 4096
./build/ebc_raw_replay /private/path/observation.raw --max-read-bytes 65536
./build/ebc_raw_replay /private/path/observation.raw --max-read-bytes 4194304
```

Use `--pace realtime` for timestamp-paced playback, `--pace scaled --speed 10`
for ten-times accelerated replay, and `--pace step` to advance one decoded
callback per Enter key. `--pace fast` is unpaced. The read size controls decoder
I/O and is not guaranteed to produce an exact event count per callback.

The default queue permits 4096 blocks and 512 MiB. HAL can emit many small
decoded callbacks from one input buffer, so both independent bounds are needed:
the block limit bounds object overhead and the byte limit bounds event storage.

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

## Physical validation

The direct-HAL adapter was exercised against an IMX636 RAW file recorded on
this host. Twenty unpaced runs (ten preserve-time and ten shifted) each decoded,
accepted and consumed all 818,853 CD events with zero loss intervals. Event
hashes were deterministic within each timestamp policy. The preserve-time hash
was `6064897453840454685`; the deliberately shifted hash was
`6698865423895468029`.

The overload audit was also reproduced using a deliberately constrained queue:
rejections produced explicit loss intervals and a failing exit status. A later
same-stream three-second run recorded native RAW and continuous scientific
HDF5 simultaneously: preserve-time RAW replay and the HDF5 reader both
recovered 5,015,447 events with one segment ending at source index 5,015,447,
and neither path reported a software rejection. Synthetic replay verifies
external-trigger segment association. A physical PPS-bearing RAW remains
pending because the connected receiver has no sky view; that is timing/field
validation rather than a replay-path implementation gap.


## Desktop validation without a camera

A Qt build with the offline suite runs five additional CTest cases through
Qt's offscreen platform. They exercise acquisition and recording with generated
EVT3 RAW through OpenEB, including all recording modes, repeated HDF5 arming,
an injected transport disconnect and reconnect, simulated PPS and exact
desktop/headless parity. The replay source never discovers USB devices or
connects to GPSD. Test recordings go in temporary directories.

```sh
ctest --test-dir build/Release -R '^desktop_' --output-on-failure
```

The `--validation-camera-raw` fixture runs the normal capture lifecycle against
an immutable, bounded RAW file. It can exercise runtime recording transitions
and reconnect logic. `--validation-replay` instead assigns deterministic
receipt clocks and simulated bias capabilities for exact comparison across
rendering speeds. Neither command supplies field calibration.
