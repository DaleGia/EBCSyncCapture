#!/bin/sh
set -eu

with_gpsd=0
assume_yes=
for argument do
    case "$argument" in
        --with-gpsd) with_gpsd=1 ;;
        --yes) assume_yes=--yes ;;
        *) echo "usage: $0 [--with-gpsd] [--yes]" >&2; exit 2 ;;
    esac
done

. /etc/os-release
case "${VERSION_ID:-}" in
    22.04|24.04) ;;
    *) echo "warning: Ubuntu ${VERSION_ID:-unknown} is not a validated camera target" >&2 ;;
esac

packages="
    build-essential cmake ninja-build pkg-config git curl ca-certificates
    libopencv-dev libusb-1.0-0-dev
    libboost-program-options-dev libboost-filesystem-dev libboost-timer-dev
    libboost-chrono-dev libboost-thread-dev
    libprotobuf-dev protobuf-compiler libhdf5-dev hdf5-tools nlohmann-json3-dev
    qt6-base-dev libgl-dev
    libgps-dev
    python3 python3-dev python3-venv
"

sudo apt-get update
# shellcheck disable=SC2086
sudo apt-get install ${assume_yes:+$assume_yes} --no-install-recommends $packages
if [ "$with_gpsd" -eq 1 ]; then
    # shellcheck disable=SC2086
    sudo apt-get install ${assume_yes:+$assume_yes} --no-install-recommends gpsd gpsd-clients
    echo "Build dependencies and optional GPSD packages installed."
else
    echo "Build dependencies installed. GPSD packages and service configuration were left alone."
fi
