# Native meteor and fireball tracking

`MeteorTracker` links bin-local spatiotemporal candidates into bounded
constant-velocity tracks. It operates only on detection summaries. Its moving
corridor is never used to select scientific events: each confirmed update emits
a unique time trigger that must be passed to the full-sensor
`TriggeredWindowRecorder`.

Association predicts each active track at the candidate camera timestamp and
constructs gated track/candidate edges. Edges must satisfy configured position,
maximum-speed and RMS-fit-residual limits. A deterministic minimum-distance
assignment gives each track and candidate at most one edge. Short gaps remain
eligible; longer gaps emit an explicit terminated summary. Camera timing
segments are never crossed.

The fit is a least-squares model of `x(t)` and `y(t)` in camera time. A track is
confirmed only after the configured minimum observations, speed range and RMS
residual are satisfied. Stationary flashes and hot pixels can exist as bounded
provisional tracks but do not become meteor triggers. Every active track and
fit history has a hard capacity; overload throws rather than silently dropping
candidate state.

Confirmed updates report track ID, full observed time range, current position,
velocity, speed, RMS residual, observation count, score and profile revision.
Recording trigger IDs occupy the upper half of the 64-bit ID space so they do
not collide with stationary-flash IDs in one observation coordinator. Adjacent
track extensions and concurrent tracks are merged and source-index deduplicated
by the triggered-window layer.

The automated regression covers exact fast/slow linear fits, a short gap, a
long-gap termination, two crossing targets with opposite velocities,
stationary/hot-pixel rejection, timing-segment reset, shutdown and explicit
track-capacity failure. Synthetic tracks establish deterministic software
behaviour only. Recall, false tracks, fit error under real meteor morphology,
telescope motion, crowded crossings, processing lag and long-duration memory
remain live/RAW replay validation tasks.
