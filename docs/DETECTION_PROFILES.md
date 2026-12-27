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
active profile. The processing worker calls `activate_at(segment, bin)` only at
an agreed bin boundary. Activation assigns a monotonically increasing runtime
revision and returns previous/current resolved profiles, segment, bin, and
canonical resolved JSON. The caller must append that change to the scientific
recording's filter-configuration history before processing the new bin.

This separation is intentional: GUI editing, disk I/O, and JSON parsing do not
run in the acquisition callback and cannot partially change an in-flight bin.
Activation rejects backwards segments and non-advancing bins in one segment.

## Tests and remaining GUI work

`tests/detection_profile_test.cpp` covers all defaults, exact save/load,
identical replay candidates, Save As collision, explicit overwrite, duplicate,
custom deletion, built-in deletion refusal, unsupported version, unknown
fields, insufficient history, preservation of last-known-good state, and
revisioned boundary activation.

The GUI still needs profile browsing/editing, friendly field-level error
display, import/export dialogs, and persistence of the selected profile. The
scientific writer already has revisioned filter-configuration storage, but the
live processing worker must connect the `Activation` record to it.
