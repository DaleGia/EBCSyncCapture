# Recording session lifecycle

Each observation is allocated as a unique UTC-nanosecond directory ending in
`.partial`. The name is created atomically; rapid restarts at an identical UTC
timestamp receive a numeric suffix. Existing final or partial observations are
never reused.

The active directory contains an `observation.json` state manifest, RAW/HDF5
paths and CSV logs with explicit field names and units for timing segments,
PPS, GNSS, host clock, bias history, detection configuration and performance
diagnostics. Camera serial, firmware, event encoding, geometry, software
version and optional observing metadata are stored in the manifest. Strings are
JSON-escaped.

Before allocation the filesystem is checked for an operator-configured free
space reserve. While native RAW is active, the UI thread repeats the check at
most once per second and requests a clean writer stop when the available space
reaches the 1 GiB reserve. A successful automatic stop remains a complete
observation and records its reason in the manifest. Empty/cancelled
paths, non-directories, permission failures and insufficient space fail before
a camera writer starts.

On normal stop, all writers must be closed before `finalize`. The manifest is
first changed to `finalizing`, then to `complete` and durably flushed while the
directory still has its `.partial` name. Linux
`renameat2(RENAME_NOREPLACE)` is the single publication point. A final directory
therefore appears atomically with a complete manifest, and a collision can
never replace another observation. A crash before publication leaves a visibly
partial directory; a failed publication is changed to `interrupted` during
session teardown.

Writer failures remain as `.partial` directories with state `failed` and a
reason. Destruction without explicit finalisation records `interrupted`. The
application must show both states as recording-integrity failures and must not
automatically delete them; partial RAW data may still be scientifically useful.

The current live GUI uses this session allocator for native RAW. Initial bias
snapshots, trigger configuration and ongoing log rows still need to be wired
from the camera workers, and disk-full/disconnect behaviour still requires live
hardware validation.
