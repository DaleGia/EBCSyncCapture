#!/usr/bin/env bash
# Fill only a disposable 4 MiB tmpfs in a private user/mount namespace.
set -euo pipefail
if [[ ${1:-} == --inside ]]; then
    test_root=$2
    test_executable=$3
    shift 3
    mount -t tmpfs -o size=4m,nr_inodes=1024,nodev,nosuid ebc-enospc "$test_root"
    trap 'umount "$test_root"' EXIT
    "$test_executable" "$test_root" "$@"
    exit
fi
if [[ $# -lt 1 ]]; then
    echo "Usage: bash $0 TEST_EXECUTABLE [TEST_ARGUMENTS...]" >&2
    exit 2
fi
test_executable=$(realpath "$1")
shift
test_script=$(realpath "$0")
if ! unshare --user --map-root-user --mount true; then
    echo "SKIP: private user/mount namespaces unavailable" >&2
    exit 77
fi
test_root=$(mktemp -d -t ebc-enospc-XXXXXXXX)
trap 'rmdir "$test_root"' EXIT
unshare --user --map-root-user --mount bash "$test_script" --inside "$test_root" "$test_executable" "$@"
