# Automatic contrast-bias control

The production controller core is in `src/bias/controller.hpp`. It consumes
unfiltered ON and OFF event counts measured before detection filtering. It does
not own the camera callback and performs no work on that callback thread.

## Safety boundary

Automatic mode is disabled unless both configured contrast biases provide all
of the following:

- a modifiable OpenEB facility;
- a finite recommended minimum and maximum;
- an experimentally verified sign relating register changes to event-rate
  changes; and
- successful reads of both current values before every update.

OpenEB's `LL_Bias_Info` supplies ranges and modifiability, but not the last of
these physical relationships. `MetavisionHardware` therefore accepts verified
directions separately and requires a non-empty evidence reference. A sensor
name, bias description, or behaviour reported for another camera is not
sufficient evidence. Replay sources cannot provide this interface.

Manual and Locked modes never call the hardware write method. Auto Tune uses
the same closed-loop controller as Auto Track, then enters Locked after the
configured number of consecutive in-band updates. Only `bias_diff_on` and
`bias_diff_off` are controlled. Bandwidth, high-pass, and refractory biases are
outside this controller.

`OriginalBiasSnapshot` captures both controlled values before an experiment and
provides an explicit, readback-verified restore operation. Restoration is not
hidden in a destructor because failures must be visible and recorded.

## Controller

The default background statistic is a five-second sliding median. Samples are
excluded while a bias is settling and whenever a detection, astronomical
transient, or pointing movement is active. Disconnected, stale, invalid, and
non-monotonic samples inhibit control. A camera disconnect also clears the
background history.

For measured rate `r` and target `q`, the bounded control error is

```text
e = clamp(log(max(r, floor) / max(q, floor)), -e_max, e_max)
```

The PID uses actual monotonic elapsed time, a bounded integral, conditional
integration at the controller-output limit, a configurable deadband, and a
per-update register step limit. At sensor bounds the integral update is rolled
back. The verified hardware slope translates the requested rate correction to
the correct register direction. Linked mode applies a common correction from
total rate; Independent mode controls ON and OFF targets separately.

