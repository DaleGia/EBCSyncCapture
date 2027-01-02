# Hardware audit — 2026-12-27

This is an observed inventory, not a timing-accuracy claim.

## Camera

- USB ID: `1409:8e00`
- USB product: `IDS Imaging Development Systems GmbH UE-39B0XCP`
- Link: USB 3.0 SuperSpeed, negotiated 5 Gbit/s
- USB interface: vendor-specific, bulk endpoints, no kernel driver
- USB descriptor serial: absent
- HAL serial: `4108867923`
- Sensor: Sony/Prophesee **IMX636**, 1280 × 720 (confirmed by HAL)
- System ID: `49`
- Camera release/firmware reported by HAL: `3.10.255`
- Camera-reported USB speed: 5000 Mbit/s
- IDS HAL plugin: `ueye_evs_hal_plugin` 4.6.2
- Current event encoding: EVT3; available encodings: EVT3 and EVT2.1
- Trigger input: Main, channel ID 0, disabled during audit

The initially supplied description called the device IMX646. Both the physical
USB product ID and the live HAL query identify it as IMX636. The HAL's reported
build date is 1970-01-01 and is not credible firmware provenance; the release
version above is retained as the useful device version identifier.

The downloaded IDS uEye EVS 4.6.2.2 plugin links against
`libmetavision_hal.so.4` and `libmetavision_sdk_base.so.4`. OpenEB 5.x is ABI
incompatible, so the source dependency is pinned to OpenEB 4.6.2. The plugin
contains support for IMX636 and IMX646 and advertises EVT2, EVT2.1 and EVT3 in
its binary. The live HAL query confirms that this camera currently selects
EVT3 and offers EVT3 and EVT2.1.

The vendor udev rule is installed. The USB node is `0660
root:ueye-evs-users`, and the acquisition user is a member of that group. The
camera opened and streamed without elevated privileges.

### Bias facilities

All six reported biases are modifiable. They were initially zero. On
2026-12-28, controlled contrast-bias sweeps changed only one contrast bias at a
time by +/-10 inside its recommended range while one event stream remained
active. Every requested value matched immediate hardware readback. Every run
restored all six original values and verified them as zero; a deliberate SIGINT
during a modified run also exercised and verified the exception-path restore.

| Bias | Current | Recommended | Allowed | Category |
|---|---:|---:|---:|---|
| `bias_diff` | 0 | -25..23 | -150..200 | Contrast reference |
| `bias_diff_off` | 0 | -35..190 | -150..200 | OFF contrast |
| `bias_diff_on` | 0 | -85..140 | -150..200 | ON contrast |
| `bias_fo` | 0 | -35..55 | -150..200 | Low-pass bandwidth |
| `bias_hpf` | 0 | 0..120 | 0..255 | High-pass bandwidth |
| `bias_refr` | 0 | -20..235 | -50..255 | Refractory period |

The one-second bracketed measurements used no lens and a covered sensor. They
therefore describe covered-sensor dark/background activity, not an indoor
illuminated scene. Sensor temperature was not measured; the baseline drift may
include dark-noise/thermal evolution, electrical noise, or a cover light leak.
These measurements must not be interpreted as astronomical sensitivity or an
illuminated-scene transfer function. They found:

| Bias setting | Repeats | Observed total rate (MEv/s) | Dominant response |
|---|---:|---:|---|
| `bias_diff_on=-10` | 2 | 2.17, 2.39 | Both polarities increased |
| bracketed `bias_diff_on=0` | 5 | 0.86--1.49 | Scene-dependent baseline |
| `bias_diff_on=+10` | 2 | 0.35, 0.73 | Both polarities decreased |
| `bias_diff_off=-10` | 2 | 9.77, 9.94 | OFF rose to 7.75--8.07 MEv/s |
| bracketed `bias_diff_off=0` | 5 | 1.41--2.72 | Scene-dependent baseline |
| `bias_diff_off=+10` | 2 | 0.54, 0.63 | Both polarities decreased |

Thus the experimentally observed local register-to-total-rate slope is
negative for both contrast offsets on camera serial 4108867923 near the default
setting. The OFF-specific effect of `bias_diff_off=-10` is particularly clear.
The ON sweep also changes OFF activity, so these controls must not be modelled
as independent ideal polarity channels.

Additional 100 ms bins detected rate changes in the first bin after a write,
which establishes only an upper bound of 100 ms on observable response latency.
They do not establish the physical register-write latency. Significant scene
drift and transients remained across bracketed baselines, so a reliable settling
time, temperature dependence, safe PID gain and hysteresis magnitude are not
yet established. Keep at least 500 ms of post-write controller inhibition as a
conservative provisional value. Production automatic writes remain gated until
the sweep is repeated under stable dark/flat-field illumination and its
evidence is explicitly supplied to the hardware adapter.

### Timestamp restart experiment

Ten 500 ms start/stop cycles were run on one open HAL device. Every cycle
produced events, and the first decoded timestamp after each restart was greater
than the preceding cycle's last timestamp. Observed inter-cycle event gaps were
7.2--11.1 ms. Therefore stopping and restarting the event stream does **not**
reset the decoded camera timestamp on this camera/firmware/HAL combination.

