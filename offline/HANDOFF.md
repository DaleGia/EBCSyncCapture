# Offline test bench and hardware handoff

This directory builds independently of the camera application at c80c96b. It never opens a camera or changes hardware biases. Use Python 3.10+ with development headers, a C++17 compiler and Make. Run inside offline in a fresh Python environment.

```sh
python3 -m venv .venv
. .venv/bin/activate
python -m pip install -r requirements.txt
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j2
ctest --test-dir build --output-on-failure
export PYTHONPATH="$PWD/build"
python replay.py night.h5 --save-profile night.json
python replay.py day.h5 --profile day
python replay.py meteor.h5 --profile meteor
python diagnostics.py
python benchmark.py
```

Use fresh output names. Edit a saved profile and pass its path to --profile. Times are integer microseconds. Polarity -1 means either, 0 OFF and 1 ON. A replay uses one immutable profile. Radius is inclusive and Euclidean. Support counts distinct previous neighbouring pixels within lookback, excluding self. Components join supported pixels inside one bin, independent of the original event stream. The lunar baseline uses one bin size at a time. The single-target meteor baseline follows the strongest cluster and requires three consecutive positions. Neither is calibrated for field data.

## Recording contract

Pass --input events.npy for decoded data. Use C contiguous int64 rows [t_us,x,y,p], sorted stably within one stream segment. The CLI assumes 1280 by 720 and camera origin zero. Call replay.replay with geometry and origin overrides when necessary. A reset requires a fresh segment. NumPy inputs are memory mapped. To convert a decoded structured array e use:

```python
import numpy as np
np.save('events.npy',np.column_stack([e[k] for k in ('t','x','y','p')]).astype('int64'))
```

Default output selects complete half-open bins. Pre/post times round up. The ring holds original views and raises BufferError on excess retained events. Repeated triggers extend coverage. --continuous writes every row and keeps detection active. Inspect detections/requested_bins and edge_truncated for windows extending past the observed data. Source extent uses the last observed timestamp as a conservative bound. An incomplete write is rejected by the reader. The offline writer accumulates block indexes until close, so the ring limit is not a whole-process memory limit.

```python
from archive import read
for block in read('night.h5'):
    print(block['segment'],block['source'],block['events'].shape,block['gnss_ns'][:3])
```

EBC-offline-1 is a custom schema. events/data has three little-endian uint16 columns for x, y with polarity in bit 15, and dt_us. Each block spans less than 10 ms. events/blocks retains segment, file offset, original index, count and camera base. Segment mapping supplies session time. Original timestamps and identical events are preserved. Host estimates are None without a receipt. GNSS -1 means unavailable. Synthetic runs never claim UTC.

For clock tests use Archive.segment(id, camera_origin_us, session_start_us, pulses(camera_us, matched_utc_ns)) and Archive.append(rows, source_index, receipt=(monotonic_ns, receipt_utc_ns)). Source indices are segment-local. Only pass externally validated UTC associations. The reader interpolates within adjacent anchors separated by 1 s UTC and 1 s ±1 ms camera time. This tolerance is a sanity check, not an accuracy guarantee. Host time is referenced to the last event in the submitted batch and includes transport latency.

## Hardware handoff by issue

- #2–#5, #9. The live SDK callback copies decoded CD into owned immutable blocks and bounded worker queues and captures adjacent monotonic/system-clock receipt observations; sparse receipt pairs are stored as host-time anchors, not GNSS UTC. CD timestamp resets now reset PPS association/clock state. Associated PPS anchors retain signed jitter and can enter the fail-closed HDF5 queue, but raw edges cannot. A 10,000-pulse simulated association run with missing epoch messages passes; compare physical live CD/PPS with decoded RAW across resets and recording boundaries. Time-valid GPSD TPV reports remain independent and are never treated as PPS epochs. Establish an explicit receiver PPS-epoch source, then add reconnect/holdover lifecycle integration. Do not replace native RAW with the scientific triggered stream.
- #6, #7, #14. The live science worker connects the production C++ ring, timestamp-surface detector and triggered-window recorder: exact half-open bins are merged, deduplicated by source index and emitted as immutable unfiltered slices, including reset-time termination before old history is evicted. Its bounded fail-closed asynchronous HDF5 worker is now connected to ordered live segment, candidate and window commands, records sparse host receipts and initial camera/filter/observation metadata, and publishes only after clean segment closure. A five-second covered-sensor run on IMX636 serial 4108867923 finalized one segment covering 10,991,130 source events with no software rejection and 60 host-receipt anchors; no trigger occurred. Next repeat exact recovery against simultaneous decoded camera RAW and measure sustained target-disk speed. No cropping and no filtered science stream.
- #8, #11, #13, #15. The production safety-gated bias core now provides Manual, Auto Tune, Locked and Auto Track modes, linked/independent control, robust-rate sampling, anti-windup, verified readback/rollback and complete iteration diagnostics. A restore-guarded physical +/-10 sweep on IMX636 serial 4108867923, with no lens and the sensor covered, found a negative local dark/background-rate slope for both contrast offsets and verified normal/interrupted restoration. The large baseline drift may reflect dark noise, thermal evolution, electrical noise or a cover light leak; sensor temperature was not measured, so settling and safe gain remain unresolved. This is not an illuminated-scene response or astronomical sensitivity measurement. Its OpenEB adapter therefore still requires explicitly supplied sensor-specific evidence. Wire diagnostics and queue telemetry to the UI and scientific log, then repeat under stable, measured-temperature dark and controlled flat-field conditions before enabling production auto writes. `diagnostics.py` remains a simulated reference trace; it is not camera calibration.
- #10, #12, #16, #17. The production-candidate stationary-flash layer independently recounts original events at 0.5/2/10/20 ms, waits for optional OFF support, separates trigger and confirmation latency, and exposes bias-inhibition state. The native meteor tracker adds bounded constant-velocity association, residual/speed gates, gap/reset termination and unique full-sensor recording-extension triggers. Compare real recordings with replay, including LIFEBC_7.raw when available, and measure false alarms, crossings and recovery over bin boundaries. Implement profile management in the GUI.
- #18. Benchmark target hardware under load and compare optical timing with independent reference pulses. No hardware validation is implied by synthetic tests.

The native filter benchmark reports median throughput across three trials, excluding allocation. Full pipeline timing includes Python clustering and continuous HDF5 close. Random uniform data is a repeatable workload, not a model of the lunar background.
