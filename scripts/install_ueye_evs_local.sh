#!/bin/sh
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
prefix="$root/.local/ueye-evs-4.6.2.2"
archive="$root/build/ueye-evs_4.6.2.2_amd64.tar.gz"
url="https://en.ids-imaging.com/files/downloads/ueye-evs/software/linux/462/ubuntu2204/ueye-evs_4.6.2.2_amd64.tar.gz"
expected="0adbc434a9963c051d63eab1c8dfcab5f28411e47fd73af02b1a8a7751f38852"

mkdir -p "$(dirname "$archive")" "$prefix"
if [ ! -f "$archive" ]; then
    curl --fail --location --output "$archive" "$url"
fi
actual=$(sha256sum "$archive" | awk '{print $1}')
if [ "$actual" != "$expected" ]; then
    echo "IDS plugin checksum mismatch: $actual" >&2
    exit 1
fi
tar -xzf "$archive" --strip-components=1 -C "$prefix"

echo "IDS plugin unpacked under $prefix"
echo "No udev rule, user group, profile or system file was changed."
