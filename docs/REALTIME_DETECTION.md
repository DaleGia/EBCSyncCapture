# Real-time spatiotemporal detection core

`src/detection/spatiotemporal.hpp` is the production-candidate detector for
roadmap issue #10. It consumes the same immutable, full-sensor `EventBlock`
references used by recording. Detection never changes, removes, reorders, or
crops those blocks. A candidate is a time-selection signal only; scientific
recording must continue to use the original unfiltered ring buffer.

## Defined algorithm

For the selected detection polarity, the timestamp surface stores the latest
timestamp at every unmasked pixel. An event is supported when at least the
configured number of **distinct other pixels** inside the inclusive Euclidean
radius have timestamps greater than or equal to
`event_time - lookback_us`. The event's own pixel is excluded. Earlier events
with the same timestamp are eligible; repeated events at one neighbouring
pixel still count as one neighbour. OFF, ON, or both polarities can be selected
for detection without changing the input stream.

Supported events retain their multiplicity and source indices. Within each
half-open bin aligned to `bin_origin_us`, their pixels are joined into
Euclidean-radius connected components. Components meeting both the unique
pixel and supported-event thresholds emit:

- timing segment, bin and half-open bin interval;
- onset and last supported-event time;
- first original source index;
- event-weighted centroid;
- supported, unique, ON, and OFF counts;
- score; and
- profile ID and revision.

Timestamp support intentionally crosses bin and callback boundaries. Connected
components are bin-local. A timing-segment transition clears the surface. A
detection-queue sequence or source-index gap discards the partial detection bin
and clears support rather than allowing stale context to create a candidate.
The recording consumer remains independent and its own loss status is not
changed by a detection gap.

Hot-pixel masks apply only to the timestamp surface. Masked events remain in
the original block and therefore remain available to continuous and triggered
scientific recordings.

## Bounds and failures

The timestamp surface uses fixed memory proportional to sensor area. At
1280x720 with radius 2, its padded `int64` timestamp array is about 7.45 MB.
Supported events in the active bin have a configurable hard count limit. An
overflow throws an explicit detection error, discards the incomplete bin, and
clears timestamp support. Bins touched by the unprocessed callback remainder
are suppressed before detection resumes with fresh support. A bin whose
exclusive endpoint cannot be represented is also rejected.

Profiles reject invalid radii, time windows, polarities, bin origins, and
budgets. Geometry initialization also rejects impossible distinct-neighbour or
unique-pixel requirements. Geometry changes during a detector instance are an
error. The detector is deliberately non-copyable and non-movable because its
surface holds a stable reference to its internal hot-pixel mask.

## Verification

`tests/spatiotemporal_detector_test.cpp` compares the timestamp surface with a
small brute-force reference over deterministic randomized events for ON, OFF,
and both polarities. A separate quadratic event-graph reference checks complete
candidate records and original block tuples for three callback partitions and
all three polarity settings. It separately checks sensor edges, repeated pixels,
inclusive timestamps, hot pixels, sparse clusters, callback splits, bin
crossings, timing resets, queue gaps, source onset, multiplicity, and explicit
budget failure. It also verifies that the original event tuples are unchanged.

`src/processing/live_science.hpp` now connects the detector and independent
unfiltered ring on the live science worker. A candidate contributes only its
segment and trigger time to `TriggeredWindowRecorder`; spatial and polarity
fields cannot enter the recording-selection interface. The coordinator merges
overlapping bin-aligned windows, deduplicates only by original source index,
and emits explicit incomplete results on reset or observation stop. It flushes
the old detector bin and materializes pending windows before appending a new
timing segment, because the ring intentionally evicts old-segment history.

`tests/live_science_test.cpp` exercises that integration end to end. Its
detection filter accepts only a small ON cluster, while the recovered
three-bin window is compared event-for-event with the independent original and
includes OFF events, isolated events and events outside the cluster. Source
indices, order, timestamps, coordinates, polarity and multiplicity are exact.
It also verifies reset-time recovery before old-segment eviction. The test
passes under ASan/UBSan and TSan.

## Synthetic throughput baseline

`ebc_detection_bench` generates deterministic uniform full-sensor events in
8192-event immutable blocks and runs the default night profile. On 2026-12-27,
Release (`-O3`), GCC 15.2, Linux 7.0.0-43, Intel i5-1135G7, three trials of two
million events per configured input rate produced these medians:

| Synthetic input | End-to-end processing | Maximum detector consume call |
|---:|---:|---:|
| 1 MEv/s | 24.106 MEv/s | 2.974 ms |
| 5 MEv/s | 23.141 MEv/s | 2.831 ms |
| 10 MEv/s | 22.292 MEv/s | 0.707 ms |
| 20 MEv/s | 18.532 MEv/s | 3.094 ms |

End-to-end throughput includes deterministic event generation and immutable
block construction; the consume-call measurement excludes those two steps and
includes bin finalization. These are short, cache-warm synthetic measurements,
not live-camera or endurance results. Candidate confirmation also waits for the
configured bin boundary (10 ms for the default night profile), so consume-call
time must not be presented as total trigger latency. Live rate distributions,
hot pixels, pointing movement, queueing, multi-window confirmation, and optical
injection still require measurement.

On 2026-12-28, the optional integrated path was run for five seconds on IMX636
serial 4108867923 using `--start-detection`. It accepted and processed all
17,070,924 decoded events in 53,989 immutable blocks with zero science-queue or
ring rejection, zero final processing lag, a 753,856-byte science-queue high
water mark, and a 286,953,440-byte ring high water mark. Total process wall
time including camera open and clean shutdown was 9.66 seconds and maximum RSS
was 488,740 KiB. The camera had no lens and its sensor was covered. No candidate
occurred in that short covered-sensor run, so this is dark/background transport
and performance evidence, not illuminated-scene or astronomical detection-
sensitivity evidence.

Run the benchmark with:

```sh
cmake --build build-release --target ebc_detection_bench
build-release/ebc_detection_bench 2000000
```

A follow-up Release run used ten million events per rate in separate processes
and measured peak process RSS with `/usr/bin/time`. Maximum detector-call time
includes the final flush. The generator and immutable block allocation are
included in the throughput measurement. This is uniform synthetic background.

| Synthetic input | Processing | Maximum detector call | Peak RSS |
|---:|---:|---:|---:|
| 1 MEv/s | 30.914 MEv/s | 5.255 ms | 11,332 KiB |
| 5 MEv/s | 33.454 MEv/s | 2.902 ms | 11,352 KiB |
| 10 MEv/s | 29.582 MEv/s | 2.740 ms | 11,468 KiB |
| 20 MEv/s | 22.332 MEv/s | 2.871 ms | 11,892 KiB |

Repeat an isolated rate with `/usr/bin/time -f 'peak_rss_kib=%M'
build-release/ebc_detection_bench 10000000 20`.

## Remaining integration

The pipeline coalesces confirmed candidates until the next bias sample on its
worker. The integration test feeds this signal into the Auto Track controller
and verifies that the iteration performs no bias writes. Live automatic writes
and their hardware calibration are tracked in #13.

The live application still needs profile selection/editing (#12), lunar multi-window
confirmation (#16), meteor association (#17), GUI presentation, and optical
plus RAW validation. The live worker now publishes ordered segment, candidate,
and complete unfiltered-window commands through a bounded fail-closed HDF5
writer, but exact hardware-trigger recovery has not yet been compared with an
independent continuous RAW reference. The final bin at an observation or
timing-segment edge is explicitly marked edge-truncated. `--start-detection`
therefore remains a bounded development mode rather than a complete observing
mode.
