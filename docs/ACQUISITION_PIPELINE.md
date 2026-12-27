# Acquisition block transport

The live acquisition architecture uses one owned, immutable event block as the
unit of work. The SDK callback must copy each event exactly once because SDK
buffer lifetime is not guaranteed after the callback returns. Preview,
detection and recording receive shared read-only references to that copy.

## Block invariants

Every `EventBlock` records:

- timing segment and monotonically increasing block sequence;
- global first-event index and exact event count;
- camera-time software coverage interval;
- monotonic host receipt time;
- sensor geometry;
- every original event in original order, including identical timestamps and
  both polarities.

Construction rejects empty ranges, decreasing timestamps, invalid geometry,
invalid polarity, index overflow and events outside the declared coverage
interval. Mutable SDK storage is never retained.

## Consumer queues

Each consumer owns a `BoundedEventQueue` with independent block and byte
limits. `try_push` never waits for a slow consumer. A rejected block is counted
and recorded as a loss interval containing segment, sequence range, global
event-index range and camera-time bounds. Adjacent losses are merged without
losing their exact event count. Queue close wakes blocked consumers, which
drain accepted blocks before receiving end-of-stream.

The acquisition policy must treat a recording-queue rejection as a recording
integrity failure. It must not label that observation complete. Preview and
optional detection can be shed first, but their losses remain visible in their
own counters.

## Unfiltered history and triggered windows

`UnfilteredRingBuffer` retains full-sensor blocks by camera-time coverage and a
hard unique-memory cap. A trigger selection returns a `PinnedWindow`; selected
blocks remain alive until the window is released. If they are evicted from the
ordinary history while a writer still owns the window, their memory moves to
the off-ring pinned accounting instead of disappearing from the budget.

The cap applies to the union of retained and off-ring pinned blocks, so the
same block is not double-counted merely because it is both selected and still
in history. New blocks evict unpinned history first. If pinned data plus a new
block cannot fit, the append is rejected and recorded rather than silently
discarded.

Window coverage is reported complete only when the requested interval is
inside retained software coverage and no known source-index gap intersects it.
This is a claim about application-level event preservation, not USB transport
loss: the camera/driver may not expose enough information to prove zero loss
before the callback.

## Validation and remaining integration

Automated tests cover source-buffer mutation after copy, identical timestamps,
partial block sizes, queue saturation, slow readers, exact accepted order,
merged loss intervals, shutdown wakeup, history eviction, pin lifetime,
memory-cap enforcement and source-index discontinuities. The transport tests
also run under AddressSanitizer and UndefinedBehaviorSanitizer.

The current module is a production candidate, not yet the live acquisition
path. Remaining work for roadmap issue #7 includes a preallocated block pool,
camera-rate benchmarks, separate live consumer workers, segment/reset wiring,
and end-to-end equality checks against a simultaneous continuous RAW reference.
