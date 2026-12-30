# Native streaming experiment for PR 19

Build within offline/native. This is a standalone, headless C++17 stream processor for decoded data and a Python emulator. The main capture application is unchanged. Use the parent HANDOFF.md for the earlier reference pipeline. Install a C++17 toolchain, Python development headers and the serial HDF5 development package with its high-level library. CMake also supports Debian's 1.14 serial .so.310 runtime without headers, the path tested here.

## Reproduce

In a fresh Python environment, from this directory, use fresh output paths.

```sh
python3 -m pip install -r ../requirements.txt
sh check.sh
cmake -S .. -B build-base -DCMAKE_BUILD_TYPE=Release
cmake --build build-base -j2
export PYTHONPATH="$PWD/build-base"
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j2
ctest --test-dir build --output-on-failure
exe=./build/ebc_stream
python3 dashboard.py "$exe" session.h5
```

The interactive emulator needs a Matplotlib desktop backend. Change light or target rate, inject a flash, and lock/resume PID. Closing the window drains the pipeline. For the tested headless path use MPLBACKEND=Agg python3 dashboard.py "$exe" demo.h5 --frames 200. Each frame generates 100 ms, with one injection halfway through. See the matching CSV for PID decisions, queue occupancy and lag. The preview is binned over the entire sensor. Event rates follow an artificial exponential law capped at 2 MEv/s. No actual hardware commands are issued. Lag is the accepted input time minus the processed bin's last event. It excludes capture delay, pending pipe bytes and host clock latency. Full queues block the emulator. This is not a safe USB callback strategy.

## Native input and output

```sh
python3 playback.py "$exe" events.npy selected.h5 --speed 1
python3 playback.py "$exe" events.npy all.h5 --continuous --compress
```

Use sorted C-contiguous native int64 [camera_us,x,y,p], 1280 × 720, one clock segment per file. Speed zero is unpaced. Other speeds pace batches of 16,384 rows. Use --profile with parent night/day JSON or a partial override. Cluster radius is fixed at five. --adaptive is experimental. Keep it off for sensitivity work. The two queues hold eight bins each. Hard caps are one million events per bin, one million recent supported events and a configurable original history budget. Input and recording failures return nonzero. Check the exit status as well as file completion. Native binary arguments in order are output, bin µs, pre and post bin counts, neighbour radius, lookback µs, neighbour count, polarity (-1 both), seed threshold, unique pixels, compression (-1 off), continuous, adaptive, history event limit. Output reports input and saved counts, seed count, elapsed seconds and peak queue depths.

EBC-stream-1 uses HDF5 packet tables, independent of the parent Python format. events rows contain uint16 x, y with polarity in bit 15 and dt_us from the bin start. blocks rows are bin number, file index, source index, count and base µs. candidates rows contain camera µs, seed x/y, supported count, window µs and applied threshold. A candidate is a seed, not a unique flash. Overlap is merged at the bin level. Empty bins carry no rows. The final partial bin is flushed. Requested windows clip to available input at both edges. File completion indicates a normal close, not full coverage beyond source boundaries. Save the source extent and paired timing logs separately for analysis.

`ebc_scientific_writer_demo` and `../scientific.py` exercise the newer
`EBC-scientific-1` production candidate. It preserves observation-wide source
indices, explicit empty coverage, timing segments, PPS/GNSS/system observations,
configuration histories and detection ranges. See
[`../../docs/SCIENTIFIC_HDF5.md`](../../docs/SCIENTIFIC_HDF5.md) for its exact
contract and current physical-validation limits. The writer also accepts exact
offset slices of immutable acquisition blocks for unfiltered triggered output;
the half-open bin, overlap and integrity contract is documented in
[`../../docs/TRIGGERED_RECORDING.md`](../../docs/TRIGGERED_RECORDING.md).

`ebc_scientific_async_writer_demo` exercises the bounded publication worker
used to keep HDF5 calls off acquisition and science-processing threads. Its
cross-language regression covers exact unfiltered slices, event-free covered
windows, timing-segment finalisation and fail-closed queue overload. An
overloaded run deliberately retains only an incomplete `.partial` file.

