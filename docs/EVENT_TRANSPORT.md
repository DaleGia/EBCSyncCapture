# Event transport and pre-trigger history

The decoder callback validates and copies CD events into fixed slots of 512
events. A larger callback is split without changing event order, segment or
source indices. Preview and science queues hold references to the same immutable
blocks. The science worker runs detection and maintains full-sensor history.
The scientific and native RAW workers handle disk writes independently.
The RAW worker writes an OpenEB-generated header followed by the unchanged
encoded transport bytes and bounds its buffering to 64 MiB plus queue
descriptors. Native RAW is reopened for ordered tuple verification before
publication.

The live pool preallocates its event vectors, slot descriptors and free list
within 1 GiB. Its high-water count includes each occupied slot once, including
any retained solely by an audit, writer, or selected window. Reference control
records, other queue descriptors, HDF5 buffers, detection state and driver
memory are outside that event-storage budget. The history ring has a separate
768 MiB limit within the pool, including off-ring pinned blocks. The remainder
can be used by in-flight callbacks and workers. Slot utilization depends on
callback size. A rate measured with filled slots cannot guarantee two seconds
under arbitrarily fragmented input.

Source index and sequence advance even when a pool slot is unavailable. Pool
and queue rejections and history evictions inside the requested retention
window record segment, source index, count, and first and last event times.
The reported time endpoints are inclusive and refer to the lost events.
Routine time-based history expiration is expected. The loss ledger merges
adjacent intervals and explicitly counts intervals it has no room to retain.
A coverage query that predates retained history cannot claim completeness.
Scientific recording aborts on upstream acquisition or processing failures
and leaves a partial output.

## Verification

Run the CTest `event_transport` test for exact multiplicity, wraparound, slow
readers, pin retention, partial slots, capacity eviction, slot exhaustion and
shutdown. The optional `ebc_event_transport_test --benchmark` sends two
deterministic 2.1 s camera-time sequences of full slots through the production
source, queue and ring. The producer and consumer are stepped in sequence for
this benchmark. Detection, disk writes and scheduling limits are separate.

| Input camera-time rate | Measured transport throughput | Maximum submit-to-pop | Pool high-water | Retained history |
| --- | --- | --- | --- | --- |
| 10 MEv/s | 48.61 MEv/s | 67.5 µs | 325.0 MB | 2,000,006 µs |
| 20 MEv/s | 50.27 MEv/s | 67.5 µs | 650.0 MB | 2,000,006 µs |

On the covered IDS UE-39B0XCP with preview active, the six-second live run
received 402,420 events in 1,982 callbacks. Mean measured CD callback duration
was 10.4 µs, the 99th percentile fell in the ≤32 µs bucket, and the maximum
was 33.3 µs. Peak occupied event pool storage was 7.38 MB. At shutdown the ring
held 2,003,990 µs; there were no pool, preview, science or history rejections.
The hardware did not supply an independent sensor or USB loss counter.

`offline/validate_recording_modes.py` checked all five recording modes and
exactly matched all 19,374 selected HDF5 tuples and source indices against the
union of available trigger windows in the independently decoded simultaneous
RAW. The permissive test profile was widened for the sparse covered scene.
These measurements characterize transport on this host.
