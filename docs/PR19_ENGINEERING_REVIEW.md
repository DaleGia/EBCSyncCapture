# Independent engineering review of PR 19 and the legacy live application

Date: 2026-12-27

PR 19 contains useful deterministic reference implementations, but it is not a
production acquisition pipeline. The following findings drive the integration
order.

## Critical findings

1. The live application targeted the removed `MetavisionSDK::stream` component.
   The IDS uEye EVS 4.6.2.2 plugin links to the Metavision 4 ABI, whose camera API
   is in `MetavisionSDK::driver`. The old checkout could not be reproduced from a
   clean clone because `openeb` was named in `.gitmodules` but had no gitlink.
2. Camera state is represented by unrelated booleans. Recording from idle does
   not start acquisition, a failed start is overwritten with a success flag, and
   preview-off does not describe whether the camera stream is still running.
   Rendering and image threads are not joined; GUI widgets are modified from
   SDK/GPSD callback threads; NanoGUI shutdown is called more than once.
3. Two independent `GNSS` objects connect to GPSD. Their fields are read and
   written without synchronization. `seconds + nanoseconds` is dimensionally
   wrong, and the old PPS code latches whichever GNSS update happens after an
   edge without proving that the UTC epoch belongs to that edge. It therefore
   can display plausible but false absolute time.
4. Legacy recording names have one-second resolution. An existing directory is
   reported but accepted, while the SDK recorder can overwrite the RAW file.
   Trigger rows are associated with a mutable path rather than an owned recording
   session.

## PR 19 limitations and bugs

- The Python and native writers implement two incompatible schemas. Neither is
  yet the versioned production schema in roadmap issue #6.
- The native writer previously set its completion marker before `H5Fclose` and
  exposed the final filename even after an upstream failure. It now writes a
  `.partial` file and publishes a completed recording with an atomic no-overwrite
  hard link only after a successful close.
- Native processing supports one camera segment per process, fixed 1280 × 720
  geometry, a fixed five-pixel candidate radius, and no RAW decoder. Its bounded
  channels block producers, which is appropriate for replay but not for a USB
  acquisition callback.
- Ring budgets are event counts, not total resident bytes. Pinned blocks, queue
  references, HDF5 index vectors and allocator overhead are not covered by one
  observation-wide memory limit.
- `offline/native/timing.py` only accepts caller-supplied PPS/UTC associations.
  Its uncertainty is an assumed error budget, not a confidence interval or an
  optical timing validation. Host receipt estimates include unknown USB and
  scheduling latency.
- The native adaptive threshold assumes uniform spatial and polarity statistics.
  Existing experiments show that it can reject real low-count flashes, so it
  must remain opt-in and uncalibrated.
- The timestamp-surface implementation is a useful fast reference and matches
  the brute-force test, but clustering and tracking remain simplified. The
  tracker uses greedy association and can exchange identities at crossings.
- Synthetic recovery figures do not establish on-sky completeness, false-alarm
  rate, limiting magnitude, photometry, or absolute latency.

## Changes started from this review

- Reproducible root Debug/Release builds and CI now include all offline tests.
- OpenEB and the IDS plugin are pinned to compatible 4.6 versions.
- A headless read-only camera capability and timestamp-cycle probe was added.
- A tested acquisition lifecycle state machine makes stream, preview and
  recording transitions explicit and passes 100 mock recording cycles.
- A C++ timing model now provides integer UTC conversion, independent PPS jitter,
  duplicate/missing pulse accounting, explicit epoch association with ambiguity
  rejection, drift/holdover estimation, reset segments and host-step detection.

Outstanding live integration and physical validation remain open; no roadmap
issue should be closed from these tests alone.
