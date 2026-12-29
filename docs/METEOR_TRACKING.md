# Native meteor and fireball tracking

The live application and `ebc_profile_replay` enable `MeteorTracker` for a
profile with `kind: meteor`. Select **Meteor and fireball** in Detection profiles
or pass a saved profile with `--detection-profile`. Bin durations are configurable
from 1 to 20 ms. The detector batches cluster summaries by finalized bin. Only
confirmed motion opens or extends a meteor window. The predicted corridor gates
detection associations. The recording still recovers every full-sensor event
in the selected bins across both polarities.

Association predicts each active track at the candidate camera timestamp.
Candidate edges are gated by position, speed and RMS fit residual, then assigned
by deterministic minimum-distance ordering. A one-point seed uses a wider
position gate to bootstrap the fit. Short interruptions can preserve identity.
The default allows 128 active tracks, 16 observations per linear regression,
and 2,048 summaries per bin. An unconfirmed track has eight bins to confirm.
Overload produces an explicit processing failure.

A confirmed track requests coverage starting from its first observation bin.
Subsequent updates extend from the previous observation, including short gaps
even with zero pre/post padding. Adjacent and overlapping requests merge and
deduplicate by original source index. Once enough history has elapsed that a
future confirmation cannot select earlier data, the recorder writes a covered
prefix and releases those leases after serialization. Long tracks therefore do
not hold their entire observing history in memory. Timing resets, processing
gaps, profile changes, and shutdown terminate fits with explicit reason codes.

HDF5 stores aligned `detections/meteor_tracks` and `detections/meteor_fits`
rows for confirmed updates and final track summaries. The integer table has
track and segment IDs, first and last camera timestamps in microseconds,
observation count, profile revision, termination code, and window contributor
ID. The fit table has position at the last observation in pixels, velocity and
speed in pixels per second, RMS residual in pixels, and score. The contributor
ID is `2^62 + track_id` and links to `detections/window_candidates`. Termination
codes are 0 active, 1 gap, 2 timing segment end, 3 observation end, 4 profile
change, and 5 input gap. Use `ScientificRecording.meteor_tracks()` to read both
tables.

## Verification

`meteor_scientific_replay` compares the production HDF5 output with independent
unfiltered event lists. Seven synthetic tracks cover 25–1,500 px/s, crossings,
a short interruption, a long interruption, and a timing reset. Stationary
flashes and isolated hot pixels are present in the scenes and in a negative
control. Padded and zero-padding runs each recover **7/7 tracks** with **zero
false tracks**. Maximum final position and velocity errors are 1.165 px and
0.295 px/s. The runs recover 210,984 and 209,268 exact event rows respectively,
with every selected source index stored once.

The 40-second track streams through over 200 windows across the test. The
padded run peaked at 46,440 bytes of ring memory including off-ring pins
(512 KiB limit) and at 45,567 bytes in the writer queue (8 MiB limit).
The maximum observed callback processing time was 5.077 ms. The last fitted
observation was at most 28.825 ms behind the newest event in the deciding
callback, and the maximum delay from first observation to confirmation was
68.825 ms on the same camera-time basis. These replay delays include bin
completion and callback batching. Camera transport and host queueing are
outside those synthetic measurements.

The optional RAW check encodes the crossing scene as EVT3 using a compatible
local RAW header, then runs `ebc_profile_replay`. Both tracks survive the RAW
decoder and all 2,280 selected event rows match the independent reference.

```sh
python offline/native/validate_meteor_replay.py /path/to/ebc_scientific_async_writer_demo \
    --raw-replay /path/to/ebc_profile_replay HEADER.raw METEOR_PROFILE.json
```

On the covered IMX636, the live meteor profile processed 1,548,644 events with
zero reported software queue or ring rejections and finalized HDF5. No track
was detected in that run. Field sensitivity, tolerance of telescope motion,
and real-meteor fit accuracy remain unmeasured.
