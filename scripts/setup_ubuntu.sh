#!/bin/sh
set -eu

with_gpsd=0
if [ "${1:-}" = "--with-gpsd" ]; then
    with_gpsd=1
elif [ "$#" -ne 0 ]; then
    echo "usage: $0 [--with-gpsd]" >&2
    exit 2
fi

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
    libglew-dev libglfw3-dev libcanberra-gtk-module
    libxrandr-dev libxinerama-dev libxcursor-dev libxi-dev libxext-dev libxxf86vm-dev libgl1-mesa-dev
    libgps-dev zenity
    python3 python3-dev python3-venv
"

sudo apt-get update
# shellcheck disable=SC2086
sudo apt-get install --no-install-recommends $packages
if [ "$with_gpsd" -eq 1 ]; then
    sudo apt-get install --no-install-recommends gpsd gpsd-clients
    echo "Build dependencies and optional GPSD packages installed."
else
    echo "Build dependencies installed. GPSD packages and service configuration were left alone."
fi
