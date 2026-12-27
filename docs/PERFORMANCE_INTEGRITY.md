# Performance and integrity semantics

The performance monitor combines stage timestamps, queue state, retained
history and integrity counters. It is designed to make overload visible without
claiming facts the camera transport cannot supply.

## Rates and lag

Incoming, processed and written event rates are calculated from monotonic-clock
counter windows. Camera-time processing and recording lag is calculated only
when the newest received and downstream samples belong to the same timing
segment:

```text
lag_us = max(0, newest_received_camera_us - newest_downstream_camera_us)
```

Lag is unavailable across a reset/segment boundary. Queue age is tracked
separately using the oldest block's monotonic receipt time, so equal camera
timestamps do not conceal a backlog.

An expected stream with no recent received sample is a stream stall. A detector
is idle only when it has exactly caught up in segment, camera timestamp and
event count and all monitored queues are empty. These states are intentionally
different.

## Warning levels

The default advisory/warning/critical boundaries are 50/250/1000 ms of lag or
queue age and 50/75/90 percent queue occupancy. The worst signal wins. A
threatened pre-trigger history, stream stall, writer failure, measured software
event loss or reported transport loss is immediately critical. Escalation is
immediate; recovery requires consecutive healthy samples to prevent display and
policy oscillation.

## Loss and recording integrity

Transport loss has three states:

- `Unknown`: the camera/driver exposes no usable counter;
- `NoneReported`: an available counter explicitly reports zero;
- `LossReported`: an available counter is non-zero.

The UI must not render `Unknown` as zero. A recording with a healthy software
path but unknown transport loss has the explicit integrity state
`HealthySoftwarePathTransportUnknown`, not `Healthy`. Writer failure, measured
software event loss or reported transport loss makes integrity `Failed`.

## Current validation and remaining work

Deterministic tests cover 10 MEv/s rate calculation, same-segment lag,
cross-segment invalidation, queue age/fill, warning hysteresis, stream stalls,
detector idle, unknown/zero/nonzero transport counters, history depletion,
software drops and writer failures.

Live CPU/RAM/disk telemetry, disk-duration estimates, GUI presentation and
overload actions (preview shedding, optional diagnostic suspension and policy
transition logging) are not yet integrated. Those items remain open under
roadmap issue #8.
