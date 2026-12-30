# EBCSyncCapture

EBCSyncCapture is a C++17 event-camera acquisition application for lunar impact
flash and meteor observations. The production camera application is under active
integration. The `offline/` targets are testable reference implementations; they
are not yet a substitute for live RAW acquisition.

Scientific recordings must always retain the original full-sensor event stream
for selected time intervals. Detection filters may select intervals, but must
never replace, crop, deduplicate, or polarity-filter the recorded events.

The desktop uses Qt 6 Widgets. The acquisition executable also runs headless.
Start with [the build guide](docs/BUILDING.md),
[the AppImage prototype](docs/APPIMAGE.md), and [the PR 19 handoff](offline/HANDOFF.md). Hardware observations from the current
development machine are recorded in
[the hardware audit](docs/HARDWARE_AUDIT_2026-12-27.md).
The timestamp domains, PPS association rules and current validation limits are
documented in [the timing architecture](docs/TIMING.md).
The immutable event-block, bounded-queue and unfiltered-history guarantees are
described in [the acquisition pipeline](docs/ACQUISITION_PIPELINE.md).
Performance, loss and recording-health labels are defined in
[the integrity semantics](docs/PERFORMANCE_INTEGRITY.md).
RAW/HDF5 directory publication and incomplete-output recovery are documented in
[the recording session lifecycle](docs/RECORDING_SESSIONS.md).
The compact event layout, clock tables and reader contract for the native
scientific HDF5 candidate are documented in
[the scientific HDF5 format](docs/SCIENTIFIC_HDF5.md).
Exact half-open bin selection, overlap merging and full-sensor event recovery
are documented in
[the triggered recording contract](docs/TRIGGERED_RECORDING.md).
Stationary multi-timescale ON/OFF confirmation and its real-data validation
limits are documented in
[the lunar flash detection contract](docs/LUNAR_FLASH_DETECTION.md).
Bounded constant-velocity association and full-sensor recording-extension
semantics are documented in
[the meteor tracking contract](docs/METEOR_TRACKING.md).
RAW decoder policy, pacing, callback-boundary comparison and deterministic
fault injection are documented in
[the replay and fault guide](docs/REPLAY_AND_FAULTS.md).
Observation startup, storage sizing, readback and open physical checks are
covered in [the field validation guide](docs/FIELD_VALIDATION.md).

## Hardware-independent build

```sh
python3 -m venv .venv
. .venv/bin/activate
python -m pip install -r offline/requirements.txt
cmake -S . -B build/offline -DCMAKE_BUILD_TYPE=Release \
  -DEBC_BUILD_APP=OFF -DEBC_BUILD_CAMERA_TOOLS=OFF
cmake --build build/offline -j2
ctest --test-dir build/offline --output-on-failure
```

No setup script in this repository overwrites GPSD, NTP, udev, or other system
configuration automatically.
