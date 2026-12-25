#!/bin/sh
set -eu
cd "$(dirname "$0")"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
export MPLBACKEND=Agg
export PYTHONDONTWRITEBYTECODE=1
for mode in Release Debug
do
  cmake -S .. -B "$work/base" -DCMAKE_BUILD_TYPE="$mode"
  cmake --build "$work/base" -j2
  ctest --test-dir "$work/base" --output-on-failure
  cmake -S . -B "$work/stream" -DCMAKE_BUILD_TYPE="$mode"
  cmake --build "$work/stream" -j2
  ctest --test-dir "$work/stream" --output-on-failure
done
export PYTHONPATH="$work/base"
python3 dashboard.py "$work/stream/ebc_stream" "$work/demo.h5" --frames 40
