# RFC 0033 · Foreground writes and physical reset dispatch

An opt-in policy for [scheduled reclamation](0030-shorafs-scheduling.md).
The motivating case is a write that stalls while the previous GC release
is still being retired. The [previous traces](../shorafs-writeback.md)
associated reset costs with the releasing operation. They could not
tell whether the next write actually overlapped that reset.

## Scheduling

Enable `array_options::pace_resets` alongside the deferred reset queue.
A writable format 2 prototype mount can use `--pace-resets` with or
without merging and early file writeback. All three switches default
to off. The [worker](../../src/array/stripe_reset.cpp) preserves FIFO
order, queue depth, B1 claims and the existing per-release grouping.

1. With spare capacity, let the foreground start its next write during
   the first 250 µs after enqueue. At that point check active member
   writes and publications. Allow them until 2 ms after enqueue to
   finish. Both deadlines use the original enqueue time. A busy queue
   cannot keep extending them. OS scheduling can delay actual dispatch.
2. Skip or interrupt that grace when a second group is waiting, the
   queue has reached its band limit, an allocation, queue producer or
   drain waits for completion, or physical headroom is being protected
   after an allocation stall. Count waiters under the pending lock.
   A waiting allocation can itself be part of a foreground write.
3. The last member write, publication exit, a new release and a waiter
   all signal the worker. It sleeps without holding the pending lock.
   It never acquires the administration, state or zone locks. Stop
   cancels pending dispatch. Issued resets always run to completion.
4. Report `reset_graces`, wall time in the scheduling branch
   (`reset_delay_ns`) and urgent dispatches (`reset_urgent`). A grace
   interrupted by pressure can count in both categories. With pacing,
   `reset_yields` counts groups that saw an active publication or write
   after the initial grace. Dispatch time is part of queue time.

## Finite zone resources

HC620 has a finite open-zone budget. A reset can release a necessary
open or active slot. The old policy keeps every limited array inline.
With pacing enabled, the [release path](../../src/array/stripe_io.cpp)
checks the actual state of each mapped band on every member while
admission is closed, after draining outstanding writes. Only a complete
group of physically full bands can use the FIFO. Full zones hold no
open or active credits. A missing member or a single partial band
keeps the group inline. A report error aborts the operation before
the mappings change. The durable release still precedes the claim,
the claim survives the last member completion and a failure poisons
the array. No new persisted fields are needed.

An asynchronous release does not imply an independent kernel queue.
Only concurrent adapters get dedicated worker queues. The Linux zoned
adapter retains its existing queue and resource checks. The prototype
FUSE mount currently opens file members. The finite-limit policy has
simulation coverage pending physical validation.

## Measurements

The [file adapter](../../src/device/file_zoned.cpp) optionally timestamps
successful member writes. An observer installed before sharing the
device runs outside the pointer mutex on the issuing thread. It must
return promptly without throwing or calling back into the device.

| Column per member N | Interval |
|---|---|
| `writesN` | Successful data writes, including relocation |
| `wp_lockN_ns` | Enter the member pointer mutex |
| `pointerN_ns` | Validate zone state and limits, reserve the pointer, encode and write its alternating record, install the state and release the mutex |
| `payloadN_ns` | Buffered data write and completion accounting, before any writeback hint |
| `write_overlapN_ns` | Intersection of those three intervals with actual array reset service |

The [benchmark](../../benchmarks/shorafs-steady.cpp) sorts samples by
start time after draining the queue. The foreground holds the maintenance
guard and waits for its issued writes. The worker timestamps actual
service from batch construction through completion. All members of a
reset group have the same start and duration. The join visits each
group once, including groups queued by earlier requests. The first
overlapping ticket and count are `overlap_ticket` and `overlap_groups`.
`reset_overlap_ns` covers the whole request, including guard acquisition.
It can exceed any one member's write overlap. The latter is already
included in the phase timings. Neither overlap measures causality.

Request columns accumulate member calls per slot. Distinct members can
run in parallel. The file pointer timer describes emulator bookkeeping.
Actual HM-SMR write pointers advance in the device during sequential
writes. These emulated pointer costs cannot be assigned to a drive.

See the [NAS study](../shorafs-pacing.md).
