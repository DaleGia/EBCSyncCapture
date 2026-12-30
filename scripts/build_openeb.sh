#!/bin/sh
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
source_dir="$root/openeb"
build_dir="$root/build/openeb-4.6.2"
prefix="$root/.local/metavision-4.6.2"
compat_header="$root/cmake/openeb_4_6_compat.hpp"
jobs=${EBC_BUILD_JOBS:-$(nproc)}
if [ -n "${EBC_OPENEB_HDF5_DISABLED:-}" ]; then
    set -- "-DHDF5_DISABLED=$EBC_OPENEB_HDF5_DISABLED"
else
    set --
fi

if [ ! -f "$source_dir/CMakeLists.txt" ]; then
    echo "OpenEB submodule missing; run git submodule update --init --recursive" >&2
    exit 1
fi
if [ "$(git -C "$source_dir" rev-parse HEAD)" != "53b3618935f90dcc0f64993ccbb79514384404b0" ]; then
    echo "OpenEB is not at the pinned 4.6.2 commit" >&2
    exit 1
fi

cmake -S "$source_dir" -B "$build_dir" -DCMAKE_BUILD_TYPE=Release \
    -DBUILD_TESTING=OFF -DBUILD_SAMPLES=OFF \
    -DCOMPILE_PYTHON3_BINDINGS=OFF -DUDEV_RULES_SYSTEM_INSTALL=OFF \
    "$@" \
    -DMETAVISION_SELECTED_MODULES="base;core;driver;ui" \
    -DCMAKE_CXX_FLAGS="${CXXFLAGS:-} -include $compat_header" \
    -DCMAKE_INSTALL_PREFIX="$prefix"
cmake --build "$build_dir" --parallel "$jobs"
cmake --install "$build_dir"

echo "OpenEB installed under $prefix"
