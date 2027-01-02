# Linux AppImage prototype

The reproducible CI build currently uses Ubuntu 22.04 x86-64 and pinned
OpenEB 4.6.2. Use the same toolchain to reproduce the packaged binary.
Physical-camera qualification for a release uses the available observation
desktop. Record its exact OS release, architecture, camera, plugin version,
and execution mode. The IDS 4.6.2.2 vendor target is Ubuntu 22.04. CI replay,
isolated userspaces, and native camera tests each establish compatibility
for their tested configuration.

## Build and package

Use the dependency and OpenEB steps in [Building EBCSyncCapture](BUILDING.md).
The prototype can be built without OpenEB's optional native HDF5 codec.
EBCSyncCapture's custom scientific HDF5 recording uses its own HDF5 library.

```sh
EBC_OPENEB_HDF5_DISABLED=ON ./scripts/build_openeb.sh
sdk="$PWD/.local/metavision-4.6.2"
cmake -S . -B build/appimage -DCMAKE_BUILD_TYPE=Release \
  -DEBC_BUILD_CAMERA_TOOLS=OFF -DEBC_BUILD_OFFLINE=OFF -DBUILD_TESTING=OFF \
  -DCMAKE_PREFIX_PATH="$sdk"
cmake --build build/appimage --target EBCSyncCapture --parallel 2
```

