# Acquisition performance and overload

The Capture window shows a persistent status strip with warning level,
recording integrity, input rate, same-segment processing lag and software
drops. The Performance window adds processed and written rates, recording
lag, queue age and peak usage, available history, process CPU and resident
RAM, output throughput, disk space and estimated duration, skipped detection
bins and missed PPS. The strip and the failure state remain visible with
preview disabled. In simultaneous recording, the written event rate and
recording lag refer to HDF5. Disk throughput combines the two outputs and
uses file growth and payload writes to the operating system as an estimate.
Storage time remaining is estimated from the current rate and available space.
The transport loss status is unknown on the current camera interface.

Performance sampling and actuation run every 200 ms on a worker independent
of Qt rendering. Warning and rate samples have bounded storage. Processing
lag uses the latest received minus the latest processed camera timestamp
within a timing segment. Recording lag is only meaningful while recording
data continuously. In triggered mode, gaps between written windows are
expected, so warnings use the age of queued and in-flight writes. An SDK RAW
buffer heartbeat distinguishes no recent input from a quiet CD stream with
no detector backlog. Missed PPS reflects the timing model's observed pulse
gaps for the current segment. It is unavailable as a physical validation on
the current setup.

## Configuration

Pass `--performance-config FILE.json` when launching EBCSyncCapture.
This example gives the defaults.

```json
{
  "policy": "preserve",
  "lag_threshold_us": [50000, 250000, 1000000],
  "queue_threshold": [0.50, 0.75, 0.90],
  "recovery_samples": 3
}
```

Warnings use the worst threshold reached by stage lag, queue age, queue
bytes, command counts or pool usage. A threatened history, stalled input,
software rejection, low disk space or writer failure can raise a higher
warning. Recovery needs the configured number of lower-pressure samples.
Preview generation is suspended under pressure and resumes after recovery.
The optional detail panel refreshes more slowly while preview is suspended.
Scientific diagnostic and integrity counters continue during shedding.

- **Preserve** keeps detection enabled while shedding preview. When science
  backlog remains critical and the triggered HDF5 writer has space and queue
  headroom, it finalizes pending triggered windows and appends all subsequent
  original source blocks continuously within the existing timing segment.
  This mode change lasts for the rest of the observation. A low-space or
  slow-disk condition alone does not start continuous fallback.
- **Realtime** bypasses detection for the oldest backlogged blocks while
  continuing to maintain the unfiltered ring and any already selected event
  windows. It discards touched detector bins and suppresses repeated
  timestamps in a skipped bin after resumption. Skipped bins and incomplete
  coverage are recorded explicitly. Continuous recording still receives
  every original block that reaches the worker.
- **Adaptive bias** has a separate controller gate. It accepts an explicitly
  enabled overload target only in Auto Track and caps the target at the
  observer's requested rate. Manual, Auto Tune and Locked do not use the
  override. The app offers the lower target after preview is shed and science
  backlog stays critical. Writer failures, a stalled input or recovered science
  pressure clear the request. Disk pressure alone only raises its own warning.
  The `bias_pressure` transition is the monitor's request. The PID iteration
  log records the actual requested and effective targets.

