# Observation setup and field validation

Build the camera application and tools using [the build guide](BUILDING.md).
Before committing to an observing run, use a fresh writable destination on the
actual recording filesystem. Run a short observation in the intended mode
and verify the output before arming a longer one.

## Before recording

1. Check the camera serial, geometry and bias readback. Use Manual or locked
   biases until the optical setup and scene have been calibrated. Follow the
   [bias calibration guide](AUTOMATIC_BIAS.md) to validate control and restore
   the original settings.
2. Select the intended detection profile and record its revision. Check
   the pre-trigger history in Performance at the expected scene rate.
   For a baseline, choose continuous HDF5. For a detector trial, choose
   simultaneous RAW and triggered HDF5 so the stored selection can be checked
   against the independently decoded stream. See [recording controls](APPLICATION_GUI.md).
3. Check the timing status. For an absolute UTC experiment, establish the
   receiver epoch semantics and check PPS polarity and camera timing against an
   independent reference. Log the comparison uncertainty, acquisition state
   and receiver lock and holdover intervals. Follow the [timing guide](TIMING.md).
4. Estimate space from a representative short run on the same scene, output
   mode and compression. Multiply bytes per event by expected events per second
   and recording duration. Add the estimates for simultaneous outputs and
   allow for metadata, higher scene activity and the filesystem reserve.
   For example, 6.182 bytes/event at 10 MEv/s is about 62 MB/s and 2.67 TB
   over 12 hours, based on the [uncompressed replay benchmark](SCIENTIFIC_HDF5.md).

## During and after recording

Monitor connection, timing quality, retained history, write backlog, disk
capacity and software drops with preview on or off. Preserve mode can switch a
triggered writer to continuous recording under critical science backlog. Size
the destination for that workload when running unattended. Report unknown
transport loss as unknown in observation notes. See [overload semantics](PERFORMANCE.md).

Stop normally and wait for finalization. Run
`ebc_validate_raw OBSERVATION_DIRECTORY` on every completed native RAW
observation you intend to use for timing cross-checks. In Python, pass the
preserve-time file timestamp and zero-based decoded index to
`RawTimingAudit(OBSERVATION_DIRECTORY).raw_event_time(index, timestamp_us)`
from `offline/raw_timing.py`. Read completed HDF5 incrementally with
`ScientificRecording(PATH).blocks()` from `offline/scientific.py`. Check
`utc_valid` and `utc_uncertainty_ns` before using GNSS times. Use the recorded
source-index and coverage tables for exact comparison with RAW. Preserve
original and partial files during any recovery. See the
[recording session guide](RECORDING_SESSIONS.md) for incomplete states.

## Evidence and remaining checks

| Test environment | Evidence | Remaining validation |
| --- | --- | --- |
| Deterministic simulation | 10,000 PPS periods with missing and duplicate inputs, holdover and host time steps. Fault cases cover storage failures, overload and reset segments. [Replay and faults](REPLAY_AND_FAULTS.md) | Physical pulse association and independent UTC measurement |
| RAW replay and synthetic injection | Exact full-sensor event recovery and profile replay. Lunar injection and meteor tracking use known input truth. [Lunar](LUNAR_FLASH_DETECTION.md), [meteor](METEOR_TRACKING.md), [profiles](DETECTION_PROFILES.md) | Real lunar observation regression, optical sensitivity and pointing-motion false alarms |
| Covered IDS IMX636, serial 4108867923 | 100 RAW writer cycles including EVT3 rollover, HDF5 rearming checked against simultaneous RAW, and SDK camera reopen after injected and physical USB interruptions. Physical reconnect left both interrupted files incomplete and recovered 6,546,283 exact HDF5 events in timing segment 1. A 30-second compressed HDF5 run wrote 32,933,943 events. [RAW](RECORDING_SESSIONS.md), [GUI](APPLICATION_GUI.md), [HDF5](SCIENTIFIC_HDF5.md) | Live throughput at the target 10 MEv/s sustained and 20 MEv/s burst rates in the integrated application |

The covered-camera tests used the sensor before the 105 mm lens was fitted.
The lens-equipped indoor bias measurements are documented in the
[bias calibration guide](AUTOMATIC_BIAS.md#live-calibration-with-the-105-mm-lens).
The receiver has no satellite view and supplies no PPS. The confirmed `LIFEBC_7.raw`
observation was unavailable in the searched project and observation locations.
Track the field checks in [issue #18](https://github.com/DaleGia/EBCSyncCapture/issues/18).

## Bounded on-camera endurance

A covered-camera run on 2026-12-30 completed 12.000 h. It received 17.226 billion
decoded events and independently verified 16.559 billion across 1,330 RAW
windows covering 11.527 h of camera time. Peak sampled science lag was 8.2 ms and
peak RSS was 851.2 MiB. The pool and science queue reported zero software
rejections. Hardware transport loss remains unknown. [Endurance report on #18](https://github.com/DaleGia/EBCSyncCapture/issues/18)

Run the live application with a continuous camera connection, default detection,
locked biases and preview off. The supervisor rotates RAW every 31 seconds with
a short gap for application verification, then independently reopens each closed
observation. It keeps the latest verified observation and retains certificates,
timing segment tables and five-second telemetry for the full run.

```sh
systemd-inhibit --what=sleep:idle --mode=block \
  python offline/run_endurance.py BUILD/EBCSyncCapture BUILD/ebc_validate_raw \
  build/endurance-18 --duration-seconds 43200 --cycle-seconds 31 --budget-mib 4096
```

Use a new output directory and the same SDK/plugin environment as the app. The
supervisor requests a normal shutdown at its storage budget or a 10 GiB
filesystem reserve. `progress.json` can be read while the test runs and
`report.md` records the outcome. Budget checks poll allocation every two
seconds. Separate RAW windows leave deliberate file gaps, and the test cannot
measure hardware transport loss when the camera exposes no loss counter.
