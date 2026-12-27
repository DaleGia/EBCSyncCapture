#!/bin/sh
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
source_dir="$root/openeb"
build_dir="$root/build/openeb-4.6.2"
prefix="$root/.local/metavision-4.6.2"

if [ ! -f "$source_dir/CMakeLists.txt" ]; then
    echo "OpenEB submodule missing; run git submodule update --init --recursive" >&2
    exit 1
fi
if [ "$(git -C "$source_dir" rev-parse HEAD)" != "53b3618935f90dcc0f64993ccbb79514384404b0" ]; then
    echo "OpenEB is not at the pinned 4.6.2 commit" >&2
    exit 1
fi

cmake -S "$source_dir" -B "$build_dir" -DCMAKE_BUILD_TYPE=Release \
    -DBUILD_TESTING=OFF -DCOMPILE_PYTHON3_BINDINGS=OFF \
    -DCMAKE_INSTALL_PREFIX="$prefix"
cmake --build "$build_dir" -j"$(nproc)"
cmake --install "$build_dir"

echo "OpenEB installed under $prefix"