Run a bounded local storage benchmark with, for example:

```sh
python3 bench_scientific.py ./build/ebc_scientific_writer_bench --events 2000000
```

The reported writer rate includes deterministic event generation, packing,
HDF5 finalisation and filesystem synchronisation. The read rate materialises
the packed HDF5 rows but does not reconstruct timestamps. It is a repeatable
storage microbenchmark, not measured camera throughput.

The hosted workflow also measures the production asynchronous writer with
512-event blocks, under a bounded producer queue and temporary storage.
This command checks each source index and exact camera-time, coordinate and
polarity tuple using the Python scientific reader:

```sh
python3 offline/native/bench_scientific.py build/offline/native/ebc_scientific_writer_bench \
  --async-verify --events 10000000 --trials 1 --compression -1 1 6
```

The write measurement includes input generation, queue drain and file
finalization. The readback measurement includes exact verification. The
deterministic fixture has repeated timestamps and spatial patterns, so the
compression ratio is specific to that fixture. This measures the writer and
reader separately from acquisition and detection.
Use experiment.read(path) to iterate (source_index, events). timing.Clock.receipt(camera_us, monotonic_ns, host_utc_ns, reset=False) establishes segments and detects host steps. Supply independently matched PPS using add(camera_us, utc_ns). Live estimates use a rolling median of pairwise slopes, residual checks, holdover and an expiry. Offline interpolation never crosses segments. timing.timed_blocks(path, clock, segment, receipts) adds clock estimates and uncertainty. See validate.py for the required batch receipt format. Error estimates use assumed drift and floor values, not confidence intervals. No optical latency correction or automatic GNSS message pairing is implied. tracks.associate(path) links seed positions into constant-velocity tracks offline. The tracker permits short gaps and uses greedy gated assignment. It can swap identities in crowded scenes. It does not suppress stationary acquisition triggers.

## Experiments

```sh
mkdir results
python3 experiment.py "$exe" --directory results
python3 compare.py "$exe" > results/paired.txt
python3 sweep.py "$exe" > results/sweep.txt
python3 bench.py "$exe" > results/throughput.txt
python3 plot.py results
```

- 2,000 model flashes at 10,000 uniform background events/s. Gaussian or Moffat seeing, fixed random centroid displacement, separate threshold scatter, a linear rise, two decay components, brightness-dependent random latency and a per-pixel inter-event floor. Inputs are uncalibrated contrast ratios. The simplified crossing model cannot predict magnitude. Match within 10 pixels and 20 ms. Recovery was 0/308 below six ON events, 41/116 at 6–9, 193/194 at 10–19 and 1,382/1,382 above that. The median seed timestamp among detections was 358.5 µs after model onset. This excludes buffering and compute latency.
- Paired stress test at 20 MEv/s uses a shared 100 ms noise sample. Columns are injected count, adaptive flag, recovered out of 100 and seeds outside a 1 ms matching window. The uniform occupancy heuristic reduced 51 background seeds to zero but lost 99/100 eight-event bursts. It assumes spatial uniformity and equal polarity rates and can suppress real sources.
- sweep.txt uses seed, threshold, recovered out of 200, unmatched seeds and score (one point per recovery minus one per unmatched seed, 20 ms gate). Seed 93 selected eight. Seed 94 gave 174 recoveries and four unmatched seeds at eight versus 200 and 99 at six. This is not an on-sky false alarm estimate.
- throughput.txt columns are simulated density in MEv/s, gzip setting, measured MEv/s, bytes/event, seeds and peak input/output queue occupancy. Each row uses two million events from a temporary file. All continuous outputs were compared with input. File caching, allocation, hardware and workload affect results. No sustained USB or disk performance is claimed.

## Remaining field checks

Validate GPSD association, native RAW offsets, sensor bias calibration, optical timing, real-data completeness, multi-track association and long-duration writer performance. Integrate telemetry, hardware loss reporting, GUI controls and safety policies before field use. Do not mark the roadmap complete based on these experiments.