Download [appimagetool release 1.9.1](https://github.com/AppImage/appimagetool/releases/tag/1.9.1)
as `build/appimage/appimagetool-x86_64.AppImage` and verify its SHA-256 is
`ed4ce84f0d9caff66f50bcca6ff6f35aae54ce8135408b3fa33abfc3cb384eb0`.
The embedded type 2 runtime is built from pinned source on Ubuntu 22.04.
Install the packaging dependencies and build it into a new directory.

```sh
sudo apt-get install file squashfs-tools gcc binutils make libc6-dev patch meson \
  ninja-build autoconf automake libtool pkg-config libzstd-dev zlib1g-dev xz-utils
chmod +x build/appimage/appimagetool-x86_64.AppImage
./scripts/build_appimage_runtime.sh build/appimage/runtime
./scripts/package_appimage.sh build/appimage/EBCSyncCapture "$sdk" \
  "$(qmake6 -query QT_INSTALL_PLUGINS)" build/appimage/appimagetool-x86_64.AppImage \
  build/appimage/runtime/runtime-x86_64 build/EBCSyncCapture-x86_64.AppImage
```

The script creates a fresh AppDir, checks each ELF dependency, and uses the
provided type 2 runtime without a download at packaging time. The generated
image contains a runtime inventory under
`usr/share/ebcsynccapture/runtime-inventory.txt`. Keep the source revision,
compiler and package versions, appimagetool version, and runtime checksum
with each build. `SOURCE_DATE_EPOCH` sets the image filesystem timestamp and
defaults to the source commit time.

## Continuous integration

The [AppImage validation workflow](../.github/workflows/appimage-validation.yml)
builds on an Ubuntu 22.04 GitHub runner and tests the same image under Xvfb on
Ubuntu 22.04 and 24.04. The smoke test checks that Qt loads the XCB plugin,
paints preview frames, closes cleanly, and finalizes all 9,600 replay events
with exact source indices, timestamps, coordinates and polarities. The build
artifact includes a SHA-256 checksum, the source and SDK revisions, a package
version manifest, the ELF dependency inventory, and available license notices.
The workflow can also be run manually from GitHub Actions.

## Included libraries and host dependencies

| Component | Source |
| --- | --- |
| Application and Qt 6 Core/Gui/Widgets runtime | Image |
| Qt XCB and offscreen platform plugins and their dependency closure | Image |
| OpenEB 4.6.2 SDK/HAL and Prophesee RAW decoder | Image |
| OpenCV, scientific HDF5, GPSD client and ordinary dynamic dependencies | Image |
| Loader, glibc, GCC and C++ runtimes, GL/EGL/GLX and graphics drivers | Host |
| IDS uEye EVS plugin and any of its vendor runtime libraries | Host |
| Camera USB permissions and udev rules, GPSD service and PPS wiring | Host |

Use a normal Ubuntu desktop session with X11 or XWayland. The prototype
defaults to Qt's XCB platform. A minimal Ubuntu Base runtime can install the
host graphics libraries with
`apt install libstdc++6 libgl1 libegl1 libglx0 libopengl0 libgbm1 libdrm2 fontconfig fonts-dejavu-core`.
The type 2 runtime can use FUSE when available or extraction with
`APPIMAGE_EXTRACT_AND_RUN=1`.

For IDS acquisition, follow
[the local vendor plugin setup](BUILDING.md#camera-stack-and-headless-diagnostics)
and export the directory containing the authorized plugin as
`MV_HAL_PLUGIN_PATH`. The launcher appends its bundled OpenEB decoder to that
search path. Provision the USB permissions and any receiver daemon separately
on the host. Use the [timing guide](TIMING.md) to configure pulse-specific
epoch input where available.

## Runtime verification

Verify startup and clean close with a bounded RAW replay. The replay opens the
Qt window, renders frames, and writes a continuous HDF5 fixture. Paths must
be new for each run.

```sh
APPIMAGE_EXTRACT_AND_RUN=1 QT_QPA_PLATFORM=offscreen \
  ./build/EBCSyncCapture-x86_64.AppImage --validation-replay fixture.raw \
  --validation-ui-delay-ms 200 --auto-exit-ms 3000 \
  --continuous-hdf5 replay.h5 --pid-log replay.jsonl
```

The [replay validation](../offline/validate_hdf5_rearm.py) generates a suitable
fixture and checks exact event and timing parity. For a physical smoke test on
an idle camera, use `--start-preview --auto-exit-ms 5000` instead of the replay
arguments, confirm that the camera appears in Capture, and verify that it can
be opened again after exit.

## Prototype verification

The 106 MiB image was built on Ubuntu Base 22.04.5 x86-64 with GCC 11.4,
Qt 6.2.4 and OpenEB 4.6.2. It launched and shut down via extraction on
isolated Ubuntu Base 22.04.5 and 24.04.5 runtimes. Both Qt sessions painted
replay frames with a 200 ms rendering delay and finalized 9,600 exact
full-sensor events. Source indices, event tuples, timing tables and all 47
simulated PID decisions matched across both outputs.

## Packaged physical-camera verification

The AppImage from [CI run 52845313325](https://github.com/DaleGia/EBCSyncCapture/actions/runs/52845313325)
was checked against its SHA-256 manifest and opened the covered IDS
UE-39B0XCP IMX636, serial `4108867923`, with firmware readback `3.10.255`
and EVT3 encoding. The host was Ubuntu 26.04.1 with kernel
`7.0.0-48-generic` and XWayland. The Ubuntu 22.04.5 and 24.04.5 checks
used isolated userspaces with the camera's USB node, the host display and
the separate IDS 4.6.2.2 plugin. Those checks share the host kernel and
USB permissions.

| Check | Result |
| --- | --- |
| Native host preview and reopen | Qt loaded XCB, the preview worker accepted 977,554 events, and the app exited cleanly. |
| Native host recording with 0 and 200 ms UI delays | 1,942,195 event tuples and source indices matched independent simultaneous RAW replay. Median PID cadence was 100.2 ms in both tests with no bias writes. |
| Ubuntu 22.04.5 userspace | Four HDF5 rearm files matched simultaneous RAW. Separately, four distinct RAW rotations matched 1,335,259 HDF5 events at their original source indices in one timing segment. |
| Ubuntu 24.04.5 userspace | Four distinct RAW rotations matched 1,292,203 HDF5 events at their original source indices in one timing segment. Alternating continuous and triggered HDF5 rearmed and matched simultaneous RAW with both UI delays. |
| Injected transport fault | Both interrupted files stayed incomplete. The Ubuntu 22.04.5 userspace reopened the same camera in timing segment 1 and verified 338,272 recovered event tuples against simultaneous RAW. |
| Simulated PPS on the host | Lock, holdover and return to lock were visible with preview disabled. |

Repeat testing on Ubuntu 24.04.5 reproduced one triggered recording with zero
candidates and zero indexed events under the original narrow test profile.
The other three captures in that run had strictly increasing indices. A
separate transport fixture with 4-pixel radii and an 8 ms support lookback
exercised four populated captures at each UI delay. These settings are for
storage verification on the covered scene.

The final device reopen returned the same six bias values, encoding and
trigger-input state as the initial readback. The local Qt Release build
passed a [physical cable interruption](RECORDING_SESSIONS.md). AppImage
release-candidate validation on the available camera desktop and public
distribution are tracked in
[#21](https://github.com/DaleGia/EBCSyncCapture/issues/21).

## Release preparation

CI builds in a clean Ubuntu 22.04 container so that the artifact uses
libraries from the Ubuntu archive. It packages the same compiled input twice
into fresh staging trees and compares the resulting AppImages byte for byte. The two hashes are in
`reproducibility.txt`. This tests reproducibility of packaging with pinned
inputs and tools on one runner. Independent rebuilds of the binaries and
libraries need their own reproducibility checks.

The release-preparation artifact includes source archives for EBCSyncCapture,
OpenEB, the type 2 runtime, libfuse and squashfuse. The Jammy build uses
the upstream runtime revision, versions and libfuse compatibility patch.
It links against Jammy glibc, the GCC runtime, zlib and zstd. The runtime
artifact includes its link map, relinkable runtime object, compile recipe
in the EBCSyncCapture source archive, and license notices. The workflow
collects the exact Ubuntu source packages listed by the linker and the
AppDir ELF inventory using signed Ubuntu APT indexes. The collection
check fails if any exact source version is missing and the diagnostic
artifact records the gaps. [Ubuntu APT exact source retrieval](https://manpages.ubuntu.com/manpages/jammy/man8/apt-get.8.html)

The packaged replay tests exercise the XCB desktop through extraction.
Qualify the versioned release candidate on the available physical camera
desktop with the separately installed IDS plugin. Exercise preview,
repeated recording, shutdown, reopen and recovery. Keep the results with
the checksum and source bundle for [issue #21](https://github.com/DaleGia/EBCSyncCapture/issues/21).

## Distribution review

The project is GPLv3, OpenEB supplies its Apache 2.0 license, and the open-source
Qt base modules are available under LGPLv3 or GPL terms. The staging script
copies the project and SDK license files and available Ubuntu package notices.
For a public binary release, review the inventory against the actual packages
and publish the applicable notices and corresponding source. The tested
prototype is intended for engineering validation.

The IDS archive supplies third-party notices. Redistribution permission for the
vendor plugin has not been established, so it stays a separate vendor install.
[Qt licensing](https://doc.qt.io/qt-6/licensing.html) and the
[AppImage packaging guide](https://docs.appimage.org/packaging-guide/manual.html)
describe the respective distribution mechanisms.
