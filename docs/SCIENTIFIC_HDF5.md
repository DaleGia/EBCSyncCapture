# Scientific HDF5 format

`EBC-scientific-1` is the compact, lossless scientific event format under
development for EBCSyncCapture. It is separate from the earlier
`EBC-stream-1` experiment. The native writer is currently a production
candidate in `src/recording/scientific_writer.hpp`: it has cross-language
round-trip tests and is connected to the live camera science worker through the
bounded asynchronous adapter in `src/recording/scientific_async_writer.hpp`.
Covered-camera acquisition, exact replay, disk-full handling, and storage
benchmarks are described below. Field endurance and physical PPS calibration
remain separate validation tasks.

The live executable supports preview only (`--start-preview`), independent RAW
and sidecars (`--raw-recording-root DIRECTORY`), triggered unfiltered HDF5
(`--scientific-hdf5 PATH`), RAW plus triggered HDF5 (both flags), and continuous
unfiltered HDF5 (`--continuous-hdf5 PATH`). Continuous HDF5 queues
every immutable decoded block and stores all original decoded events. Optional
detection in continuous mode writes candidates and window/source-range audit
metadata without duplicating the event payload. Set `--hdf5-compression none`
to disable compression or choose a lossless deflate level from `0` to `9`.
The default is `1`. The selected codec is recorded in `/events` as `lossless_codec`.

## Publication and integrity

The writer creates `NAME.h5.partial` with root attributes
`schema=EBC-scientific-1` and `complete=no`. On normal finalisation it flushes
and closes the packet tables, writes `complete=yes`, then flushes, closes and
syncs the HDF5 file before creating the final name with a no-overwrite hard link.
It syncs the directory, removes the partial link, and syncs again. The Python
reader refuses `.partial` paths even if the writer was interrupted after
closing the complete file but before publishing it. Existing final or partial
names are refused. A failed write or publication retains the partial artifact.
The writer preallocates an anonymous 2 MiB cleanup reserve and checks remaining
space during event writes and before finalization. The reserve is released before
HDF5 handle cleanup. A concurrent writer can still exhaust space between checks.

The current `complete=yes` indicator proves only that the writer completed its
normal close sequence. It does not prove that the camera or USB transport
delivered every physical sensor event. Hardware loss is unknown unless a
device-specific counter says otherwise.

## Event representation

`/events/data` contains three unsigned 16-bit values per event:

1. `x`
2. `y | (polarity << 15)`
3. elapsed camera microseconds from the block base

`/events/blocks` contains signed 64-bit rows:

1. timing segment
2. row offset in `/events/data`
3. original observation-wide source event index
4. event count
5. camera-local base time in integer microseconds
6. software coverage begin in camera microseconds
7. software coverage end in camera microseconds

Blocks are split before the elapsed time exceeds 65,535 microseconds and may be
split sooner by the configured nominal block duration. The split does not
filter, crop, sort, merge, or deduplicate events. Source indices preserve gaps
between selected trigger windows. A zero-count block explicitly records a time
interval known to contain no events; absence of a block does not make that
claim. HDF5 records numeric datatype metadata, so readers need not assume host
byte order. `/events/external_triggers` retains both edge polarities, original
camera timestamps, channel IDs, callback order and duplicate edges separately
from the CD stream. Its segment field is a hint and can be `-1` near acquisition
boundaries. RAW replay retains the original trigger values and leaves the
segment hint and monotonic arrival time unresolved (`-1`). Trigger edges do not
imply PPS-to-UTC association.

Triggered recordings must receive merged, full-sensor event windows from the
unfiltered history pipeline. Detection output belongs in `/detections`; it must
never replace `/events/data`.

## Timing

All camera and session timestamps are integer microseconds. All UTC and host
timestamps are integer nanoseconds. Floating-point Unix seconds are not stored.

`/timing/segments` maps a camera clock domain to the continuous observation
session:

`session_us = camera_us - origin_camera_us + session_start_us`

A camera reset starts a new segment. Clock interpolation never crosses segment
boundaries. The source-index bounds are half-open. `/timing/pps` stores only
explicitly associated PPS rising edges: segment, camera microseconds, UTC
nanoseconds, uncertainty, measured interval, jitter, and a positive quality
code. `/timing/system` stores acquisition callback receipt observations, and
`/timing/gnss` stores time-valid GPSD TPV reports separately. A GNSS report is
not implicitly paired with a PPS edge. Unknown GNSS uncertainty is `-1`;
unavailable latitude, longitude, or altitude fields use signed 64-bit minimum
as a sentinel rather than a physically misleading zero.

