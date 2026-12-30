# Timing architecture

EBCSyncCapture treats timing as several separate domains. They must not be
collapsed into one timestamp without an explicit, auditable transformation.

## Timestamp domains

1. **Camera-local time** is the decoded event timestamp in integer
   microseconds. It is retained exactly as supplied by the decoder within a
   timing segment.
2. **Observation-session time** is monotonic across decoder resets. A segment
   begins when camera time moves backwards, when the camera is re-opened, or
   when an explicit reset is reported. Segment mappings are stored rather than
   rewriting original event timestamps.
3. **Host receipt time** is a monotonic-clock observation made when a block or
   trigger callback is received. It is useful for diagnostics and a coarse UTC
   estimate, but it contains USB, scheduling and decoder latency.
4. **System UTC** is sampled independently of the monotonic clock. A detected
   host-clock step starts a new reconstruction interval.
5. **GNSS/PPS UTC** is available only after a camera trigger edge has been
   matched to an independently identified UTC second. Ordinary GPSD TPV time is
   displayed for receiver monitoring but is not automatically assigned to a
   trigger edge.

All camera values use signed 64-bit integer microseconds. UTC and uncertainty
values use signed 64-bit integer nanoseconds. Floating-point Unix time is not
used.

## PPS association and clock fit

For each rising edge the application records camera time `c_i` and monotonic
receipt time `m_i`. A separate, pulse-specific epoch message supplies UTC
`u_i`, its monotonic receipt time and an uncertainty. Candidate edges are
selected using configured message-latency bounds. Zero candidates, multiple
candidates, repeated epochs and non-monotonic messages are rejected rather than
guessed.

After at least three anchors, the mapping is fitted as

```text
UTC_ns(c) = u_ref + b + r * (c_us - c_ref)
```

where `r` is the median of pairwise anchor slopes and `b` is the median anchor
residual. This robust fit estimates camera frequency without assuming exactly
1000 ns per camera microsecond. New anchors with excessive residuals are
rejected. Missing edges and missing UTC associations are counted separately.

The reported uncertainty is a conservative working bound combining the largest
anchor uncertainty in the fit window, a robust residual term and configured
holdover drift. It is not a confidence interval. Estimates transition through
`NO_SIGNAL`, `ACQUIRING`, `LOCKED`, `HOLDOVER` and `INVALID`; expired holdover
does not return UTC.

## Current live integration

The camera trigger callback only timestamps rising edges and updates the timing
model. It does no file I/O and never updates GUI widgets. GPSD runs in one
reconnecting reader thread and publishes immutable snapshots. NanoGUI reads
those snapshots on its own UI thread. While native RAW recording is active,
both producers submit small records to a bounded audit queue; its worker writes
PPS and GNSS rows. The decoded-event producer uses the same queue for segment
bounds and sparse paired monotonic/system-clock anchors. Any rejection or disk
failure prevents a complete observation manifest.

A receiver-specific adapter may submit a pulse-specific epoch through
`--pps-epoch-fifo PATH`. The input is an existing local FIFO owned by the
observer with mode 0600. Each newline-terminated message has fields
`EBC-PPS-2 seconds nanoseconds pulse_monotonic_ns report_receipt_monotonic_ns uncertainty_ns`.
The adapter must identify the pulse and measure its time independently in
the host monotonic clock domain. Use the receiver report's arrival time for
the separate receipt field. A pulse-numbered receiver report combined with a
separately timed PPS capture is one possible source. If the PPS capture starts
in another clock domain, the adapter must account for clock offset, uncertainty
and host clock steps when converting it. Generic GPSD TPV and legacy
`EBC-PPS-1` arrival-only messages are rejected.

The camera callback must fall within 100 ms of the independent pulse reference,
and the report must arrive 0–900 ms after the callback. These are association
gates. Absolute timing accuracy requires a separate measurement against a
traceable source. A report delayed by a full pulse period can otherwise
mislabel the next edge before initial lock. The application rejects malformed,
stale, duplicate, out-of-window or ambiguous input. Matched epochs go into the scientific anchor table
when their acquisition segment is open. Close and reopen the bridge without
restarting acquisition by keeping the configured FIFO in place.

## Validation status

Automated tests cover nanosecond conversion, edge interval and jitter,
duplicate/missing pulse handling, ambiguous epoch association, clock frequency
fit, bounded holdover, timestamp reset segments, host-clock steps, asynchronous
audit draining and exact CSV reconstruction. The live wrapper is tested with
simulated edge/epoch sequences and sanitizers.

GPSD disconnection and connection-failure reports carry the monotonic host
receipt time even when no receiver UTC is available. The live GPSD adapter uses
the same checked integer seconds/nanoseconds converter as the clock model;
malformed epochs and addition overflow are rejected as invalid samples. Tests
include the exact largest signed 64-bit nanosecond epoch and the next nanosecond.
On 2026-12-29 a short physical-camera RAW run finalized cleanly and logged two
unavailable-GNSS reports with nonzero, increasing monotonic receipt timestamps.
This verifies dropout audit placement, not receiver UTC or PPS association.

