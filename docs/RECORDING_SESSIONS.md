# Recording session lifecycle

Each observation is allocated as a unique UTC-nanosecond directory ending in
`.partial`. The name is created atomically; rapid restarts at an identical UTC
timestamp receive a numeric suffix. Existing final or partial observations are
never reused.

The active directory contains an `observation.json` state manifest, RAW/HDF5
paths and CSV logs with explicit field names and units for timing segments,
PPS, GNSS, host clock, bias history, detection configuration and performance
diagnostics. Camera serial, firmware, event encoding, geometry, software
version, exact Git commit and optional observing metadata are stored in the
manifest. The live application also snapshots the full active bias map, trigger
input enable state, full-frame ROI, timing quality/uncertainty and available
GNSS validity/location at recording start. Strings are JSON-escaped.

Every initial bias is written as the first row of `bias_history.csv`. Manual
GUI changes append requested and actual readback values with a monotonic host
receipt timestamp. If that audit row cannot be made durable, the application
attempts to restore the previous hardware value and reports the operation as a
failure instead of leaving an unlogged configuration change.

Decoded event callbacks, GPSD reports and trigger callbacks feed one bounded
`ObservationAuditWriter`. Producers submit scalar records and references to
immutable decoded blocks. The audit queue limits both command count and retained
event memory (64 MiB). Its worker fingerprints the events and performs CSV
writes, flushes and `fsync` calls. Queue
overflow, a producer active after close, or any filesystem error makes the
audit fail closed and prevents the observation from being published as
complete.

The audit worker writes:

- `timing_segments.csv`: the first camera timestamp observed by this RAW
  session, observation-relative segment start, and half-open global decoded
  source-index bounds;
- `system_clock.csv`: paired monotonic/system-clock samples at the first block
  and at most 10 Hz thereafter, plus the final block of each segment (including
  recording close), including an explicit host-step flag when the
  two clock deltas diverge by more than 1 ms;
- `gnss.csv`: valid reports and explicit disconnected/no-fix states without
  inventing UTC or coordinates; and
- `pps.csv`: every observed rising edge, interval and jitter, timing quality,
  and association status. An edge without a pulse-specific UTC message is
  labelled `accepted_unassociated` and does not acquire UTC merely because its
  interval is close to one second.

Before allocation the filesystem is checked for an operator-configured free
space reserve. While native RAW is active, the UI thread repeats the check at
most once per second and requests a clean writer stop when the available space
reaches the 1 GiB reserve. A successful automatic stop remains a complete
observation and records its reason in the manifest. Empty/cancelled
paths, non-directories, permission failures and insufficient space fail before
a camera writer starts.

On normal stop, all writers must be closed before `finalize`. The manifest is
first changed to `finalizing`, then to `complete` and durably flushed while the
directory still has its `.partial` name. Linux
`renameat2(RENAME_NOREPLACE)` is the single publication point. A final directory
therefore appears atomically with a complete manifest, and a collision can
never replace another observation. A crash before publication leaves a visibly
partial directory; a failed publication is changed to `interrupted` during
session teardown.

Writer failures remain as `.partial` directories with state `failed` and a
reason. Destruction without explicit finalisation records `interrupted`. The
application must show both states as recording-integrity failures and must not
automatically delete them; partial RAW data may still be scientifically useful.

The current live GUI uses this session allocator and asynchronous timing audit
for native RAW. The Capture panel retains the latest RAW recording outcome:
`RECORDING`, `COMPLETE`, `INCOMPLETE`, or `STOP FAILED - WRITER MAY BE ACTIVE`.
Hover over the status to read the full observation path. A cancelled directory
picker preserves the previous selection. Status changes occur on the UI thread.
These states describe RAW; scientific HDF5 reports its integrity separately.
While recording, the UI checks audit health once per second alongside free
space. An audit failure requests a RAW stop and retains an incomplete output;
a failed backend stop remains explicitly marked as possibly still writing.
Queue allocation failure is reported through the same integrity mechanism.
The error buffer itself does not allocate memory.

The recording-session regression suite also imposes a 64-byte kernel file-size
limit in an isolated child after opening a session and starting its audit
worker. It verifies that a real log-write failure becomes observable before
close and that close reports failure. This does not simulate an actual full
filesystem or physical camera disconnection.

On Linux, `recording_enospc` adds an actual full-filesystem regression using a
private user/mount namespace and a disposable 4 MiB tmpfs. It verifies the
free-space warning, asynchronous audit write failure, rejection of finalization,
preservation of the previous manifest and existing payload, and persistence of
the failed state after space is recovered. It passed on this host on 2026-12-29.
The test skips explicitly if user/mount namespaces are unavailable. To run it:

```sh
cmake --build build-release-local --target ebc_recording_enospc_test
ctest --test-dir build-release-local -R recording_enospc --output-on-failure
```

The test executable refuses any directory except an empty tmpfs of at most
8 MiB; the wrapper mounts only 4 MiB and unmounts it on exit. This exercises the
session/audit layer; it does not establish how the camera SDK RAW writer behaves
on ENOSPC or replace an application-level recording fault test.

Validation on 2026-12-29: the full application compiled, all 19 Release CTest
tests passed with the staged dependency libraries on `LD_LIBRARY_PATH`, and a
1.5-second automatic-exit camera run completed with 11,845,676 decoded events
and zero reported software queue rejections. This is a lifecycle smoke check,
not a sustained throughput measurement or a hardware-loss measurement.

Each RAW session saves the active detector configuration and periodic audit
diagnostics. Unavailable writer and transport counters are left blank. Optional
observing metadata can be provided with `--target`, `--telescope`, and
`--filter`. The camera's ROI facility is queried when available.

