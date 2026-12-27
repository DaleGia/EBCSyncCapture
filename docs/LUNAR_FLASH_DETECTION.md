# Stationary lunar-flash confirmation

The production-candidate lunar confirmation layer is downstream of the
spatiotemporal detector and upstream of final candidate logging. Its initial
seed remains the recording trigger: confirmation never delays selection of the
unfiltered pre/post event window. The later result is a scientific
classification with a separately reported confirmation time.

`LunarFlashConfirmer` consumes the original immutable event blocks, not the
detector's supported-event subset. For each stationary seed it recounts local
events within the configured radius over the sorted integration windows. The
shortest window satisfying the ON-event and unique-ON-pixel requirements is
retained, while counts for every trial window remain available for diagnosis.
The default trial windows are 0.5, 2, 10 and 20 ms with a 5-pixel radius.

The candidate stays pending through a configurable OFF-support interval. Night
profiles can require later OFF activity; day profiles can retain short flashes
without a strong OFF tail. The result records initial trigger and confirmation
times, onset, last local event, original first source index, ON-weighted
centroid, total and polarity counts, unique pixels, selected integration
window, score, profile ID/revision and coverage validity.

While any candidate is pending, `detection_active()` is true. The automatic
bias controller already treats this input as a scientific-transient inhibition,
so the eventual coordinator must pass it into each controller sample. Duplicate
stationary seeds merge into the pending candidate rather than producing
multiple bias or recording decisions.

Timestamp resets, observation stops, queue/source discontinuities and temporal
coverage holes produce explicitly truncated, unconfirmed results. A missing
OFF tail with otherwise complete coverage is distinct from missing data.
History and pending-candidate counts have hard configured limits; exceeding
either fails visibly rather than silently dropping detection state.

## Validation status

The automated regression covers multiscale ON counts, a later OFF tail,
day/night policy differences, duplicate stationary seeds, bias-inhibition
state, independent recounting of original events, timing resets and input gaps.
The synthetic PSF/event model remains an algorithmic regression only.

`LIFEBC_7.raw` was searched for under the user's Documents, `/media` and `/mnt`
trees on 2026-12-27 and was not present. Recovery near camera time 254.138 s at
(914, 605), false positives per observing hour, photometric preservation and
on-sky sensitivity therefore remain pending real-data validation. No synthetic
result should be described as experimentally established lunar sensitivity.
