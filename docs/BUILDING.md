# Building EBCSyncCapture

## Supported and observed platforms

The pinned IDS uEye EVS plugin 4.6.2.2 uses the Metavision 4 ABI. The OpenEB
submodule is therefore pinned to tag 4.6.2. Do not update OpenEB independently of
the IDS plugin: a mismatched major ABI prevents camera discovery.

- Ubuntu 22.04 is the vendor target for the pinned IDS plugin and the current
  AppImage CI build environment.
- Ubuntu 24.04 passes Debug and Release builds and packaged replay. The
  isolated 24.04 userspace exercised the IDS camera on the development host
  kernel.
- The native Ubuntu 26.04.1 development desktop with GCC 15.2 has passed live
  IDS acquisition, recording and camera reopen. Use the available camera
  desktop for release qualification and record its configuration. See the
  [AppImage verification results](APPIMAGE.md#packaged-physical-camera-verification).

Run `scripts/setup_ubuntu.sh` explicitly to install build dependencies. The
default installs the GPSD client library headers for linking. Pass
`--with-gpsd` to install the daemon and its command-line clients. The script
leaves GPSD and NTP configuration files alone.

```sh
./scripts/setup_ubuntu.sh
git submodule update --init --recursive
```

## Offline Debug and Release builds

Install `g++`, `cmake`, `libhdf5-dev`, `hdf5-tools`,
`nlohmann-json3-dev`, `python3-dev` and `python3-venv` on a clean Ubuntu
system. Neither OpenEB nor Qt is needed for these builds. When OpenEB is
already checked out, CMake can also use its pinned bundled JSON headers.

```sh
python3 -m venv .venv
. .venv/bin/activate
python -m pip install -r offline/requirements.txt

for mode in Debug Release; do
  cmake -S . -B "build/$mode-offline" -DCMAKE_BUILD_TYPE="$mode" \
    -DEBC_BUILD_APP=OFF -DEBC_BUILD_CAMERA_TOOLS=OFF \
    -DPython_EXECUTABLE="$PWD/.venv/bin/python"
  cmake --build "build/$mode-offline" -j2
  ctest --test-dir "build/$mode-offline" --output-on-failure
done
```

GitHub Actions runs these tests for both configurations on Ubuntu 22.04 and
24.04 without installing the camera stack or GPSD service. The two full-disk
tests need private user and mount namespaces. CTest reports them as skipped
when those namespaces are disabled.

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
submodule. Set `EBC_BUILD_JOBS` to bound compiler parallelism. Set
`EBC_OPENEB_HDF5_DISABLED=ON` to build the SDK without the optional ECF
submodule. The application's scientific HDF5 writer uses the system HDF5
library independently. On Ubuntu 26.04 this stack remains outside IDS's supported platform;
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
Qt's normal shutdown path after five seconds. Add `--start-preview` to enable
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
paired host-monotonic/system-clock receipt for each decoded block. These
receipts measure callback arrival and include unknown USB/decoder latency.
The opt-in receiver epoch FIFO can supply independently identified PPS epochs
for GNSS UTC reconstruction. GPSD TPV reports are logged separately. See
[the timing guide](TIMING.md) for the input protocol and validation limits.
The shutdown summary reports detection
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
for mode in Debug Release; do
  cmake -S . -B "build/$mode" -DCMAKE_BUILD_TYPE="$mode" \
    -DCMAKE_PREFIX_PATH="$PWD/.local/metavision-4.6.2"
  cmake --build "build/$mode" --parallel 2
done
```

The desktop build uses Qt 6 Widgets and opens a single window with six views
and an integrated event preview. Choose a recording directory in Capture.
Start RAW and either HDF5 mode independently while the camera continues
streaming. Use Settings to save a launch mode and arm it at startup with
`--record-from-settings`. The same settings file and detection profile format
are used by the desktop and command line.

Configure with `-DEBC_BUILD_DESKTOP=OFF` to build the acquisition executable
without the Qt 6 frontend. The executable runs without a display. Some
OpenEB builds link OpenCV HighGUI, which can still load its own Qt 5 or GTK
runtime indirectly. The hardware-independent build above also omits OpenEB.
A desktop build can run with `--headless`, for example:

```sh
./build/Release/EBCSyncCapture --headless --continuous-hdf5 /observations/unique.h5
```

The camera and recording controls run on the observation control thread, which
is the Qt thread for desktop runs. Acquisition, preview generation, timing
inputs, detection, PID and disk I/O continue on their existing workers. The
preview worker publishes a single latest BGR frame. The Qt thread paints only
the latest available frame and caps repaint frequency independently of the
camera and the duration accumulated in each frame. Disabling preview leaves
the connection, recording status, timing quality and loss warnings visible.

See [AppImage packaging](APPIMAGE.md) for the Linux desktop distribution
prototype and host camera requirements.

The old `install.sh` entry point now installs dependencies only. It no longer
copies repository files into `/etc` or restarts services.

## Baseline verification before the Qt migration

| Ubuntu Base release | GCC | System CMake | OpenCV | GPSD headers | HDF5 | Zenity |
| --- | --- | --- | --- | --- | --- | --- |
| 22.04.5 | 11.4.0 | 3.22.1 | 4.5.4 | 3.22 | 1.10.7 | 3.42.1 |
| 24.04.5 | 13.3.0 | 3.28.3 | 4.6.0 | 3.25 | 1.10.10 | 4.0.1 |

Fresh isolated worktrees built the pinned OpenEB SDK and linked the full
NanoGUI application and camera tools in Debug and Release on each platform.
Runtime library resolution and CLI loading passed in all four builds.
The isolated SDK builds disabled the optional native HDF5/ECF module.
The custom HDF5 read/write tests ran in both configurations on both releases.
The two ENOSPC tests skipped in these isolated environments because nested
mount namespaces were unavailable. They ran on the development host.

The IDS 4.6.2.2 plugin's shared dependencies resolved in both build
environments. Those builds predate the [isolated userspace USB checks](APPIMAGE.md#packaged-physical-camera-verification).
The native Ubuntu 26.04 camera configuration is recorded in the
[hardware audit](HARDWARE_AUDIT_2026-12-27.md).
