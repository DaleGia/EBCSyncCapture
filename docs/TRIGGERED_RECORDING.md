# Exact unfiltered triggered recording

Roadmap issue #14 is implemented as a time-selection layer over the immutable
full-sensor acquisition stream. Detection output supplies only a candidate ID,
timing segment and camera timestamp. It cannot supply a crop, polarity mask or
filtered event list. Consequently every original event in a selected time bin
remains eligible for scientific recording, including isolated events,
background, both polarities and events rejected by detection.

## Bin and window contract

All intervals are integer-camera-microsecond, half-open `[begin, end)` ranges.
Bins are aligned to the timing segment's declared origin. Pre- and post-trigger
durations round outward to whole bins. A trigger in bin 103 with two pre-trigger
bins and three post-trigger bins therefore records bins 101 through 106 and has
the exact interval `[1010 ms, 1070 ms)` for a zero-origin 10 ms grid. An event at
1070 ms belongs to the next bin and is not duplicated.

`TriggeredWindowRecorder` pins the available prehistory as soon as the candidate
arrives and extends the pin as post-history arrives. Materialization includes
blocks that have since left the active ring, and the async writer holds the
leases through serialization. Adjacent
and overlapping requests merge and retain every contributing candidate ID.
Final selection uses timestamp offsets into the original immutable callback
blocks; event values are never copied through the detector.

Deduplication uses observation-wide source-index intervals. It does not compare
event tuples, so two physically distinct events with identical timestamp,
position and polarity are both retained. Output slices retain source order,
timestamp order and multiplicity. The scientific HDF5 writer's `append_slice`
method accepts those exact immutable-block offsets and records the original
source indices.

## Integrity and termination

Software coverage metadata is checked continuously across callback blocks. A
source-index discontinuity, rejected ring-buffer block, missing temporal
coverage, expired prehistory, timestamp reset, observation stop or acquisition
failure prevents a complete-coverage claim. A reset or stop finalises any
available prefix with an explicit termination reason and `end_truncated=true`;
it never silently labels the requested post-history complete.

An event-free bin is valid when callback coverage spans it. It produces no
invented events; an HDF5 zero-count coverage row represents that interval where
needed. The distinction between "zero events observed" and "coverage missing"
is therefore preserved.

The HDF5 `detections/window_candidates` table links zero-based window rows to
their candidate IDs. `detections/missing_coverage` gives each window row, the
half-open camera-time interval, and the half-open lost source range where known.
A source range of `[-1, -1]` denotes a time coverage hole or truncated edge
with unknown event count. For known missing indices, the time interval bounds
where those events could have occurred. Source-gap bounds can overlap a time
coverage hole. Older files omit these tables. Use
`ScientificRecording.trigger_window_audit()` to read them.

## Verification

`triggered_windows_test` independently constructs the continuous reference
stream and compares immutable source indices and complete event tuples. It
covers:

- the issue acceptance case of exactly 60,370 events from bins 101–106;
- events on exclusive bin boundaries;
- overlapping and adjacent requests with candidate retention;
- late overlap deduplication by source index;
- event-free bins with valid software coverage;
- reset-truncated post-history; and
- temporal holes despite contiguous source indices.

`scientific_async_hdf5_roundtrip` independently builds an unfiltered Python
reference and supplies its events and a trigger schedule to the production
`TriggeredWindowRecorder` and `ScientificAsyncWriter`. It reopens the compressed
output, expands original source indices from the block table, and compares
every ordered tuple. The prescribed six bin counts are 9,800, 10,150, 10,320,
10,100, 9,950 and 10,050. With just 35 ms of active history, some selected blocks
expire before the 60 ms window closes. All 60,370 events still survive through
their pin leases. Additional replay cases check overlapping, adjacent and late
requests, exclusive bin boundaries, identical tuples, a fully observed empty
window, timestamp reset, a missing time interval and a known source-index gap.
The fixture uses synthetic events and deterministic triggers.

This is a software-integrity result. Camera/transport loss can only be stated
when the vendor stack exposes trustworthy hardware loss counters or an
independent continuous recording comparison proves it. No hardware-loss claim
is inferred from complete software coverage.
