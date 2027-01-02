# Detection profiles

Detection profiles are versioned JSON documents with schema
`EBCSyncCapture-detection-profile`, currently version 1. The production profile
API is `src/profiles/detection_profile.hpp`; its JSON implementation comes from
the nlohmann header pinned inside the OpenEB 4.6.2 submodule, so builds do not
silently select a different system parser.

The resolved document contains identity, observation kind, built-in/custom
status, runtime configuration revision, every timestamp-surface and cluster
parameter, polarity, supported-event budget, recording pre/post time,
multi-timescale integration windows, adaptive-threshold settings, and hot-pixel
policy. Units are explicit in field names (`px`, `us`, and `eps`).

## Defaults

The compiled defaults follow the roadmap trial values:

| Profile | Radius | Lookback | Neighbours | Unique | Cluster events | Bin | Pre/post | Polarity |
|---|---:|---:|---:|---:|---:|---:|---:|---|
| Lunar night | 2 px | 2 ms | 2 | 4 | 6 | 10 ms | 100/250 ms | ON |
| Lunar daytime | 2 px | 0.5 ms | 2 | 3 | 5 | 2 ms | 50/150 ms | ON |
| Meteor/fireball | 4 px | 5 ms | 3 | 5 | 10 | 20 ms | 1000/2000 ms | both |

These are starting configurations, not experimentally calibrated sensitivity
claims. `defaults()` restores them. `duplicate()` creates a custom copy with a
new identity and clears its runtime revision.

## Validation and persistence

Open **Detection profiles** on the Capture panel. Select a field, enter its
value, and click **Set field** to update the draft. Use plain text for names and
enumerated values, and JSON for booleans, numbers and arrays. Click **Apply at
next bin** to validate the entire draft and queue it. The panel identifies the
active revision and any pending profile. Detection must be enabled with
`--start-detection`, `--detection-profile FILE.json` or triggered HDF5 recording
to apply live changes. The editor can manage files with detection disabled.

**Load / Import** replaces the draft only. **Save** updates the loaded custom
file. **Save As / Export** creates a new file. **New**, **Duplicate**, and
**Restore default** provide editable starting points. **Delete file** confirms
the path, validates that the file is custom, and leaves the active settings in
memory. Restart with `--detection-profile FILE.json` to select a saved profile.

Loading is strict. Missing or unknown keys, wrong JSON types, unsupported
schema/version/kind/polarity, invalid units or ranges, unsorted/duplicate
integration windows, impossible geometry, and pre-trigger time exceeding the
available unfiltered history all fail before a profile can be staged. The
previous active configuration is not modified.

`save()` validates the fully resolved profile before writing. Save As refuses
an existing destination and publishes through a temporary file plus hard link,
so it cannot accidentally overwrite another profile. Explicit Save permits an
atomic replacement on Ubuntu. A stale `.tmp` is treated as a visible error.
Import and export use the same strict `load()` and `save()` operations.
`remove_custom_file()` reloads and validates the target, then refuses deletion
when the document is marked built-in.

## Atomic activation and recording history

`AtomicProfile::stage()` validates a complete candidate without changing the
active profile. The processing worker completes the old bin, assigns the next
revision, and logs the old bin's exclusive camera-time boundary and the first
source index processed with the new profile. This works inside a callback
block. Timestamp support restarts at activation. When the requested new grid
straddles that boundary, the first detection bin begins at the activation
boundary and ends on the new grid. Subsequent bins follow the requested grid.
Already-triggered windows retain their requested intervals. A change to a
longer pre-trigger duration can wait for a later boundary so new windows do not
require writing earlier source indices after already serialized windows.

This separation is intentional: GUI editing, disk I/O, and JSON parsing do not
run in the acquisition callback and cannot partially change an in-flight bin.
Activation rejects backwards segments and non-advancing boundary timestamps in
one segment. The active engine applies the timestamp surface, cluster, polarity,
bin and recording settings. Multi-window integration, adaptive thresholds and
automatic hot-pixel policy are editable and retained in the resolved document
for their processing stages. The live single-bin engine does not execute those
three policies.

## Recording and replay

HDF5 stores resolved JSON per revision under `/processing/filter_configuration`,
an ordered history, and a boundary table with segment, camera microseconds,
first source index, and revision. Read it with
`ScientificRecording.detection_profile_history()`. Candidate records retain the
applied revision. Native RAW observations store a starting snapshot in
`detection_configuration.json` and subsequent revisions as JSON indexed by
`detection_configuration.csv`.

Replay one profile with `ebc_profile_replay INPUT.raw PROFILE.json OUTPUT.h5`.
That tool uses unshifted RAW camera timestamps and the same detector, trigger
window and HDF5 path as the live application. Use `--save-copy FILE.json` to
save the resolved input, or `--change CAMERA_US PROFILE.json` to stage a
second profile during replay. Timing is replay-relative, with no absolute UTC
association. To check save/reload, overrides and rejection on the same RAW input:

```sh
python offline/validate_profile_replay.py build-app/ebc_profile_replay \
    INPUT.raw detection_configuration.json CAMERA_US_INSIDE_FILE
```

Use the configured OpenEB/plugin environment. The script requires a RAW input
with detectable activity, creates temporary outputs, and uses a permissive
test configuration. Its detector performance is not an optical calibration.

## Tests

`tests/detection_profile_test.cpp` covers all defaults, exact save/load,
identical replay candidates, Save As collision, explicit overwrite, duplicate,
custom deletion, built-in deletion refusal, unsupported version, unknown
fields, insufficient history, preservation of last-known-good state, and
revisioned boundary activation. The integration case switches polarity and bin
length midway through a decoded callback, verifies unchanged unfiltered
recovery, and reproduces the resolved override from the recorded revision.

On the connected covered IMX636, a preserved-timestamp RAW recording replayed
to 17,096 identical candidates and 2,514,613 identical stored event rows before
and after Save As and reload. Changing polarity, temporal radius and post-trigger
duration produced a second revision at camera time 1,010,000 µs and source index
1,412,008. Replay recovered that exact JSON from HDF5 and saw candidates for both
revisions. A malformed file, an unsupported version and an impossible history
request each produced an actionable error and the unchanged baseline output.

## Dark calibration and hot-pixel mask

In **Detection**, select **Calibrate hot pixels** and cover the lens fully
before confirming. Use Manual or Locked bias mode. The calibration counts
unfiltered ON and OFF events over three consecutive 10-second camera-time
windows. Keep the lens covered until all three finish. The default minimum
is 50 events/s per polarity. A pixel must exceed both that minimum and a
background threshold in the same polarity in all three windows. The threshold
uses the per-window 90th-percentile pixel count and a count-noise allowance.
A profile's hot-pixel enable switch controls whether the calibrated map is
used by the detector.

Concentrated persistent activity is eligible for masking. The survey accepts
steady broad dark noise and rejects widespread bursts, widespread activity
above the configured pixel-rate floor, or positive illumination readback when
the camera provides it. An interrupted timeline, measured software losses,
a timeout, or more than 1,024 selected pixels also rejects the calibration.
Cancelling or rejecting a survey keeps the current mask. The camera SDK
does not report hardware transport loss, so dark calibration cannot certify it.

Use **Mask display** for the preview overlay or the dark-rate heatmap.
Pink indicates ON, blue indicates OFF and yellow indicates both. Click a
pixel to inspect its coordinates and minimum per-window rates. The heatmap
uses the maximum measured window rate on a logarithmic scale. It is
available for the current calibration. A reloaded mask retains its flagged
coordinates and measured rates. The live heatmap does not need to be saved
to reproduce detection. Use **Export hot-pixel mask** to keep the calibration
as a standalone JSON file, **Load hot-pixel mask** to apply a compatible map,
or **Clear mask** and **Restore previous mask** to compare settings. A live
import checks sensor geometry, camera serial and the calibrated bias
readbacks. A saved mask is held fixed while recording.

Mask application is a detection-profile revision. HDF5 stores the exact
sparse map under `hot_pixels.mask` in the resolved profile history.
Native RAW stores the same configuration in the initial detection JSON and
the detection-revision sidecars when the mask changes. Each revision
records a camera-time boundary and the first affected source index. The
detector masks the recorded polarity, including during lunar confirmation.
The scientific writer receives original full-sensor events regardless of
mask membership, including isolated events and both polarities. Load the
resolved profile on replay to reproduce the mask.

The calibration keeps two 32-bit counters and two minimum-count accumulators
per pixel, plus two byte maps. That is 15.8 MiB at 1280×720, excluding the
small sparse result and any independently configured acquisition buffers.
It counts off the acquisition callback. A local 24.6-million-event synthetic
calibration took 128 ms of bench wall time including block construction.
In a timestamp-surface microbenchmark, a mask with unchanged detector output
added a median 17.2 ms over five million events, about 3.4 ns per event.
These measurements are compute checks on this development host.

The deterministic production replay recovered every selected tuple and
source index, including both masked polarities in bins selected by an
independent cluster. Saved-profile reload reproduced the detection table
and selected events. A live Qt test loaded a three-pixel fixture, painted
all three overlay colors, cleared and restored the mask and cancelled a
dark survey without changing the restored map. Native RAW and HDF5 both
retained the three resolved revisions. All 7,259,034 overlapping events
matched exactly. The uncovered-scene survey was rejected.

On the covered IDS IMX636 with the 105 mm lens, the camera reported 0 lux
and a 1.57 MEv/s baseline. The operator-confirmed covered run completed all
three windows at 50 events/s per polarity and found seven hot pixels, one
OFF-only and six in both polarities. The app reported no software queue
or pool rejections during calibration. A new capture reloaded the measured
mask, saved it in RAW and HDF5, and matched all 4,107,461 overlapping event
tuples and source indices against independently decoded RAW. All six bias
readbacks were unchanged.