The Python reader linearly interpolates UTC only between two valid PPS anchors
in the same segment and returns a validity mask and uncertainty array. Host
receipt estimates are exposed separately and are not GNSS-synchronised UTC.
PPS interval stability alone is not evidence of absolute accuracy; antenna,
receiver, association, trigger, camera, and optical latency all require physical
validation. The present computer has no satellite view or physical PPS, so no
absolute timing accuracy is claimed.

The live adapter uses the shared session timeline model. Across a reset, the
new segment starts at the preceding session time plus the host-monotonic
receipt gap. Within a segment, elapsed time comes from the camera. Each camera
callback captures adjacent host monotonic and system-clock observations; the
adapter samples those pairs into `/timing/system` at segment start and
approximately every 100 ms thereafter.
These are sparse transport observations, not timestamps for every callback;
the USB, buffering, decoding, scheduling delay, clock synchronisation state,
and host-clock steps are uncalibrated. `receipt_utc_ns` is therefore an
estimated host-system time, not GNSS-synchronised UTC. Time-valid GPSD reports
are queued independently, but observation metadata declares absolute UTC
unavailable until an explicit PPS epoch source is associated with camera
trigger edges.

PPS interval and jitter remain properties of the camera edge sequence even when
an epoch message is missing. Jitter is signed (`measured_interval - nearest
integer_seconds`), so an early pulse is negative. Only an unambiguous epoch
association accepted by the clock model may enter `/timing/pps`; raw edges and
generic GPSD TPV reports do not. The asynchronous writer supports these
validated anchors, while the connected receiver still lacks satellite view and
therefore supplies no physical epoch associations.

The Python reader first applies an exact callback receipt where a stored event
block is fully contained by that callback. For other events it interpolates
between adjacent sparse receipt endpoints using integer arithmetic. It refuses
to extrapolate before the first or after the last anchor, and invalidates an
interval when monotonic/system elapsed times disagree by more than 1 ms. The
returned `host_valid` mask must be checked; a valid host estimate still carries
unknown transport and host-clock synchronisation uncertainty.

For streaming acquisition, `begin_segment` records the known origin and first
source index without inventing a future endpoint. `end_segment` later supplies
the observed exclusive endpoint and rejects any value before an already-written
event. Segment rows are emitted only during finalisation, which refuses to
publish while a live segment remains open. Fixed replay/export jobs may still
declare both bounds with `add_segment`. The round-trip regression exercises
both lifecycle forms and produces identical reader-visible timing rows.

## Metadata and diagnostics

The required top-level groups are:

- `/events`: packed events and temporal/source index
- `/timing`: segments, associated PPS, system receipts, and GNSS reports
- `/camera`: geometry, revisioned JSON configuration, and bias history
- `/processing`: revisioned JSON filter configuration and periodic statistics
- `/detections`: candidates, trigger-window integrity, and selected full-sensor
  event ranges
- `/observation`: observation metadata JSON

Column declarations are stored as group attributes. Numeric code dictionaries,
camera serial/firmware, bias limits and defaults, profile revisions, software
revision, observer/site information, and calibration provenance belong in the
corresponding JSON attributes. `/camera/configuration/history` and
`/processing/filter_configuration/history` map session time to JSON revision
attributes on those groups. Configuration changes must be represented in these
timestamped history tables; a final snapshot alone is insufficient.

`/detections/windows` stores one row for every materialized trigger window:
segment, requested half-open begin/end, actually available half-open end,
source-index begin/end (or `-1/-1` when unknowable), integrity flags,
termination code, and merged candidate count. Integrity flag bits are: 0
complete software coverage, 1 known gap, 2 truncated prehistory, 3 truncated
end, and 4 known source range. This preserves event-free covered windows and
reset/acquisition truncation instead of silently losing those outcomes.

## Python use

From the repository root:

```python
from offline.scientific import ScientificRecording

for block in ScientificRecording("observation.h5").blocks():
    events = block["events"]       # camera_us, x, y, polarity
    session_us = block["session_us"]
    utc_ns = block["utc_ns"]
    valid = block["utc_valid"]
```

The optional `performance` group records overload mode boundaries and
skipped detection-bin ranges. The Python method `overload_audit()` exposes
both tables. See [Performance and overload](PERFORMANCE.md) for the field
definitions and fallback validation.

The reader rejects an unknown schema, a non-complete file, and a missing
required hierarchy. A final name that is absent while its `.partial` name is
present is reported as an incomplete recording.

## Production-mode replay and storage benchmark

