# RFC 0040 · Optional RAID partial-stripe staging

This extends the [native v8 journal](0023-write-back-journal-and-async-io.md)
without adding a disk feature bit. A dedicated random-write device such as
Optane can hold the pending journal patch of each installed, incomplete
stripe. The existing volatile member-run pipeline still combines writes,
computes parity and issues sequential I/O to HM-SMR members. A filesystem
may separately cache clean files or buffer random writes above the array.

## Configuration

Set `array_options::stripe_stage` to an exclusively writable
`storage_device` with a nonzero size divisible by 4096. Leave it null to use
the original RAM journal patches. A scratch instance has one writer lease
for the life of the array. The caller must provide a disjoint allocation.
The array rejects known member identities and already leased adapters.
Scratch can contain plaintext data after shutdown.

The file adapter creates a **new** direct-I/O scratch file and reserves its
capacity. It requires at least 8192 bytes in multiples of 4096. This example uses a writable
native volume named `data` whose write pointer is zero, a block-aligned
input file and four member paths in shell variables.

```sh
shora native-write data 0 payload --stripe-stage /optane/new-raid-stage 1048576 \
    "$member1" "$member2" "$member3" "$member4"
```

The one-shot command accepts up to 1 MiB of native payload. With this flag
it issues FLUSH before the closing checkpoint and reports JSON counters.
The caller owns cleanup of the scratch file after the array has closed.
Reassembly needs only the members. Use a distinct new path for each
attachment and keep file-cache, filesystem write-staging and RAID
staging files separate. Per-request durability builds bypass scratch.

## Placement and pressure

1. A full stripe goes to the original member-run path. For a request that
   finishes a previous tail and leaves another one, only the new residual
   tail is eligible for scratch. A RAM batch still in the FIFO becomes
   eligible at installation. A seal or reset retires the old reservation.
2. The RAID read view already retains one current tail per zone to serve
   reads, join later appends and populate checkpoints. Keep it immutable
   after installation. Replace the ordinary second RAM copy of its pending
   journal bytes with a scratch patch. If the generation and sealed count
   still match the prior capture, the patch starts at the committed tail
   length. Otherwise it starts at zero.
3. Reserve 4 KiB slots on demand. Each append writes the new suffix,
   rebuilding the final incomplete page from the live view and zeroing
   unused padding. Adjacent pages share transfers up to 64 KiB. A patch
   cannot exceed one native stripe, currently at most 512 KiB.
4. At 75% occupancy, rounded up to the next slot, request a spontaneous
   capture. If a reservation cannot fit, return the entire delta to RAM and
   request the same capture. The first pending patch also sets a deadline
   of `staging_interval` after installation, 50 ms by default. Later writes
   never postpone it. A seal may leave an early capture armed. A threaded
   array handles both triggers on its commit worker. Inline callers must
   service `tick()`. These are scheduling triggers, not latency guarantees.

## Ordering and recovery

Installation under L4 shared and L5 reserves slots and pins the immutable
bytes. Adapter I/O runs after releasing both locks. The allocator lock
protects IDs and counts only. A transfer holds a reference to its patch
until the adapter returns, so a delayed transfer cannot touch a reused
slot. A single nonblocking I/O lock serializes access to adapters without
concurrent write support. A racing append can skip this transfer and catch
up the suffix later. An older transfer cannot shorten a newer one.

A journal capture pins the exact installed read view and detaches the
patch under the zone lock. Subsequent appends begin a separate delta.
After releasing L4, read back the patch and compare every meaningful
byte to its pinned view. A busy device, an incomplete transfer or a
maintenance capture retaining L4 uses the full RAM delta directly. On
adapter error, short read or disagreement, disable scratch for that array
instance and reconstruct the full delta from RAM. No unverified bytes
enter a journal group. Checkpoints can always encode the installed view
directly into the alternate protected tail slots.

FLUSH still forces all covered volatile member batches and waits for the
durable cut. FUA bypasses scratch for the current request and includes
earlier dependencies. The existing member flush barrier precedes the
replicated journal writes. A superseding checkpoint covers the captured
state. Filesystem sync must first drain its own dependencies and wait for
this array boundary. Scratch never participates in the durability quorum.
An HDD publication failure still fails the barrier and poisons the array.
Assembly replays only member checkpoints, journal groups and referenced
tail slots. Ordinary unsynced writes can be lost on a process or power cut.

## Verification and interpretation

[Array tests](../../tests/array/raid_staging_test.cpp) cover all four
layouts, loss and corruption of scratch, member cuts, pressure and age,
concurrent capture, reset, checkpoint and cache-free reassembly.
The [direct-I/O CLI test](../../tests/integration/native-stripe-stage.py)
adds exclusive file creation, disjoint 64 KiB transfers and cache removal
between processes. Run it with a write-back build of `shora` on a temporary
filesystem supporting direct I/O.
The [paired benchmark](../../benchmarks/raid-staging.cpp) separates host
times from the HDD timing model. Its simulated scratch has no measured
Optane service time. Equal flush boundaries can yield identical HDD bytes
with either placement. Staging alone does not imply a speedup.

`concurrency_stats()` exposes logical patch bytes successfully sent to
scratch, incoming bytes that go directly into sealed stripes, attempted
read/write calls, current and peak allocated bytes including padding,
contention skips, fault and corruption latches, and spontaneous drain
triggers by cause. Slot occupancy includes transfers that outlive their
capture. Bypass and staged byte counts exclude RAM-only fallback tails.

## FLUSH during member replacement

Two FLUSH callers can observe the same batch. Only its submitter
owns the I/O. The other thread may be descheduled after inspecting
the FIFO. A member replacement can finish draining the batch and
rebuild the zone table before the observer resumes.

Size the per-zone round counters under the same shared state lock as
the scan. Take a fresh reference to the zone under that lock when
checking the FIFO. Before waiting for another issuer, register a
temporary operation under the state lock. The administrative job's
final quiescence check then covers the condition variable and the
subsequent installation. Release that operation before progressing
own tickets or running their callbacks. Ordinary admission can be
closed while a job drains, so the observer follows the same lock
order as a batch forced by a FLUSH.

The [replacement regression](../../tests/array/concurrency_test.cpp)
pauses the observer, completes the submitter, enrolls a replacement,
then resumes the observer and verifies the data after rebuild.
This lifetime rule also applies without an external stage.
