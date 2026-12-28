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
is recorded separately from the observer's requested target.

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
IMX636, despite the initial IMX646 description. Camera access and streaming are
now working for the acquisition user, and the current values plus manufacturer
recommended/allowed ranges have been read. No controlled bias write has yet
been made, so live direction, latency, settling, stability and safe tuning gain
remain unestablished. Automatic writes must remain disabled.

## Required physical characterization

The capability snapshot from `ebc_camera_info` is recorded in the hardware
audit. Before characterization, capture a fresh original-bias snapshot and
install an exception-safe restoration guard. With stable dark/sky illumination,
vary one contrast bias at a time by small steps strictly inside its recommended
range, restore after each sweep, and record unfiltered ON/OFF rates, spatial
distribution, write/readback, response latency, settling time, temperature,
and inhibition state. Repeat in both directions to expose hysteresis. Only the
sign and range demonstrated for that physical sensor and configuration may be
entered as verified capability.

Do not infer astronomical sensitivity from event-rate regulation. Optical
injection and field recordings are required to determine detection completeness
and photometric effects.
