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

`DecodedEventSource` converts each SDK callback directly into this owned form.
It maintains observation-wide event indices, resets block sequence at a
backwards-timestamp segment boundary and keeps software coverage continuous
across ordinary decoder callback boundaries.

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

## Continuous live camera lifecycle

The live application opens and starts the camera once per connection. Preview,
RAW and scientific HDF5 independently consume that continuous stream. Shutdown
quiesces capture with both recording consumers attached so they can receive
the final camera buffer.

The production camera, preview and RAW writer calls pass through the same
backend-independent `Lifecycle` state machine used by the fault-injection
tests. It exposes disconnected, idle, streaming, error and shutdown states;
failed SDK starts/stops cannot be reported as successful. A transport-loss transition is more
conservative: it attempts cleanup, reports every failure, clears false active
state, and permits a later connection to establish a new timing segment. Any
observation interrupted this way is marked incomplete. The application retries
the same serial number and installs callbacks before starting the replacement.

This preserves the camera timestamp domain across ordinary observing-mode
changes. A device reopen forces a new timing segment even when the new camera
timestamp is greater than the last recorded value. Source indices stay global
and the session clock bridges the interruption using monotonic receipts. The
dated hardware audit describes the IMX636 clock behaviour on reopen.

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

## Live integration and validation

The live application now hands every CD callback to `DecodedEventSource`. Its
sink performs only bounded non-blocking handoff of the same shared block to a
science queue and, when enabled, a preview queue. Dedicated workers maintain a
two-second unfiltered history with a 768 MiB ring budget and run frame generation. Preview
accumulation changes and resets are serialized with frame processing, and a
new timing segment resets the preview generator. Camera shutdown precedes
queue closure; workers drain accepted blocks before joining.

The live science queue is independently bounded at 8192 blocks/512 MiB and the
preview queue at 256 blocks/128 MiB. Any callback, queue, ring or worker failure
is counted and reported as an integrity warning during shutdown. These are
conservative logical budgets because queues share the immutable block storage
within the 1 GiB pool. With full 512-event blocks the science queue covers
about 210 ms at 20 MEv/s. Small blocks shorten that interval.

Automated tests cover source-buffer mutation after copy, identical timestamps,
one-copy fan-out identity, timestamp-reset segmentation, callback-continuous
coverage, partial block sizes, queue saturation, slow readers, exact accepted
order, merged loss intervals, shutdown wakeup, history eviction, pin lifetime,
memory-cap enforcement and source-index discontinuities. Lifecycle tests cover
100 recording cycles, failed starts/stops, close while recording, retry after a
failed orderly shutdown, simulated unplug cleanup and reconnect. The transport
and lifecycle tests also run under AddressSanitizer, UndefinedBehaviorSanitizer
and ThreadSanitizer.

Remaining work for roadmap issue #7 includes a preallocated block pool,
dedicated detection and scientific-recording consumers, live dashboard wiring,
camera-rate benchmarks, and end-to-end equality checks against a simultaneous
continuous RAW reference. A software queue/ring success must still not be
presented as proof that the camera transport lost no events.