`offline/validate_recording_modes.py APP STORAGE_BENCH --temp-parent DIRECTORY`
checks all five live modes with the camera. A permissive test profile generates
triggered windows from covered-sensor events. In the simultaneous mode, selected
source indices are mapped to native RAW replay indices to compare every tuple.
On the covered IMX636, the combined test recovered 917,623 exact tuples with
no extras or omissions compared with the union of audited time windows.
At application shutdown, capture quiesces with both consumers attached so the
last buffer can enter both writers. Independently starting or stopping RAW
during capture still allows different extents. Software fixtures check exact
external trigger fields, empty coverage, gaps, repeated timestamps, and a
packed delta of 65,535 µs followed by a new block at 65,536 µs. A private 4 MiB
tmpfs exercises real HDF5 ENOSPC. A late destination collision verifies that the
existing path is preserved and the staged file is not published.

The simulated timing fixture associates PPS epoch messages with camera edges
using the C++ timing model and stores them through the asynchronous writer.
The Python reader reproduces integer camera, session and host values, the
locked GNSS estimate under simulated 10 ppm drift, and the exact epoch at an
isolated reset-segment anchor. A neighbouring event remains invalid for
absolute UTC. The returned uncertainty describes recorded anchor uncertainty.

A covered IMX636 run streamed for about 13 seconds and finalized 13,055,669
continuous HDF5 events at 6.196 bytes/event without software rejection. The
independently started native RAW file contained 12,941,499 events, with a verified
first source index of 110,277. This run preceded the common shutdown cutoff.
Total launch, capture, RAW replay verification and shutdown took 17.65 s, with
3.46 CPU seconds.

A separate 30-second covered-camera run with deflate level 1 finalized all
32,933,943 decoded events, with zero reported software rejections and writer
queue high water of 394,824 bytes. The result was 160,488,946 bytes (4.873
bytes/event). Launch, acquisition and shutdown took 38.57 s with 13.50 process
CPU seconds. The native tuple reader reopened all rows at 23.33 MEv/s. This
validates sustained writing at the covered-camera rate for that interval.

These are medians of three serial runs on the same 12,941,499 events from the
physical EVT3 RAW stream, on the development host's ext4 NVMe. Write tests read
that RAW, decode and fingerprint tuples, write the target format and sync it.
Read tests reopen the output, reconstruct and fingerprint the tuples. All runs
produced the same ordered-tuple fingerprint. Immediate reads are cache-warm.
Process CPU is relative to wall clock and can exceed 100% across multiple cores.

| Format | Bytes/event | Write MEv/s | Write CPU | Read MEv/s | Read CPU |
| --- | ---: | ---: | ---: | ---: | ---: |
| Metavision RAW | 5.381 | 35.58 | 279% | 40.33 | 309% |
| Scientific HDF5, none | 6.182 | 18.43 | 191% | 68.92 | 458% |
| Scientific HDF5, deflate 1 | 4.842 | 5.68 | 128% | 22.46 | 216% |
| Scientific HDF5, deflate 6 | 4.804 | 2.82 | 114% | 23.22 | 220% |

The installed OpenEB SDK rejected the native HDF5/ECF writer probe with
`HDF5 is not available`. It was built with `HDF5_DISABLED=ON`. RAW needs the
Metavision HAL decoder plugin for its event encoding. Scientific HDF5 uses
the system HDF5 library and its built-in deflate filter, with h5py for the
Python reader. Repeat with `ebc_storage_bench write INPUT.raw OUTPUT
raw|ecf|none|0..9` and `ebc_storage_bench read OUTPUT raw|ecf|custom`.
The benchmark measures native tuple reconstruction, independent of Python
timing interpolation. Checksums, recovery tooling, cold-cache measurements,
long-duration endurance and real PPS validation remain field-readiness work.

## 2026-12-28 covered-sensor live validation

A simultaneous three-second native RAW plus continuous HDF5 run processed
5,015,447 events in 16,036 decoded blocks. The HDF5 worker wrote all 5,015,447
events, finalized cleanly, rejected no commands/events, and reached only
674,864 bytes of queued immutable block storage. Preserve-time RAW replay also
decoded exactly 5,015,447 events with zero rejection. The Python reader found
contiguous HDF5 source indices `[0, 5015447)`, the same one-segment endpoint,
and a `complete=yes` file marker. Synthetic cross-language tests compare every x, y,
polarity and camera timestamp; the hardware comparison independently confirms
counts and source bounds from the same live stream.

The native RAW occupied 25,437,500 bytes (about 5.07 bytes/event). Deflate-1
scientific HDF5 occupied 23,974,044 bytes (4.780 bytes/event) and sustained the
covered-sensor rate of about 1.67 MEv/s without backlog or loss. This short,
cache-affected covered-sensor run is not a 10 MEv/s endurance result.