The controller-worker test uses a simulated sensor response with the production
policy and recovery hysteresis. It verifies Auto Tune entering Locked, the
original target and zero bias writes in Manual and Locked, and opt-in Auto Track
converging within its 10% deadband at both the reduced and recovered targets.
Pointing inhibition, restoration and complete PID-log replay are also checked.
The [lens-equipped camera test](AUTOMATIC_BIAS.md#live-calibration-with-the-105-mm-lens)
used the same production mechanism with a bounded, serial-matched calibration.

On the covered IMX636, the 200 ms delayed-GUI fixture applied a 450 ms science
stall in both recording policies. Preview shedding preceded the bias-pressure
signal in both runs. Every logged decision kept its original target and made no
bias writes in Preserve/Manual or Realtime/Locked. The HDF5 output matched
3,357,453 and 2,742,195 original-event tuples, respectively, against simultaneous
RAW. The runs retained approximately two seconds of history and reported zero
software queue or pool rejection. Callback p99 was bounded by 32 µs in both
runs. Hardware transport loss remained unknown.

The slow-writer fixture recovered 3,039,648 contiguous events with preview
disabled. The private 4 MiB full-disk run displayed a critical failure and
retained incomplete HDF5. A fresh camera open verified all six bias readbacks.

### Live adaptive target

On the lens-equipped IDS IMX636, the 800 ms science-worker stall triggered
preview shedding and then requested the opt-in Auto Track target. The observer
target was 1.39 MEv/s and the overload target was 1.10 MEv/s. Both used the
10% deadband. The median of the last three eligible updates was 1.172 MEv/s
under the reduced target and 1.292 MEv/s after recovery. All six updates were
within their respective bands. The hardware wrote new biases in each phase
using the calibrated ON [−2, +2] and OFF [0, +4] limits.

The pressure test used `--validation-science-stall-ms 800`, Preserve policy,
lag thresholds of 50/150/300 ms, and 86 samples of recovery hysteresis to give
the camera time to settle in each phase. A quiet detection profile kept the
science worker active during the test. Control runs using the same stall
without the opt-in kept the observer target. Locked mode also kept the
observer target and made zero bias writes even with opt-in configured.
The stall trials reported no pool, science queue or ring rejects and no
skipped bins. Peak sampled processing lag was about 648 ms. Hardware
transport loss remains unknown. Bias readback matched the original
configuration after each run.

Failed HDF5 outputs stay under their partial name. After a terminal write
failure, the detector and acquisition workers can continue without feeding
the failed output. Native RAW continues through its separate writer.
Preview or detection shedding is tracked independently of measured loss on
the acquisition path.

## HDF5 audit

`ScientificRecording.overload_audit()` reads two optional tables. Older
files without these tables remain readable.

- `performance/overload_changes` stores timing segment, camera timestamp,
  source index, receipt monotonic time, policy, action and cause.
  Policy codes 0 and 1 are preserve and realtime. Action codes 0, 1 and 2
  are resume detection, skip detection and switch to continuous. Cause
  code 1 identifies a science backlog. Action codes apply from the recorded
  source index onward. Ordinary warning and preview transitions are logged
  to the application's diagnostic stream.
- `performance/detection_gaps` stores segment, half-open camera-time bin
  range, half-open intentionally bypassed source-index range and unique bin
  count. Time endpoints include whole affected bins. A skipped detection
  range is independent of which original events are stored. A prior trigger
  can include the events in a skipped bin.
- Trigger-window termination code 4 identifies a pending window finalized
  when continuous fallback started. Full-sensor events following the
  fallback boundary are recorded directly in the event stream. The
  observation metadata records the selected policy and thresholds.

## Validation

The deterministic tests use production queue, detector, clock and policy
classes with simulated CPU pressure, writer age, a missing PPS edge,
reset-separated timestamps, slow consumers and depleted history. They
compare skipped ranges across repeated timestamps and resets, verify that
already selected windows retain the original events during detection shedding,
and verify that continuous fallback switches at a source boundary without
reopening the timing segment. Controller tests verify opt-in, the override
ceiling, and zero writes in Manual and Locked modes. The transport-only
deterministic rate benchmark is in [Event transport](EVENT_TRANSPORT.md).

The separately invoked camera validation uses a deliberately permissive
profile, shortened 20/50/150 ms warning thresholds, and the covered-sensor rate. The test script limits every
file to 128 MiB and uses a temporary directory. The optional fault flags
require a bounded application run. They apply one delay on the requested
worker and are recorded in the HDF5 observation metadata.

```sh
python offline/validate_live_overload.py \
  BUILD/EBCSyncCapture BUILD/ebc_storage_bench --temp-parent BUILD
```

For the full-disk variant, use a private mount namespace containing an
empty 4 MiB tmpfs and pass its mount path as `--enospc-mount PATH`. The
test waits for the live HDF5 partial file and fills the filesystem with
a competing allocation. The covered-camera run reported a failure transition
with preview disabled, exited with an error and retained the partial output.
A separate live RAW run on the same private volume also reported failure
with preview disabled and retained a partial observation without a verification
certificate. Run regular and full-disk camera checks sequentially.

| Covered-camera test | Peak sampled processing lag | Peak occupied event pool | Exact HDF5 recovery |
| --- | ---: | ---: | --- |
| Preserve, 900 ms science stall, preview enabled | 708 ms | 20.19 MB | 734,315 tuples against simultaneous RAW |
| Realtime, 900 ms science stall, preview disabled | 708 ms | 20.02 MB | 322,116 tuples against simultaneous RAW |
| Continuous, 700 ms write stall, preview disabled | 0 ms | Measured by the run summary | 708,598 contiguous source indices |

Preserve recorded 116 skipped detector bins in one range during
continuous fallback. Realtime recorded 52 skipped bins in eight ranges and
recovered without changing mode. The two simultaneous RAW tests matched
every event tuple and source index against the independent decoded reference
using HDF5 window and overload metadata to derive the expected selection.
Both science stalls recovered with no source-pool or science-queue rejects,
and at least two seconds of contiguous history were retained at shutdown.
The callback p99 was in the ≤32 µs bucket in both runs. The write stall
raised a warning while the science worker remained caught up. These are
covered-camera and fault-injection measurements.

Final automated checks passed 23/23 in Release, 7/7 under focused
ASan/UBSan and 3/3 under focused TSan.


## Paced synthetic throughput

Run the `Paced synthetic production pipeline` job in
[AppImage and acquisition benchmarks](../.github/workflows/appimage-validation.yml)
for a camera-free host benchmark. It feeds deterministic full-sensor events into
the production C++ acquisition callback and science workers, with the default
lunar-night detector and full-sensor history active. Preview, bias hardware and
disk recording are disabled for these two runs.

| Scenario | Scheduled input | Nominal duration | Offered events |
| --- | --- | --- | --- |
| Sustained | 10 MEv/s | 10 s | 100 million |
| Burst | 20 MEv/s | 500 ms | 10 million |

The summary records actual feed and drain times, maximum lateness against the
input schedule, callback latency, exact offered and processed counts, sampled
lag, history, queue and pool high-water marks, and software rejections. The
artifact also records runner CPU and peak RSS. Effective feed throughput is
offered events divided by feed wall time. Use the actual rate and the post-drain
processed count when interpreting losses. A finished CI job is a completed
measurement. Camera, filesystem and integration testing remain part of #18.

The hosted job builds the pre-mask reference revision and current application
as complete source trees on a single runner. It compares day and night lunar
fixtures at the level of candidate and confirmation tables and stored
source-indexed event tuples. The report profiles time in history retention,
lunar ingestion, seed detection, lunar confirmation and window handling.
Detector time includes the callbacks it invokes. Worker timings are
elapsed time within each measured stage, and do not include queue wait
or final observation shutdown.

The earlier detector optimization comparisons recorded below used the
original and optimized kernels with the same application instrumentation.

On an idle development host the same commands can be run from a Release build:

```sh
./build/Release/EBCSyncCapture --benchmark-throughput sustained
./build/Release/EBCSyncCapture --benchmark-throughput burst
```


## Combined acquisition, detection and recording

The hosted workflow also runs both paced scenarios with the default lunar
detector and continuous scientific HDF5 enabled. Each scenario runs separately
with no compression, deflate level 1, and deflate level 6. A seventh case gates
the production writer with a 1.5 s injected delay so the writer queue reaches
its limit deterministically.

The continuous writer batches consecutive queue commands for up to 64 blocks and
waits at most 1 ms to coalesce them. Its staging buffers hold up to one packed
event chunk, one index chunk and 64 timing receipts, approximately 223 KiB.
It retains the original packet index and receipt boundaries. Published writer
counters advance after the HDF5 appends succeed. An explicit queue abort can
retain an already in-flight batch in the incomplete file. The index and the
incomplete marker govern recovery after a write failure.

The checker decodes the packed HDF5 index and compares every indexed row to
the independently regenerated source pattern. For a complete recording it
requires all offered source indices exactly once. For an incomplete one, the
report gives half-open source ranges absent from the verified index and the
count of any packed rows that lack an index. Such a range can include events
offered after the writer stopped. It is distinct from a camera transport loss
measurement. The benchmark keeps only one temporary recording at a time and
reports the offered rate, both sampled lags, queue pressure and output size.

```sh
python3 offline/benchmark_combined_capture.py build/Release/EBCSyncCapture combined-results
```

On the Ubuntu 26.04.1 development host, the 8,192-block science queue
completed three 500 ms uncompressed bursts at 20 MEv/s with 10 million
exact event tuples, source indices and timing receipt rows per run. The
highest sampled science and writer lags were 89.9 and 90.2 ms. This
demonstrates burst retention for the synthetic schedule. The lag remains
relevant to real-time detection, and the covered-camera tests run at a
lower input rate.

## Initial lunar trigger latency

Run the host-paced fixture with a Release build. It exercises the production
acquisition callback, science worker, trigger selector and asynchronous
scientific HDF5 writer.

```sh
python3 offline/benchmark_trigger_latency.py \
  build/Release/EBCSyncCapture trigger-report
```

There are eight ON-only injections of 80 events over 395 µs in a 5 × 5 pixel
patch at different bin phases. The rest of the sensor carries deterministic
background. Both input rates run for 500 ms. The 1 MEv/s fixture sends 512
events per callback and the 20 MEv/s burst sends 8,192. The night profile
keeps its 10 ms bins and the day profile keeps its 2 ms bins.

The report uses the synthetic host schedule as the onset reference. It measures
onset to the planned bin end, bin end to the callback receipt and callback
receipt to candidate publication after the scientific window is armed.
The last interval includes callback handling, queue wait and science work
before candidate publication. It excludes writer completion and final
lunar confirmation. The script derives the union of full-sensor recording
bins from the candidates and independently regenerates all input tuples
and source indices for exact HDF5 readback. Use `--compare BASELINE_REPORT`
to check that candidate, lunar result and window tables match a reference run.

Direct pixel lookup during connected-components traversal uses at most 8 MiB
for the lookup table and retains sparse lookup for larger geometries. It
preserves the order of seed emission and the original event selection.

| Profile and input | Final onset-to-publication p50 / p95 | Verified selected events per recording |
| --- | ---: | ---: |
| Night, 1 MEv/s | 6.18 / 7.99 ms | 500,000 |
| Day, 1 MEv/s | 1.75 / 2.55 ms | 346,000 |
| Night, 20 MEv/s burst | 43.79 / 54.83 ms | 10,000,000 |
| Day, 20 MEv/s burst | 31.29 / 38.97 ms | 6,920,000 |

The quiet results are from one local run per profile. The burst figures are
medians of the per-run percentiles from three local runs on the same host.
The night burst median p95 fell from 70.88 to 54.83 ms. The day burst p95
varied across runs, with no consistent improvement. Every injection armed
a trigger, all selected events matched, and detector and recording decision
tables were identical across the compared runs. These measurements describe
synthetic seed latency. They leave absolute timing and field sensitivity
unverified.

## Triggered recording margin with a measured background

Use a short covered-camera RAW recording and a Release build. The benchmark
decodes the RAW source offline and generates its replay fixture in bounded
temporary storage. The source recording stays intact.

```sh
python3 offline/benchmark_window_margin.py build/Release/EBCSyncCapture \
  build/Release/ebc_storage_bench covered-camera.raw margin-report
```

The fixture retains the camera tuples and compresses the timestamp intervals
of four million background events into a 250 ms burst. It adds four flashes
with known phases and polarity. The production callback receives the EVT3
replay on the resulting camera timeline. The default Lunar Night profile
selects full-sensor windows with 100 ms before and 250 ms after the seed bin.
The checker derives the selection from the candidates and original replay
events, then verifies every recorded tuple and source index. The report also
gives the exact missing source-index ranges against the successful reference.

On the covered IDS IMX636 capture with unchanged biases, the SDK independently
decoded 9,610,550 original events over 12.008 seconds. The fixture used
5,738,836 events including four injected flashes. The burst reached a mean
of 16.0 MEv/s and a peak of 20,329 events in one aligned millisecond bin.

Before receipt batching, the same fixture reached the following limits.

| Replay condition | Exact selected events | Missing versus the reference | On-disk status |
| --- | ---: | ---: | --- |
| Burst | 4,753,679 | 0 | Four complete windows |
| Burst with a 190 ms writer stall | 4,753,679 | 0 | Same four complete windows |
| Stop before the final post-trigger window ends | 4,677,323 | 76,356 | Finalized file with an explicitly truncated window |
| Burst with a 260 ms or 950 ms writer stall | 263,502 | 4,490,177 | Incomplete file containing the first window |

The intentional stop wrote a missing-coverage row for camera time
`[2369993, 2550000)` µs. The verifier identified the absent source range
`[5553758, 5630114)` using the full replay. That missing-coverage row has
unknown source endpoints because capture stopped before those events arrived.

Under the 190 ms stall, the writer queue reached 1,970 commands and the
pipeline retained 2.000420 s of history at shutdown. The longer stalls hit
the 4,096-command limit at about 6 MB queued, below the byte cap. Timing receipt commands filled the queue and the event rejection counter
stayed at zero. The writer reported queue capacity failure and left only a
partial HDF5 file. That file marks the session incomplete. Later windows
never reached disk, so their exact ranges are supplied by the independent
replay report. No measured acquisition-pool or science-queue drops occurred.
The replay preserves the measured covered-sensor event distribution and
uses artificial burst timing and flashes.

Triggered-mode timing receipts now share FIFO entries in groups of up to
64 consecutive rows. Each receipt keeps its segment, source range, camera
watermark and host clocks. A window, segment boundary or any other
command splits a group. The queue counts the allocated receipt storage
against its byte budget. The high-water command count reports occupied
entries and accepted or rejected command totals count individual
submissions.

| Replay with receipt batching | Exact selected events | Peak writer entries | Result |
| --- | ---: | ---: | --- |
| 260 ms stall, production queue | 4,753,679 | 70 | All 12,322 receipts and four windows recovered |
| 950 ms stall, production queue | 4,753,679 | 153 | All 12,322 receipts and four windows recovered |
| 950 ms stall, test queue limited to 32 entries | 263,502 | 32 | Partial file with its first window and a writer failure ledger |

In the deliberately reduced queue, the failure ledger recorded the abandoned
receipt range `[1069360, 2036035)` in one run. The partial file contains the
known rejected receipt and payload ranges available to the writer at shutdown.
It marks the remaining tail unknown. Independent replay still supplies the
expected later windows that did not reach the writer.

### Covered-camera replay at 20 MEv/s

Use `--burst-mev-s 20 --test-interruption --test-disk-full` with the same
margin benchmark. The replay time-compresses five million measured background
events into 250 ms. It keeps the native spatial and polarity distribution and
adds the known flash events. The tested fixture peaked at 32,501 events in an
aligned millisecond. At the production queue limit, the control, 260 ms stall,
and 950 ms stall each preserved all 6,421,508 selected events and their source
indices. The check found no software pool or science queue drops. It also
reported lunar confirmation history evictions during the burst. The separate
unfiltered acquisition history and the recorded window selection remained
complete in these tests.

With the reduced writer queue, the partial HDF5 preserved 263,502 exact events
and the independent window journal identified all 6,421,508 intended events
in the original replay. Under disk-full pressure on a private 4 MiB filesystem,
403,209 indexed events in the partial HDF5 matched the independent replay.
The separate journal still identified the complete requested selection.
Killing the fixture process after its first window was journaled preserved
the 263,502-event selection for that window and left the tail explicitly unknown.

### Combined recording rehearsal

Use `offline/validate_combined_endurance.py APP EBC_STORAGE_BENCH RESULTS` on
an idle camera. It runs bounded 24.5-second acquisitions in Locked mode with
RAW open across four HDF5 re-arms. It reopens each published HDF5 during capture
and compares every selected event with independently decoded RAW after
shutdown. It records output size, resident memory and software drop counters.
The selected-window fixture uses a deliberately permissive detector for covered
sensor data.

Two covered IMX636 trials reopened eight HDF5 recordings during capture.
13,527,394 source-indexed HDF5 events matched 25,944,947 independently decoded
RAW events. Peak resident memory was 698 MiB, capture storage peaked at
141 MB and no software queue or ring rejects were reported. Hardware bias
readback matched before and after the tests. This rehearsal exercises the
combined recording lifecycle. The separate 12-hour endurance result used
native RAW rotation.

For a longer bounded rehearsal, run
`offline/validate_combined_endurance.py APP STORAGE_BENCH RESULTS --trials 1 --duration-ms 75000`.
One 75-second run kept RAW open while opening and finalizing two continuous
and two triggered HDF5 recordings. All four HDF5 files reopened before RAW
stopped. Each HDF5 event and source index matched the independent decode of
2,384,879 RAW events. The four files held 214,960, 986, 114,228 and 552 events
in recording order.

Peak capture storage was 37.8 MB, peak process RSS was 693 MiB and the
acquisition pool reached 20.1 MiB. Peak processing lag was 4.17 ms and the
callback p99 histogram upper bound was 32 µs. The app reported zero software
drops and skipped detection bins, and before/after hardware bias readback
matched. The sensor was covered, preview was disabled and GNSS UTC was
unavailable. Hardware transport loss remained unknown. This run extends
combined-mode coverage at the measured covered-sensor rates.

A separate 4.5-second capture used a high trigger threshold to exercise
finalization with zero selected windows. Its timing receipts covered all
1,057,524 independently decoded RAW events in source order.

With the 105 mm lens attached, the permissive covered-scene profile
overloaded the science queue in a 32-second indoor trial. The input supplied
59.49 million events, the application reported 29.44 million science-queue
rejects and the interrupted HDF5 remained incomplete. The independent RAW
writer verified its recording. That permissive profile deliberately creates
many candidates and is unsuitable for this input rate and scene.

A separate 32-second trial used the stock Lunar Night profile via
`offline/validate_combined_endurance.py --profile PROFILE.json --duration-ms 32000`.
The scene was quieter. All four HDF5 files reopened while native RAW was
active. The two continuous files matched 662,388 exact event tuples and
source indices from 3,035,631 independently decoded RAW events. Both
triggered files finalized with zero selected events and timing receipts
checked against RAW. The application reported zero software rejects and
skipped bins. Peak capture storage was 30.0 MB and peak RSS was 701 MiB.
These runs used different input rates and cannot isolate the performance
effect of the profile alone. Live target-rate acceptance remains open.

### Confirmation history at the covered-camera burst rate

Run the window-margin benchmark with
`--burst-mev-s 20 --compare-confirmation-history`. It replays identical
events through the live acquisition and recording workers with the default
two-million-event confirmation budget and an eight-million-event offline
reference budget. Both runs use the same camera-time pruning, detection
profile and recorder. The larger budget is available only for the benchmark.

The production run evicted 779,608 history events at its count budget. The
reference run recorded zero count-budget evictions. Both produced identical
candidate, lunar confirmation, fit and integration-window tables. There
were 23 confirmations, including the four injected flashes, and zero truncated
confirmation rows in each run. Confirmation availability camera times
matched exactly. The independent recorder check verified all 6,421,508
selected source indices and event tuples in both files. This comparison
qualifies the configured budget for the tested schedule. Higher or longer
bursts and profiles with different windows can change the history needed.
