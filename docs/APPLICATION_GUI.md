# Acquisition controls

The application has Capture, Timing, Bias, Detection, Performance and
Settings tabs. The connection, timing, recording integrity, input rate, lag
and software loss status stay visible below the tabs. Timing distinguishes
GNSS UTC from host receipt estimates. Performance reports transport loss as
unknown when the camera supplies no loss information.

Capture toggles preview and native RAW independently during acquisition.
The output directory selector is also used by the saved launch configuration.
For scientific HDF5, choose a mode in Settings, save, and launch with
`--record-from-settings`. A launch can start preview only, native RAW,
continuous HDF5, triggered HDF5, or native RAW with triggered HDF5. HDF5
filenames include UTC nanoseconds and the writer enforces exclusive
publication. The existing explicit RAW and HDF5 command-line options remain
available. HDF5 starts with the observation and finalizes at observation
shutdown. GUI changes to the saved HDF5 mode apply on the next armed launch.

Settings persist preview accumulation and refresh, output directory,
overload policy, active tab, resolved detection profile, and the armed-launch
recording mode and compression. Settings are saved on clean shutdown or by
the Save settings button in `$XDG_CONFIG_HOME/EBCSyncCapture/settings.json`
or `~/.config/EBCSyncCapture/settings.json`. Unreadable settings are reported
and retained until the observer explicitly saves replacements. Overload
policy and preview settings can be changed while the camera streams. The
Bias tab exposes Manual, calibrated automatic modes and restoration through
the independent controller worker. The Detection tab opens the existing
validated profile editor and shows active or pending revisions.

## Verification and remaining work

`offline/validate_gui_capture.py` runs the production app, the storage
benchmark and `ebc_replay_bias_log` using temporary configuration and
recording directories. On the covered camera, two separate application
opens verified the saved settings and 846,269 normal-UI and 745,914
delayed-UI events against independently decoded simultaneous RAW.
All selected events had host receipt estimates. GNSS UTC stayed
unavailable. The 200 ms UI delay cycled the tabs and opened the PID
diagnostics during the Bias view. Every logged PID decision replayed.

The earlier bounded overload and full-disk tests provide the fault fixtures.
Calibrated automatic operation, hardware PPS lock/loss, in-session
USB reconnect and runtime rearming of scientific HDF5 still need
integration or physical acceptance. Restarting the application can reopen
the connected camera after a disconnect.