A covered-sensor hardware run on the IDS IMX636 recorded 5,048,052 events in a
three-second native RAW file. Preserve-time replay recovered exactly 5,048,052
events in one segment with no software rejection. The corresponding audit
contained the same half-open source bound, 30 sparse clock anchors, explicit
no-fix GNSS states and no PPS rows, as expected with the receiver lacking sky
view. This validates the live data path, not absolute UTC accuracy.

The connected receiver currently has no satellite view and supplies no PPS.
Consequently, no physical UTC accuracy has been measured and the application
must show absolute PPS time as unavailable. PPS interval stability by itself
would validate only the local interval measurement, not the UTC epoch or
absolute timing accuracy.

## Issue #4 follow-up

The live PPS display now ages its lock from the last accepted edge receipt.
The displayed epoch remains the epoch of that edge. GNSS timestamps age out
after three seconds without a time or fix report, even if GPSD continues
sending sky or device reports. An explicit GNSS outage is stored with UTC
`-1` in HDF5. Scientific HDF5 stores a receipt for every accepted block.
The Python reader uses source-index containment before trying legacy sparse
host interpolation. It exposes `utc_quality` alongside UTC validity and
uncertainty. Codes 1–3 are recorded anchor quality, 5 is retrospective
interpolation, and 0 is unavailable. Ambiguous anchor tables are rejected.

In five covered-camera recording cycles, 896,596 CD events matched the live
ordered sequence on preserve-time and shifted RAW replay. For shifted replay,
the five measured offsets were 172032, 851968, 1536000, 2215936 and 2899968 µs.
Each offset applied to that file. Camera time advanced across all four RAW
recording gaps. A six-event synthetic EVT3 fixture wrapped at 16777216 µs
through the installed decoder and stayed in one segment. The production
capture modes passed, including 261,769 exact triggered tuples verified
against simultaneous RAW.

The 10,000-period simulation rejects late and duplicate epoch messages,
retains correct assignments through a missing edge, and ages from lock to
holdover and expiry when the stream of pulses ends. An epoch rejected by the
clock no longer consumes the candidate edge. Absolute UTC with the attached
receiver still requires a verified pulse-specific receiver epoch adapter and
physical PPS validation. Native RAW sidecars keep the sparse anchor CSV
for compatibility and add a compact `block_receipts.bin` sidecar
with every accepted acquisition block. It uses the ASCII header
`EBC-RAW-RECEIPTS-1` followed by a newline and fixed 56-byte little-endian
records. The fields are segment, first source index, count, last camera
timestamp, monotonic receipt, system UTC receipt, and a host-step flag.
The RAW reader uses source index to resolve repeated timestamps across a
host step. Older observations fall back to sparse anchor reconstruction.
RAW session time bridges resets using the preceding segment's final
camera-mapped time plus the monotonic receipt gap. The binary sidecar
is synced before the observation is published.

RAW GNSS reconstruction uses explicit matched PPS anchors with uncertainty.
Unassociated edge estimates and ordinary GNSS reports are excluded.

Opening an EVT3 RAW window after a prior timer wrap can decode at a smaller
file-local epoch even with timestamp shifting disabled. The application
preserves the RAW bytes and verifies a constant whole-period mapping against
the acquisition event digest and receipt anchors. Pass the file timestamp
from preserve-time decode to `RawTimingAudit.raw_event_time()`. It adds the
certified `file_to_camera_offset_us` before reconstructing the event's clocks.
This mapping is separate from any host UTC or PPS model.

Both Python readers keep exact PPS anchors and use retrospective interpolation
only between anchors in the same segment, at most ten pulse periods apart.
Across a bracket with missing pulses, uncertainty includes the larger anchor
uncertainty plus 5 ppm of elapsed camera time to the nearer anchor. This is a
model allowance, expressed in integer nanoseconds. A longer outage leaves UTC
unavailable between the anchors. HDF5 also exposes `host_clock_steps()`, which
returns source-indexed monotonic and system clock deltas for receipt steps
greater than 1 ms. The original receipt timestamps remain available.

The updated 10,000-period simulation checked 9,988 associated epochs against
their original edge and segment, including an explicit acquisition restart.
The cold-start test rejects a previous pulse's late report before the
clock has any anchors. A simulated host UTC step is persisted at the exact
source block and survives HDF5 readback. An EVT3 fixture crossing rollover
recovered six exact CD events and four exact external trigger tuples.

On the covered IDS IMX636, 24 more RAW writer cycles matched 12,909,150
ordered CD events on preserve-time and shifted replay. Three preserve-time
files needed a whole EVT3 epoch restored. The live FIFO rejected both a
legacy message and a version-2 report without a camera edge. The simulation
exercised lock, holdover, reacquisition and persisted uncertainty. The input
still has no physical PPS. Receiver latency and UTC accuracy against a
traceable reference remain field acceptance checks in
[issue #18](https://github.com/DaleGia/EBCSyncCapture/issues/18).
