# Hardware audit — 2026-12-27

This is an observed inventory, not a timing-accuracy claim.

## Camera

- USB ID: `1409:8e00`
- USB product: `IDS Imaging Development Systems GmbH UE-39B0XCP`
- Link: USB 3.0 SuperSpeed, negotiated 5 Gbit/s
- USB interface: vendor-specific, bulk endpoints, no kernel driver
- USB descriptor serial: absent
- Published sensor for UE-39B0XCP: Sony/Prophesee **IMX636**, 1280 × 720

The initially supplied description called the device IMX646. The physical USB
product ID instead maps to the IMX636 model. The serial number, firmware, current
encoding, bias values/ranges and trigger channels require the vendor HAL and are
pending the headless `ebc_camera_info` run.

The downloaded IDS uEye EVS 4.6.2.2 plugin links against
`libmetavision_hal.so.4` and `libmetavision_sdk_base.so.4`. OpenEB 5.x is ABI
incompatible, so the source dependency is pinned to OpenEB 4.6.2. The plugin
contains support for IMX636 and IMX646 and advertises EVT2, EVT2.1 and EVT3 in
its binary; the format actually selected by this camera remains to be measured.

Current USB node permissions are `0664 root:root`, which permits enumeration but
not the write access required by libusb. The vendor udev rule would assign
`0660 root:ueye-evs-users`. Installing that rule and adding the current user to
the group needs administrator action.

## GNSS and PPS

- Serial adapter: QinHeng CH340 (`1a86:7523`) at `/dev/ttyUSB0`
- Device permissions: `root:dialout 0660`; the current user is not in `dialout`
- GPSD packages/service: not installed on the audited host
- User-provided state: receiver has no satellite view, so no GNSS fix or PPS is
  expected during this development session
- `/dev/pps0` exists, but its kernel source name is `ptp0`, not the CH340/GNSS;
  both assert and clear counters were zero at audit time

No UTC association or absolute timing accuracy can be validated from this state.
Simulated PPS tests may validate algorithms, but PPS interval stability alone
must never be reported as absolute UTC accuracy.
