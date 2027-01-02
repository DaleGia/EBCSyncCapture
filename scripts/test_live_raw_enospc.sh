#!/usr/bin/env bash
# Explicit hardware integration test; never part of unattended CTest discovery.
set -euo pipefail
if [[ ${1:-} == --inside ]]; then
    test_root=$2
    test_executable=$3
    mount -t tmpfs -o size=4m,nr_inodes=1024,nodev,nosuid ebc-live-enospc "$test_root"
    trap 'umount "$test_root"' EXIT
    timeout 20s "$test_executable" --auto-exit-ms 1500 \
        --raw-reserve-bytes 0 --raw-recording-root "$test_root"
    python3 - "$test_root" <<'PY'
import json
from pathlib import Path
import sys
root = Path(sys.argv[1])
sessions = list(root.iterdir())
assert len(sessions) == 1, sessions
session = sessions[0]
assert session.name.endswith('.partial'), 'full-disk output was published'
manifest = json.loads((session / 'observation.json').read_text())
assert manifest['state'] != 'complete', manifest
assert not (session / 'raw_verification.json').exists(), 'truncated RAW marked verified'
size = sum(path.stat().st_size for path in session.iterdir() if path.is_file())
assert size <= 4 * 1024 * 1024, size
assert size >= 3 * 1024 * 1024, f'camera did not produce enough data to fill the test filesystem: {size}'
print('Live RAW ENOSPC: incomplete output retained, no verification certificate, bytes=', size)
PY
    exit
fi
if [[ $# != 1 ]]; then
    echo "Usage: bash $0 /absolute/path/to/EBCSyncCapture" >&2
    exit 2
fi
test_executable=$(realpath "$1")
test_script=$(realpath "$0")
unshare --user --map-root-user --mount true
test_root=$(mktemp -d -t ebc-live-enospc-XXXXXXXX)
trap 'rmdir "$test_root"' EXIT
unshare --user --map-root-user --mount bash "$test_script" --inside "$test_root" "$test_executable"
