#!/bin/sh
set -eu
cd "$(dirname "$0")"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
export MPLBACKEND=Agg
export PYTHONDONTWRITEBYTECODE=1
for mode in Release Debug
do
  build="$work/$mode"
  cmake -S .. -B "$build" -DCMAKE_BUILD_TYPE="$mode"
  cmake --build "$build" -j2
  ctest --test-dir "$build" --output-on-failure
done
export PYTHONPATH="$work/Release"
python3 dashboard.py "$work/Release/native/ebc_stream" "$work/demo.h5" --frames 40