A second stress run completed 100 consecutive 100 ms cycles with 6013 decoded
events, no empty cycle, no lifecycle error and no timestamp reset. Inter-cycle
event gaps were 7.7--32.5 ms; these are activity-dependent event gaps, not a
measurement of clock discontinuity or USB restart latency.

Closing and reopening the HAL device in three separate runs did reset the
timestamp epoch: first event timestamps were 2081, 1545 and 2482 microseconds.
The application must keep the device open across preview/recording state changes
and start a new timing segment whenever the camera device is reopened or
reconnected. This experiment does not distinguish sensor-clock reset from HAL
decoder reinitialisation below the first decoded event; either way, the exposed
timestamp domain resets on device reopen.

### RAW recording restart experiment

Ten 250 ms RAW recordings were started and stopped while one HAL stream stayed
active, with a nominal 50 ms unrecorded gap between files. Each live recording
window continued the same camera epoch: the first timestamps advanced from
48,000 to 2,768,000 microseconds, and no boundary reset occurred. The ten files
contained 4,982,317 CD events in total. Each file was reopened and reproduced
its live decoded event count, first timestamp and last timestamp exactly when
`RawFileConfig::do_time_shifting_` was explicitly set to `false`.

The default OpenEB 4.6 HAL RAW configuration sets
`do_time_shifting_ = true`. In a separate ten-file run, default replay shifted
every file independently to its first EVT timer-high origin. For example, a
live first timestamp of 48,000 microseconds decoded as 7,040 microseconds, and
the second file's live 352,000 microseconds decoded as 7,936 microseconds.
This is decoder timestamp shifting, not a physical camera-clock reset. All
scientific replay paths must request timestamp preservation explicitly and
must retain recording/session anchors; independently shifted RAW files cannot
be concatenated as though their decoded timestamps shared an epoch.

### Integrated live application smoke tests

The complete NanoGUI application linked and ran against the physical camera on
Ubuntu 26.04 after completing an isolated local OpenCV runtime dependency
closure. No system package or service was changed. Two normal auto-exit runs
exercised camera start, continuous SDK callbacks, worker drain and camera stop:

- Ten seconds with preview disabled received 45,280,425 CD events in 142,920
  immutable blocks and one timing segment. The science queue and two-second
  unfiltered ring rejected zero events. Ring high-water storage was 293,926,768
  bytes and retained history was 2,000,025 microseconds.
- Five seconds with preview enabled received 9,923,705 CD events in 31,644
  blocks. Both preview and science queues accepted every event, the ring
  rejected zero events, and shutdown joined both workers cleanly. Ring
  high-water storage was 114,908,112 bytes.

These runs demonstrate application-level callback and queue preservation under
the observed scene rates. They do not establish zero USB/sensor loss because
the available hardware interface did not expose an independent transport-loss
counter.

On 2026-12-28 the optional integrated detection/trigger-selection path ran for
five seconds on the same live camera. All 17,070,924 events in 53,989 blocks
were accepted and processed with zero science-queue or ring rejection and zero
final processing lag. The science queue peaked at 753,856 bytes, the two-second
ring at 286,953,440 bytes, and process RSS at 488,740 KiB. The short scene
produced no candidate. This validates bounded live execution of the detection
path, not astronomical detection completeness or sensor/USB loss.

## GNSS and PPS

- Serial adapter: QinHeng CH340 (`1a86:7523`) at `/dev/ttyUSB0`
- Device permissions: `root:dialout 0660`; the acquisition user is in `dialout`
- GPSD packages/service: not installed on the audited host
- User-provided state: receiver has no satellite view, so no GNSS fix or PPS is
  expected during this development session
- `/dev/pps0` exists, but its kernel source name is `ptp0`, not the CH340/GNSS;
  both assert and clear counters were zero at audit time

The receiver emits NMEA 0183 at 115200 baud. A live sample contained RMC status
`V`, GGA fix quality 0, zero satellites, and empty UTC fields, exactly matching
the expected no-sky state. GPS, Galileo and BeiDou GSV sentences each reported
zero satellites. No valid GNSS epoch is currently available.

No UTC association or absolute timing accuracy can be validated from this
state. Simulated PPS tests may validate algorithms, but PPS interval stability
alone must never be reported as absolute UTC accuracy. The existing `/dev/pps0`
must not be associated with the GNSS receiver: it is kernel source `ptp0`, its
assert counter remains zero, and the CH340 serial adapter does not itself expose
a kernel PPS source.

## Validation performed

- Headless camera capability query completed without bias or trigger writes.
- Restore-guarded +/-10 sweeps of both contrast biases completed with verified
  readback, continuous streaming and full restoration; interrupted-run
  restoration was also physically verified.
- Ten same-device 500 ms and 100 same-device 100 ms stream start/stop cycles
  completed without an error.
- Three device close/reopen cycles completed and reproduced timestamp reset.
- Ten continuous-stream RAW writer start/stop cycles completed; preserve-time
  replay recovered every event and both timestamp endpoints exactly.
- Integrated live GUI runs completed with preview both disabled and enabled;
  55,204,130 total events crossed the new bounded live transport with no
  software queue or ring rejection.
- The optional live detection/full-sensor trigger coordinator processed
  17,070,924 additional physical-camera events without software rejection.
- Camera-enabled build: 13/13 automated tests passed.
- Fresh Release offline build: 17/17 automated tests passed, including native
  pipeline validation and scientific HDF5 round-trip tests.
