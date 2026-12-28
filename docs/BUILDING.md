# Building EBCSyncCapture

## Supported and observed platforms

The pinned IDS uEye EVS plugin 4.6.2.2 uses the Metavision 4 ABI. The OpenEB
submodule is therefore pinned to tag 4.6.2. Do not update OpenEB independently of
the IDS plugin: a mismatched major ABI prevents camera discovery.

- Ubuntu 22.04 is the vendor target for the pinned IDS plugin.
- Ubuntu 24.04 must be checked separately and is not yet hardware-validated here.
- The current development host is Ubuntu 26.04.1 with GCC 15.2. This combination
  is outside the vendor-tested target and remains a compatibility experiment.

Run `scripts/setup_ubuntu.sh` explicitly to install build dependencies. Pass
`--with-gpsd` only when this computer should run the GPSD daemon. The script does
not edit daemon configuration or install NTP configuration.

```sh
./scripts/setup_ubuntu.sh
git submodule update --init --recursive
```

## Offline Debug and Release builds

```sh
python3 -m venv .venv
. .venv/bin/activate
python -m pip install -r offline/requirements.txt

for mode in Debug Release; do
  cmake -S . -B "build/$mode-offline" -DCMAKE_BUILD_TYPE="$mode" \
    -DEBC_BUILD_APP=OFF -DEBC_BUILD_CAMERA_TOOLS=OFF
  cmake --build "build/$mode-offline" -j2
  ctest --test-dir "build/$mode-offline" --output-on-failure
done
```

## Camera stack and headless diagnostics

Build OpenEB locally and unpack the matching IDS plugin without changing system
library paths:

```sh
./scripts/build_openeb.sh
./scripts/install_ueye_evs_local.sh

mv_prefix="$PWD/.local/metavision-4.6.2"
ids_prefix="$PWD/.local/ueye-evs-4.6.2.2"
export LD_LIBRARY_PATH="$mv_prefix/lib:${LD_LIBRARY_PATH:-}"
export MV_HAL_PLUGIN_PATH="$ids_prefix/lib/ids/ueye_evs/hal/plugins"

cmake -S . -B build/camera -DCMAKE_BUILD_TYPE=Release \
  -DEBC_BUILD_APP=OFF -DEBC_BUILD_OFFLINE=OFF \
  -DCMAKE_PREFIX_PATH="$mv_prefix"
cmake --build build/camera -j2
./build/camera/ebc_camera_info
./build/camera/ebc_camera_info --cycles 100 --stream-ms 250

recording_test_dir=$(mktemp -d)
./build/camera/ebc_camera_recording_test "$recording_test_dir" \
  --cycles 10 --record-ms 250 --gap-ms 50

# This command changes camera biases. Read the safety notes below first.
./build/camera/ebc_camera_bias_sweep --bias bias_diff_on \
  --offset 10 --settle-ms 500 --settle-bin-ms 100 --measure-ms 1000 \
  --confirm-writes
```

The OpenEB build uses a small compatibility header for GCC 15/Boost 1.90 and
disables OpenEB's system-wide udev-rule install. It does not modify the pinned
submodule. On Ubuntu 26.04 this stack remains outside IDS's supported platform;
the 2026-12-27 hardware audit nevertheless built and streamed successfully.

The diagnostic links directly to Metavision HAL so capability and lifecycle
checks do not pull in GUI/OpenCV runtime dependencies. It is read-only unless
`--cycles` is supplied. Cycling starts and stops event streaming, but never
writes a bias or changes trigger enable state.
It reports the serial, firmware, encoding, geometry, available bias ranges and
trigger channels. Cycle output exposes whether decoded camera timestamps reset.