The OpenEB RAW writer and decoded audit now share a single RAW-buffer boundary
for starting and stopping. Before publishing a recording, a background worker
replays it with timestamp shifting disabled. It checks payload length, decoded
event count, the fingerprint of ordered `(t, x, y, p)` tuples, and timing-anchor
indices and timestamps. A successful check is logged in `raw_verification.json`.
An independently opened EVT3 file lacks the decoder's preceding rollover
history. The certificate records `file_to_camera_offset_us` when preserve-time
file decode needs a whole 16,777,216 µs epoch restored to match acquisition.
Verification accepts that correction only for EVT3 and only when all mapped
event tuples and clock-anchor timestamps agree. The file-domain and
acquisition-domain fingerprints are both available in the certificate.
The RAW payload is synced before publication. Fingerprints detect accidental
changes and do not authenticate data. Preview and capture continue during the
replay check. A new RAW recording can start after verification completes.

Use `ebc_validate_raw OBSERVATION_DIRECTORY` to repeat verification. For a
bounded test with the camera connected, `bash scripts/test_live_raw_enospc.sh
/absolute/path/to/EBCSyncCapture` runs the application against a private 4 MiB
tmpfs. Its zero-byte admission reserve applies only to that test invocation.

## Reading RAW timing sidecars

`offline/raw_timing.py` provides `RawTimingAudit(directory)`. It accepts only
published complete observations and validates segment bounds and anchor order.
Call `event_time(segment, source_index, camera_us)` with Python integers to
obtain the original camera time, observation-relative session time, host UTC
estimate, and explicit timing quality. Arithmetic remains integer nanoseconds;
the reader does not round large UTC epochs through floating point.

Disable optional timestamp shifting when decoding RAW. New recordings with a
verification record support `raw_event_time(file_index, camera_us)`, which adds
the verified first acquisition index to the zero-based replay index. For older
recordings, use `event_time` with an independently verified acquisition index.
The reader rejects out-of-range indices and disagreements with clock anchors.

An exact anchor returns `HOST_RECEIPT`. Between anchors in the same segment,
`HOST_INTERPOLATED` is available only without a flagged host step or a discrepancy
over 1 ms between the monotonic and UTC deltas. There is no extrapolation.
USB/decoder/host latency is not calibrated, so host uncertainty remains `None`.
The reader leaves GNSS UTC and GNSS uncertainty `None` without associated PPS
anchors. Generic GPSD reports and unassociated PPS edges cannot establish event UTC.
Physical receiver calibration and independent absolute UTC validation are
tracked in [issue #18](https://github.com/DaleGia/EBCSyncCapture/issues/18).

Six consecutive RAW observations on the connected IDS IMX636 verified 1,918,297
events and reproduced the exact stored host receipt times at all 26 anchors.
The acquisition stream stayed in one segment, and the observation source ranges
did not overlap. The live 4 MiB tmpfs test retained an incomplete output with no
verification record after the SDK wrote a truncated file.

To validate physical disconnect, start RAW recording into a disposable directory
and unplug the camera's USB cable while the Capture panel shows `RECORDING`.
The panel should report `INCOMPLETE` and the directory should remain `.partial`.
Reconnect the camera while the application is open. After the same serial
reappears, start another recording and verify it finalizes in a new timing
segment. The GUI validation fixture injects a transport error and exercises
this path with the physical SDK camera.

A physical USB cable interruption on the covered IDS IMX636 (serial
4108867923, EVT3) exercised simultaneous RAW and continuous HDF5 with the Qt
preview disabled. The SDK reported `LIBUSB_ERROR_NO_DEVICE`. Capture showed
both recordings as incomplete, both paths retained their `.partial` suffix,
and the RAW manifest recorded the device error. The interrupted HDF5
retained 14,937,211 events. No finalized RAW verification record was issued
for the interrupted session.

The same process reacquired the camera after the cable was reinserted.
Starting both writers from Capture created new files in timing segment 1.
Both finalized. Independent decoding of 7,369,399 RAW events verified every
one of the 6,546,283 source-indexed HDF5 event tuples, including clock mapping
checks at the first and last HDF5 blocks. Hardware bias readback matched
before and after. GNSS UTC was unavailable throughout.

For this camera, the IDS HAL exposes firmware as
`UE-39B0XCP Release Version` when the SDK firmware field is empty. The
application uses that HAL readback in RAW and HDF5 metadata.

Validation on 2026-12-29: all 21 Release tests passed, including integer reader
reconstruction, reset segments, duplicate camera timestamps, host-step rejection,
incomplete/malformed audits and mismatched indices. Recording-session/ENOSPC
tests also passed ASan/UBSan. A 750 ms physical-camera session finalized with
7,117,063 audited events and nine host anchors. The reader verified the final
anchor at source index 7,117,062 and reproduced its host receipt nanoseconds
exactly; GNSS UTC remained unavailable. This checks the live sidecar, not exact
RAW replay alignment or absolute timing accuracy.

## Live EVT3 rollover regression

On the covered IDS IMX636 (serial 4108867923), one continuous camera stream
completed 100 independent RAW writer cycles with 120 ms capture and 100 ms
gaps. Both preserve-time and shifted replay verified the ordered relative
tuples of all 12,088,009 events. Preserve-time replay recovered one full EVT3
epoch for 24 files. Reproduce with `ebc_camera_recording_test DIRECTORY
--cycles 100 --record-ms 120 --gap-ms 100` in an empty test directory.

The production application separately finalized 13 observations with
`--raw-cycle-ms 750 --auto-exit-ms 22100`. A second pass with
`ebc_validate_raw` verified 7,098,437 events across disjoint source ranges.
Ten files used the recorded offset of 16,777,216 µs. Python reconstructed the
first audited event in every file, with GNSS UTC unavailable throughout.
These runs exercised writer cycling and timer rollover on one live stream.