The full application ran `--scientific-hdf5` for five seconds on the connected
IMX636, serial 4108867923, with no lens and the sensor covered. It accepted and
processed 10,991,130 decoded events in 35,078 immutable blocks, rejected no
science-queue or ring events, ended with zero processing lag, and finalized one
timing segment spanning source indices `[0, 10991130)`. The bounded HDF5 command
queue reached 360 bytes and finalized successfully. The file contains 60 sparse
system-receipt rows, camera identity/geometry, filter configuration, and the
explicit no-absolute-UTC statement. No candidate occurred, so the file contains
no selected event window; this validates lifecycle ordering, sparse receipt
metadata, empty-trigger finalization, and failure accounting, not hardware
trigger recovery or astronomical sensitivity.

A subsequent three-second run after paired host-clock capture was enabled
processed 5,371,877 events and wrote 31/31 system rows with both monotonic and
host-system timestamps. The difference between their consecutive intervals was
between -294 ns and +56 ns during that short run. This checks pair capture and
short-term host-clock consistency only; it does not establish UTC traceability
or camera-to-host transport latency.

The PPS segment-reset integration was then smoke-tested for two seconds with no
physical PPS present: 4,158,982 events were processed with no queue/ring/writer
rejection, the HDF5 file finalized cleanly, and `/timing/pps` correctly remained
empty. The 10,000-pulse deterministic regression includes periodic missing
epoch messages and preserves the correct edge association without inventing
anchors; physical PPS and reset-boundary validation remains outstanding.

## 2026-12-27 synthetic storage benchmark

The Release writer was run for three trials of 10,000,000 deterministic events
per setting on the development computer's ext4 NVMe filesystem. Each writer
measurement includes event generation, packing, HDF5 finalisation, `fsync`, and
directory publication. Values below are medians. The machine was an Intel
i5-1135G7 (4 cores/8 threads), Ubuntu kernel 7.0.0-43, using the Ubuntu HDF5
1.14.6 runtime. The HDF5 deflate filter was available.

| Deflate level | Write MEv/s | Writer CPU s | Bytes/event | Packed read MEv/s |
| ---: | ---: | ---: | ---: | ---: |
| disabled (`-1`) | 61.798 | 0.134 | 6.0227 | 656.259 |
| 1 | 7.550 | 1.295 | 4.5046 | 37.616 |
| 6 | 3.877 | 2.550 | 4.4919 | 37.688 |

The read immediately followed the write and was therefore cache-favoured; it
materialised packed rows but did not reconstruct timestamps. The synthetic
coordinate pattern is more compressible than an uncharacterised sky stream.
These are storage microbenchmarks, not sustained USB-camera measurements.
Deflate level 1 does not yet meet the 10 MEv/s application target on this CPU;
uncompressed output does. Native Metavision RAW, ECF/native HDF5, cold-cache
reads, long-duration thermal behaviour, and real IMX636 traffic remain to be
measured after the camera SDK and udev access are available.

### Failed writer audit

Use `ScientificRecording(PATH).incomplete_writer_audit()` to inspect the
best-effort failure ledger of an orderly stopped incomplete recording. Pass
the partial filename or the intended final filename. The regular event-reading
API still requires a finalized file.

`/performance/writer_failure` stores the rejected command and payload-event
counts and the count of known ranges omitted when the bounded ledger fills.
`/performance/writer_abandoned` stores ranges for rejected continuous event
blocks, rejected triggered windows and rejected timing receipts. The dataset
attributes identify each column and range kind. Source endpoints are
half-open. The final camera timestamp field is inclusive and unknown
endpoints use `-1`. Timing receipt rows identify missing clock metadata,
even when the corresponding events are saved separately. The audit records
the failure reason and marks remaining tail coverage unknown.

The writer attempts to flush this ledger after releasing its cleanup reserve.
The ledger can be absent on older files, after abrupt power loss or when
storage cannot accept the audit. It accounts for queued or rejected work the
writer can identify. An independent RAW reference is still needed to identify
later desired windows and recover original event tuples.

### Independent window recovery journal

Pass `--recovery-audit PATH.jsonl` with a new path to journal detection
window endpoints independently of HDF5. The journal covers the acquisition
stream across recording start, stop and rearm. It includes camera segments,
available window endpoints and detector gap ranges. Use a separate filesystem
from HDF5 if the journal must survive a full recording disk. Retain simultaneous
RAW and its timing metadata as the event source for recovery.

The writer syncs each journal record on a separate thread with bounded queue
and file limits. A missing orderly footer leaves the remaining tail unknown.
A complete footer describes the journaled software coverage. Camera transport
loss remains unknown where the hardware provides no loss counter.

Load the journal with `offline.window_audit.load_window_audit`. Use
`replay_window_mask` with the independently decoded camera timestamps of each
timing segment to select the union of journaled windows. Retain the source
indices from the independent RAW audit alongside the selected events.
`unknown_window_spans` reports requested time outside the supplied verified
RAW intervals. Supply only intervals independently known to have continuous
coverage. A silent sensor interval by itself does not establish coverage.
