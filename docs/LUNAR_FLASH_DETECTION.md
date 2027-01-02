# Stationary lunar-flash confirmation

The live science worker and RAW profile replay use the same lunar confirmation
stage for Lunar Night and Lunar Day. A time-ordered spatial index limits the
recount to tiles intersecting the candidate radius. A spatiotemporal seed immediately selects
its full-sensor unfiltered trigger window. The confirmation stage independently
recounts events around the seed and reports a later scientific classification.
Neither classification nor a missing OFF tail removes an event from an already
selected window.

The radial recount defaults to 5 pixels. It uses the resolved profile's sorted
integration windows, which default to 0.5, 2, 10 and 20 ms. The shortest window
that meets the ON-event and distinct-ON-pixel thresholds is selected. Night
confirmation requires later OFF evidence in its 40 ms support interval. Daytime
confirmation can retain a short ON flash without an OFF tail. The initial
seed's recording ID identifies the result. Nearby seeds may extend its support
interval without creating another confirmation. The detector's bin duration
defines a bound on when an eligible duplicate seed can arrive.

The pending state feeds bias inhibition on the science worker. A stop, timing
reset, profile change, acquisition gap or skipped detection range terminates or
truncates the affected result. The classification has its own bounded history
and pending count. Eviction of classification history marks affected results
truncated. Budget evictions and candidate rejections appear in the shutdown
summary. The unfiltered acquisition ring and recording path remain available
under classification pressure.

## Recording and latency

`ScientificRecording.lunar_flashes()` returns aligned flash and fit rows plus
the multiscale trials. The integer table contains the original seed ID,
segment, trigger and confirmation camera times, the camera watermark when
each decision became available, local onset and last event, first source
index, ON/OFF and unique-pixel counts, chosen window, profile revision and
flags. The fit table stores the ON-weighted centroid and score. Bit 0 is
confirmed and bit 1 is truncated. The resolved profile revision identifies
the profile applied at the seed. ON counts by trial use the rising window.
The separate local measurement includes later ON and OFF activity before the
candidate deadline. Its onset is the first local ON in the measured interval.

A live recording bin seals only after a later camera timestamp arrives or
its acquisition segment drains. This preserves repeated final-timestamp
events split across SDK callbacks. A later trigger that overlaps an already
written window extends its unfiltered union without writing duplicate source
indices. Original order, multiplicity, and out-of-cluster events survive.

Initial latency is the difference between injected onset and the acquisition
watermark at seed availability. Confirmation latency uses the later decision
watermark, which includes OFF-support wait and callback granularity. These
measurements use the camera timeline. The replay reports CPU wall time for
processing a block separately.

## Synthetic validation

Run the integration fixture from a Release build.

```sh
ctest --test-dir BUILD -R lunar_ --output-on-failure
python offline/native/validate_lunar_replay.py \
  BUILD/offline/native/ebc_scientific_async_writer_demo --report
```

The fixture uses 1280 × 720 geometry, seed 5162026, a quantized 3.072 px FWHM
Gaussian injection centered at (914, 605), and a truncated exponential OFF
tail with 30 ms scale. It tests uniform Poisson noise at 5,000 events/s,
repeating hot pixels, sinusoidally displaced synthetic stars, and repeated
coherent pointing disturbances. Four trials for each ON-count and duration
pair in each scene yield 320 grid injections per profile. The injection-phase
offset varies within a 10 ms bin. The separate 80 ON / 85 OFF analogue uses a
720 µs ON rise. The no-OFF analogue is retained by the day policy and rejected
by the night policy. The CI parametrization repeats the event comparisons
with 0.5 and 1.7 ms callback splits.

| Injected ON events | 0.5 ms Night / Day | 1 ms Night / Day | 3 ms Night / Day | 8 ms Night / Day |
| ---: | ---: | ---: | ---: | ---: |
| 6 | 0 / 0 | 0 / 0 | 0 / 0 | 0 / 0 |
| 12 | 10 / 12 | 9 / 9 | 7 / 0 | 0 / 0 |
| 24 | 16 / 16 | 16 / 16 | 16 / 8 | 16 / 0 |
| 48 | 16 / 16 | 16 / 16 | 16 / 16 | 16 / 3 |
| 80 | 16 / 16 | 16 / 16 | 16 / 16 | 16 / 16 |

Each numerator is confirmed out of 16 trials per profile and cell. Night
confirmed 218/320 and Day confirmed 176/320 across the grid. The smallest
tested confirmed injection contained 12 ON events. HDF5 contained exactly
611,719 selected tuples for Night and 345,360 for Day. The reference mask was
computed from all original source events and from the seed bin coordinates
independently of the writer's trigger-window table. The analogue recovered
all 80 ON and 85 OFF events in all four scenes for each profile.

| Profile | Initial p50 / p95 | Confirmation p50 / p95 | Median centroid error |
| --- | ---: | ---: | ---: |
| Night | 6.80 / 11.22 ms | 41.78 / 48.54 ms | 0.344 px |
| Day | 1.83 / 3.41 ms | 41.38 / 47.93 ms | 0.279 px |

The false-alarm exposure was 20 simulated seconds per scene and profile.
Noise, hot-pixel and seeing scenes produced zero seeds and zero confirmations
over their individual exposures. Across those scenes a zero count in 20
seconds still allows roughly 540 alarms/hour as an individual one-sided
95% Poisson upper bound. The repeated synthetic pointing changes produced 203
Night and 228 Day confirmations, equivalent to 36,540 and 41,040 per hour
under that specific disturbance schedule. This exposes the need for telescope
motion information and field false-alarm characterization before deployment.
The synthetic counts give no estimate of on-sky sensitivity or false alarms
on the user's telescope.

To exercise the installed HAL with an independently encoded synthetic EVT3
analogue, use a local 1280 × 720 EVT3 header and a saved default Night profile.

```sh
python offline/native/validate_lunar_replay.py \
  --evt3 BUILD/ebc_profile_replay LOCAL_HEADER_SOURCE.raw LUNAR_NIGHT.json
```

The installed HAL replayed 1,923 exact selected tuples from this fixture,
including all 165 original flash events. All five live recording modes also
passed on the covered camera. The simultaneous RAW comparison matched 1,029,548
triggered tuples and source indices in that run.

The reference `LIFEBC_7.raw` was checked under the user's Documents, `/media`
and `/mnt` trees and was unavailable. The real flash regression near
254.138 s, (914, 605), optical photometric preservation and a useful on-sky
false-alarm estimate remain field-validation items in #18.
