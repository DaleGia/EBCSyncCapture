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
live overload monitor awaits the calibrated live Auto Track connection.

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
