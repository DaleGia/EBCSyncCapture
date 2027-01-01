# Acquisition controls

The application has Capture, Timing, Bias, Detection, Performance and
Settings tabs. The connection, timing, recording integrity, input rate, lag
and software loss status stay visible below the tabs. Timing distinguishes
GNSS UTC from host receipt estimates. Performance reports transport loss as
unknown when the camera supplies no loss information.

Capture controls preview, native RAW and scientific HDF5 independently.
Select an existing recording directory, choose Continuous HDF5 or Triggered
HDF5 and use Start HDF5. Stop HDF5 ends that file and waits for it to finalize
in the background. Start HDF5 again to create a new observation. Native RAW can
stay active across these transitions. Choose compression in Settings before
starting the next file. HDF5 names include UTC nanoseconds, process ID and
recording sequence. The writer enforces exclusive publication.

Each file starts and stops at a decoded source-block boundary. Timing retains
the acquisition segment ID and session clock, and source indices remain global
across recordings. A file records the resolved profile and subsequent changes.
Triggered capture builds its pre-trigger history from its own start boundary.
Capture shows Starting, Recording, Finalizing, Complete or Incomplete, with the
path or error in its tooltip. Preview and PPS acquisition continue across HDF5
starts and stops.

Settings also support an explicitly armed launch with
`--record-from-settings`. A launch can start preview only, native RAW,
continuous HDF5, triggered HDF5, or native RAW with triggered HDF5. Explicit
RAW and HDF5 command-line destinations remain available.

Settings persist preview accumulation and refresh, output directory,
overload policy, active tab, resolved detection profile, Capture HDF5 mode,
armed-launch recording mode and compression. Settings are saved on clean shutdown or by
the Save settings button in `$XDG_CONFIG_HOME/EBCSyncCapture/settings.json`
or `~/.config/EBCSyncCapture/settings.json`. Unreadable settings are reported
and retained until the observer explicitly saves replacements. Overload
policy and preview settings can be changed while the camera streams. The
Bias tab exposes Manual, calibrated automatic modes and restoration through
the independent controller worker. The Detection tab opens the existing
validated profile editor and shows active or pending revisions.

## Camera recovery

An SDK transport error or ended live stream marks active recordings
incomplete. The app releases the camera and retries the same serial number
without closing the window. The replacement stream starts a new timing
segment and clears PPS lock. Preview resumes if it was enabled. Bias control
returns to Manual, with readback taken from the reopened camera. Start a new
RAW or HDF5 recording from Capture after reconnect.

## Verification

`offline/validate_gui_capture.py` runs the production app, the storage
benchmark and `ebc_replay_bias_log` using temporary configuration and
recording directories. On the covered camera, two separate application
opens verified the saved settings and 846,269 normal-UI and 745,914
delayed-UI events against independently decoded simultaneous RAW.
All selected events had host receipt estimates. GNSS UTC stayed
unavailable. The 200 ms UI delay cycled the tabs and opened the PID
diagnostics during the Bias view. Every logged PID decision replayed.

Run `offline/validate_hdf5_rearm.py APP STORAGE_BENCH --case rearm` to check
four consecutive recordings against one independently decoded simultaneous
RAW file. The fixture checks exact source indices and tuples, disjoint start
and end boundaries, block receipt clocks and independent profile history.
Add `--delay 200` to exercise the same controls while tabs render slowly and
preview is off. The fixture applies a profile revision during a triggered
recording and verifies it in the file and subsequent observations.

The same validator has `--case reconnect` to inject a transport fault, close
and reopen the connected camera through the SDK, and verify incomplete outputs
and an exact post-reconnect recording. `--case pps` exercises lock, holdover
and reacquisition with simulated PPS on a covered-camera stream. Outputs from
that test carry explicit simulation metadata. `--case replay --pid-replay TOOL`
feeds the same synthetic EVT3 RAW through the production event consumer with
no rendering and with 200 ms GUI delays. It compares the stored events and timing
tables and replays every deterministic PID decision against simulated bias
readback.

On the covered IDS IMX636 (serial 4108867923), four recordings with normal
rendering matched 1,654,604 events against continuous simultaneous RAW.
Another four with 200 ms UI delay and preview disabled matched 1,388,902
events. The injected transport failure left both active outputs incomplete.
After the SDK reopened the device, 472,431 events matched a separate simultaneous
RAW recording in the replacement timing segment. The simulated PPS run showed
lock, holdover and reacquisition with preview disabled. The deterministic
headless and slow-GUI runs agreed on all 9,600 replayed events, timing tables
and 47 PID decisions.

An isolated 4 MiB full-disk test displayed a critical failed-recording warning
with 200 ms UI delays and preview off. The HDF5 file stayed partial.
With the same UI delay, the writer-stall fixture displayed a critical warning
and recovered 1,917,846 contiguous events with preview off. The recoverable
science-stall runs matched 4,632,079 events in Preserve mode and 1,232,245 in
Realtime mode against simultaneous RAW, including explicit detection gaps.
A separate 900 ms stall at a higher input rate exhausted the science queue,
reported 289,806 software-dropped events, and left the affected HDF5 partial.

The Qt Release build also passed a physical USB cable interruption. Capture
showed both writers as incomplete, reacquired the same camera, and allowed
both writers to rearm and complete in timing segment 1. See the
[recording validation](RECORDING_SESSIONS.md) for independent RAW readback.
Physical PPS accuracy remains open.
Calibrated automatic bias operation requires scene and sensor validation.