`ebc_camera_bias_sweep` is deliberately write-gated: without
`--confirm-writes` it prints the original settings and exits without calling a
setter. It accepts only `bias_diff_on` or `bias_diff_off`, clamps the experiment
to the camera-reported recommended range, keeps one stream active, verifies
every write/readback, and restores and verifies every original camera bias.
SIGINT/SIGTERM and exception exits use a best-effort restoration guard. The
output includes unfiltered ON/OFF/total rates, active pixels, a 16x9 spatial
concentration statistic, and short settling bins. Use measured-temperature
covered/dark conditions or stable controlled flat-field illumination,
keep the terminal output as calibration evidence, and always confirm the final
readbacks with `ebc_camera_info`. A rate response is not an optical sensitivity
calibration.

`ebc_camera_recording_test` is intentionally separate because it writes RAW
data. It keeps one live stream active while repeatedly starting and stopping
the writer, refuses to overwrite any existing cycle file, then reopens every
file with RAW timestamp shifting disabled. The test fails unless replay
recovers the exact live CD event count and first/last camera timestamps for
each recording. Use a temporary directory with adequate free space; a bright
or moving scene can produce substantially more data than the audit run.

For a bounded live GUI smoke test, `EBCSyncCapture --auto-exit-ms 5000` uses
NanoGUI's normal leave path after five seconds. Add `--start-preview` to enable
preview immediately and exercise the preview worker without UI interaction.
Add `--start-detection` to run the default night timestamp-surface detector and
exact full-sensor triggered-window coordinator on the science worker. Add
`--scientific-hdf5 UNIQUE_OUTPUT.h5` to enable detection and publish completed
trigger windows through the bounded asynchronous scientific writer. The path
must not already exist; its `.partial` sibling must not exist either. The final
name appears only after every timing segment is closed and the writer has
flushed and synchronised a complete file. Upstream queue, ring, processing, or
writer loss instead leaves an explicitly incomplete `.partial` file.

Use `--continuous-hdf5 UNIQUE_OUTPUT.h5` instead when every decoded original
event must be stored continuously. This mode does not enable detection by
itself; combine it with `--start-detection` when candidate and trigger-window
metadata are also required. In that combination, window rows reference the
already stored source-index ranges and do not duplicate event payloads.
`--scientific-hdf5` and `--continuous-hdf5` are mutually exclusive.

The live HDF5 path records camera identity and detection configuration at open,
ordered segment boundaries, candidates, full-sensor unfiltered windows, and a
sparse paired host-monotonic/system-clock callback receipt approximately every
100 ms. These host receipts measure callback arrival, include unknown
USB/decoder latency and clock-synchronisation uncertainty, and are not
GNSS-synchronised UTC. Time-valid GPSD TPV reports are logged separately and are never
implicitly treated as PPS epochs. Explicit PPS epoch association is not yet
connected to this path, and the stored observation metadata says so. The shutdown summary reports detection
candidates, windows, original events selected, incomplete windows, writer queue
pressure, finalisation state, and all known software rejection counts.
The diagnostic limit is one hour. Normal observing runs omit the auto-exit
option and continue until the user closes the application.

For a bounded native-RAW integration run, add
`--raw-recording-root EXISTING_DIRECTORY`. Recording starts only after the
continuous stream and callbacks are ready, uses the normal atomic observation
session, and stops and finalizes through the ordinary shutdown path. Existing
observations are never overwritten.
It can be combined with `--continuous-hdf5` to obtain simultaneous independent
native RAW and scientific HDF5 outputs from the same continuous stream.

The IDS udev rule and membership in `ueye-evs-users` are still system-level
requirements. Review the vendor rule before installing it. A logout/login or
replug is required after changing group membership. This repository deliberately
does not install the rule automatically.

## Full GUI build

With the local Metavision environment active and GPSD/OpenCV development packages
installed:

```sh
cmake -S . -B build/Release -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_PREFIX_PATH="$PWD/.local/metavision-4.6.2"
cmake --build build/Release -j2
```

The old `install.sh` entry point now installs dependencies only. It no longer
copies repository files into `/etc` or restarts services.