Every due iteration returns a diagnostic record containing raw and robust
rates, requested and effective targets, errors, P/I/D terms, requested values,
hardware readbacks, inhibition, saturation, rollback, and unreachable-target
state. An overload policy may supply a temporary effective total target, which
is recorded separately from the observer's requested target. The override
requires `allow_overload_target` in the controller configuration and Auto
Track mode. It can lower the effective target to the supplied rate. The
app routes sustained science backlog to the bias worker after preview
shedding. See the [live calibration](#live-calibration-with-the-105-mm-lens)
for the camera test and measured operating ranges.

Writes are bounded to the recommended ranges. Both values are read before a
paired update and every write is immediately read back. If either write or
readback fails, the controller attempts to restore both original values from
that iteration, clears its robust history, resets PID state, and reports the
failure. A repeated inability to move at a recommended limit marks the target
unreachable; it is never silently reported as convergence.

## Tests and current validation status

`tests/bias_controller_test.cpp` covers:

- refusal to enter automatic mode without verified direction;
- no writes in Manual and Locked modes;
- convergence of a nonlinear simulated sensor to within ten percent;
- positive and negative register-to-rate directions;
- limit saturation and unreachable-target reporting;
- astronomical-transient inhibition;
- finite bounded behaviour at zero event rate;
- rejected paired writes with rollback; and
- explicit restoration of the captured starting configuration.

This is control-software validation, not camera calibration. The connected USB
device identified during the 2026-12-27 audit is an IDS UE-39B0XCP with an
IMX636, despite the initial IMX646 description. On 2026-12-28,
`ebc_camera_bias_sweep` physically tested +/-10 offsets around the zero defaults
for both contrast biases, with bracketed baselines and uninterrupted streaming.
The observed local register-to-total-rate slope was negative for both. Every
write matched readback, every normal run restored all six original biases, and
an interrupted run verified the emergency restoration path. Detailed rates are
in `HARDWARE_AUDIT_2026-12-27.md`.

This first experiment used no lens and a covered sensor. Its rates are
dark/background activity, not an illuminated-scene response. Temperature was
not measured, and baseline drift may include dark-noise/thermal evolution,
electrical noise or a cover light leak. Rate changes were visible in the first
100 ms measurement bin, but that drift prevented a defensible settling-time or
PID-gain estimate. The physical sign is recorded as preliminary sensor-specific
evidence, not installed as a global default:
`MetavisionHardware` still requires the caller to supply evidence explicitly.
Production automatic writes must remain disabled until a stable dark/flat-field
repeat establishes settling, hysteresis, stability and safe gain.

## Required physical characterization

The capability snapshot and first sweep are recorded in the hardware audit.
Repeat `ebc_camera_bias_sweep` with stable dark/flat-field illumination and a
temperature measurement. Extend the hold at each point until rate stability is
quantified, use multiple small steps in both directions, and retain the output
as calibration evidence. Only the sign and range demonstrated for that physical
sensor, serial and configuration may be entered as verified capability.

Do not infer astronomical sensitivity from event-rate regulation. Optical
injection and field recordings are required to determine detection completeness
and photometric effects.

## Live operation

The Bias tab shows the live mode, hardware readback, and pointing inhibit.
Manual is the normal startup mode. Locked can also be selected directly in
the Bias tab or with `--bias-mode locked`. It freezes the current settings
and is available without a calibration. Load a serial-matched calibration with
`--bias-calibration FILE.json`. After loading, select Auto Tune or Auto Track
in the Bias tab or use `--bias-mode auto-tune|auto-track`. Auto Tune enters
Locked after the required number of in-band updates. The calibrated ranges
are intersected with the camera's recommended limits, and the starting ON
and OFF values must lie within that intersection. The driver serial, both
bias directions, range bounds and positive measured settling time are
required. Calibration input uses schema `EBC-bias-calibration-1`, with
`serial`, `settling_s`, and `directions` entries for `bias_diff_on` and
`bias_diff_off`. Each direction has `rate_slope_sign`, `min`, `max`, and
`evidence`. The optional `controller` object sets event-rate targets,
gains, deadband, the robust window, update interval, step and integral
limits, and coupling. `overload_target_eps` explicitly enables the
adaptive target for Auto Track.

The control worker samples pre-filter CD counts about every 100 ms. It
uses a stream heartbeat, explicit telescope-motion control, detector
notifications and a fast rate-burst veto. SDK bias I/O is serialized with
manual adjustments. Both contrast biases are read back after automatic
writes. On an unverified rollback, the controller returns to Manual.
Use Restore original contrast biases to leave automatic mode and restore
the starting values. Orderly shutdown restores contrast biases after an
automatic write and verifies readback. A disconnected USB device cannot be
restored until it is reachable again. The controller path does not write the
bandwidth, high-pass or refractory settings.

The covered-camera Manual verification compared all six hardware values
before and after acquisition. The simulated nonlinear sensor covers
reachable and unreachable targets, bursts, zero rate, disconnection, gain
changes, rejected writes and restoration.

## Diagnostics and deterministic readback

The PID Diagnostics window displays 30-second, five-minute and 30-minute
histories. The acquisition worker's bounded plot history is independent
of the complete iteration log. Gains can be changed as one revision from
that window. Closing or refreshing the window does not control the sampling
thread.

The application writes a new CSV log in `$XDG_STATE_HOME/EBCSyncCapture`
or `~/.local/state/EBCSyncCapture`. Use `--pid-log FILE.csv` for a
chosen unique location or `--pid-log FILE.jsonl` for JSON Lines. CSV
has searchable boundary columns and a quoted structured decision payload
in `record_json`. RAW and HDF5 observation metadata include the log
path. Keep the log with the recording when archiving it. The log contains
the configuration, device capabilities, segment, camera and monotonic
time, sample interval, configuration revision, complete decision, ordered
device I/O outcomes and observed readbacks. A restore has its own record.
`ebc_replay_bias_log FILE.csv` feeds the recorded hardware outcomes back
through the same native controller and checks each decision and applicable
readback.

In the deterministic test all 18 iterations replayed exactly, including
a gain revision, saturation, pointing inhibition and failed writes. On the
covered camera, 29 normal-UI and 24 delayed-UI iterations replayed exactly.
Median controller cadence was 100.1 and 100.2 ms, respectively. The UI
with the 200 ms injected delay cycled through all six tabs and showed the
PID diagnostics on the Bias tab. This measured the separation of control
and rendering in Manual mode. No live PID gain or optical sensitivity
was inferred from the camera run.

## Repeat covered-sensor sweep

Two bracketed sweeps used 2-unit offsets, two-second holds in 250 ms
bins and 1.3-second measurement windows. Both preserved the stream and
verified restoration of all six original zero biases. ON-sweep baselines
fell from 233,080 to 18,267 total events/s, so the ON-rate response alone
cannot give a stable local calibration. On the first OFF −2 step the total
rate reached 9,991,798 events/s and 99.3% of events were in one 16×9 grid
cell. The repeat OFF −2 step measured 16,682 events/s. The OFF +2
steps measured 13,919 and 11,758 events/s. The large spatial concentration,
baseline drift and poor repeatability leave settling and safe control gains
unverified. These measurements are specific to the covered setup.

## Temperature-logged repeatability check

The diagnostic can read an unmodified baseline and repeat a contrast sweep
with the opposite step order. For example:

```sh
ebc_camera_bias_sweep --bias bias_diff_on --baseline-only \
  --warmup-ms 8000 --settle-ms 6000 --settle-bin-ms 500 --measure-ms 6000

ebc_camera_bias_sweep --bias bias_diff_on --confirm-writes --offset 2 \
  --warmup-ms 12000 --settle-ms 2500 --settle-bin-ms 500 --measure-ms 2200

ebc_camera_bias_sweep --bias bias_diff_on --confirm-writes --offset 2 --upper-first \
  --warmup-ms 12000 --settle-ms 2500 --settle-bin-ms 500 --measure-ms 2200
```

The diagnostic logs camera serial, available SDK temperature and illumination
readback, both polarity rates, settling bins and spatial concentration. The
baseline mode issues no bias writes. A sweep restores changed settings and
checks readback for the full bias map.

Use `--center REGISTER` to bracket a different absolute operating point
while preserving the original settings at exit. With `--center 2 --offset 2`,
the requested settings are 0, 2 and 4, subject to the camera's recommended
range. A shifted sweep can qualify for live acceptance when both orders use
the same center and limits and the measured range includes the startup bias.

On IDS IMX636 serial 4108867923, four covered-sensor sweeps used this warmup
and measurement schedule for ON and OFF. The SDK reported 34–35 °C and zero
lux. The SDK's recommended bounds were −85 to +140 for ON and −35 to +190
for OFF. The trial explored only ±2 around zero. Every sweep verified all six original values, and a fresh camera open
read back the same six values. The warm-up baseline recorded about 1.09 MEv/s.
Step responses below are relative to the mean of the adjacent unchanged
measurements, using the rate of the polarity being adjusted.

| Register step | Measured response across four visits |
| --- | --- |
| ON −2 | −6.0% to +30.3%. Direction changed between visits. |
| ON +2 | −34.8% to −3.8%. The reduction varied substantially. |
| OFF −2 | 9.91–9.94 MEv/s total. One cell of the 16×9 grid contained 88.2–91.2% of events. |
| OFF +2 | −16.5% to +10.2%. Direction changed between visits. |

Unchanged total rates in the first ON sweep ranged from 0.65 to 1.21 MEv/s,
and several settling bins still differed materially from the following
measurement. The covered setup did not establish a repeatable local
response for both polarities or a defensible settling time. No calibration
was installed and the camera remained in Manual. Stable controlled
illumination is needed to qualify the physical response.

## Sweep evidence screening

Run `python3 offline/qualify_bias_sweeps.py LOG...` with a forward and
reverse sweep for each contrast polarity. It checks serial and original bias
identity, requested settings against readback, bracketed baseline drift,
repeatable response direction, late settling bins, spatial concentration
and complete restoration. It emits a JSON assessment without accessing the
camera or installing calibration.

The default screening heuristics require measured response and settling
agreement within the documented 10% tolerance rules and limit the busiest
grid cell to half the events. These settings are conservative for a
controlled flat-field scene and can be adjusted explicitly. A passing
assessment qualifies the measurement for live acceptance. The controller
still needs to demonstrate tracking within ±10% on reachable targets,
inhibit during pointing and transients, and restore the verified bias
map at shutdown.

The bounded offline rehearsal accepted stable synthetic evidence and
rejected inconsistent directions and failed restoration. The four earlier
covered-camera sweeps failed the screening, including sign changes,
unstable settling and concentrated OFF activity. No camera bias writes
were used for the rehearsal.

## Live calibration with the 105 mm lens

The connected IDS IMX636 (serial 4108867923) was tested with a defocused
105 mm lens in one indoor scene. The SDK illumination readback was 2 lux.
The passive baseline measured 1.65 MEv/s averaged over six seconds. The
bracketed sweeps used 12 seconds of warmup, 2.5 seconds of settling in
0.5-second bins and 2.2 seconds of measurement at each setting. Both step
orders were run for each polarity.

| Register settings | Response relative to the adjacent center samples |
| --- | --- |
| ON −2 and +2 around 0 | ON rate rose 14.6–17.8% at −2 and fell 12.3–13.0% at +2. Both orders passed. |
| OFF −2 and +2 around 0 | At −2, total rate reached 9.87–9.89 MEv/s and one of the 144 grid cells held 81.5–81.9% of events. Both orders failed spatial screening. |
| OFF 0 and +4 around +2 | OFF rate rose 14.2–18.5% at 0 and fell 15.5–19.0% at +4. The busiest grid cell held at most 0.8% of events. Both orders passed. |

The qualified slope was negative for both contrast biases. The bounded
live test calibration used ON [−2, +2] and OFF [0, +4]. The latest onset of
stable late settling bins was 1.503 seconds under the screening rule, so
the live fixture used 3.006 seconds before the next adjustment and stepped
by at most one unit. Each sweep confirmed the requested values and restored
all six original bias values. These bounds apply to this camera and
measured scene. Optical sensitivity remains a separate field test.

In the production app, Auto Tune targeted 1.27 MEv/s. It applied (+1, +1),
entered Locked after five in-band updates and made no further bias writes.
The median of its five in-band updates was 1.302 MEv/s. The Qt pointing
control inhibited 42 live iterations with zero write attempts. An
unreachable 0.46 MEv/s request reached the calibrated limit (+2, +4) near
1.05 MEv/s and was flagged as unreachable. Fresh camera opens reproduced the
original six readbacks after each test. Failed writes, rollback and
software protection against transient bursts remain covered by deterministic
tests. The test calibration was supplied explicitly to each test process.

The live fixture used `Kp=6`, `Ki=0.5`, `Kd=0` and one-second controller
updates. Under an injected science-worker stall, opt-in Auto Track stayed
within the reduced and recovered bands on the last three eligible updates
of each phase. See [performance validation](PERFORMANCE.md#live-adaptive-target)
for the stall settings and rate measurements. The production
`ebc_replay_bias_log` utility reproduced every logged controller decision.
