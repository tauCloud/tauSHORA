# RFC 0020: Checkpointed recovery for protected block mappings

Status: validated on the documented simulator and VM profiles. Opt-in block format version 3;
versions 1 and 2 remain readable and retain their original recovery algorithm.
No in-place conversion or live translated-volume growth is introduced.

## Problem and bound

Version 2 keeps mapping pages and their cache bounded, but reconstructs segment
occupancy by scanning historical data records, then walking every logical LBA.
A large sparse volume therefore has an unnecessarily long block-layer startup.

Version 3 publishes segment summaries with each protected mapping root. Clean
BlockVolume recovery reads no historical records. Interrupted publication reads
at most one native append: 32 records, each containing one metadata sector and
4096 payload bytes. This is a bound on BlockVolume record reads, not total
assembly time or native I/O. NativeArray recovery, checkpoint quorum selection,
checksum/index page traversal and device repair retain their existing costs.
Full scrub remains a separate explicit operation.

## Protected context

The block header selects version 3. Its paged mapping root context contains:

- Magic `tauSHORA-block-recovery`, summary version 1, volume name and block count.
- Last published record sequence, sector size, record sectors, slots per segment
  and number of zones, including the header zone.
- For every zone: native generation (u64), used slots (u32), live slots (u32).

The summary supports at most 1024 zones. Header-zone used/live counts are zero.
Every live count is at most its used count, every used count fits the segment,
and the sum of live counts matches the paged map's population. Tombstones count
as live mapped records until a later version replaces them.

PagedIndex's context limit increases from 4096 to 32768 bytes. Embedded native
roots admit that context plus 4096 bytes of fixed framing allowance. Native
publication and member replacement reserve the greater of the original 8192
bytes or the root's actual size, preserving the original reserve for older
small roots. Before writing a
new block-volume header, formatting publishes the complete fixed-size summary
in the protected native checkpoint. Subsequent block appends cannot enlarge it.
An interrupted format with an empty map and either an empty context or the exact
initial summary can be retried. A durable header can instead be reopened.
Older readers reject block version 3; this is an explicit opt-in format change.

## Publication and reclamation

BlockVolume computes the next occupancy, live counts and mapping changes before
appending. When the records and map belong to one RAID group, the native zone
pointer and recovery summary become visible together in one checkpoint. For a
foreign data group, its append commits before the anchor publishes the summary.
RAM state advances after publication. Any uncertain write fences the instance
until reopen. The recovery procedure also accepts older media with a committed
append beyond the map watermark.

GC publishes each copied record through that same path before resetting a
zero-live victim. The reset can follow the last root publication, so recovery
accepts a generation increase of exactly one only when the summary had nonzero
used slots and zero live slots. The recovered used count starts at zero. A
second reset of that segment cannot occur legally before a new acknowledged
append has published the intervening generation.

## Recovery and validation

Recovery validates identity, geometry, population and generation summaries
against native zone reports. The native write pointer may lead the summary in
only one zone and by at most 32 whole records. Their sequence numbers must be
contiguous after the watermark, and their LBAs must be distinct within the
batch. Record framing, CRC, data CRC, bounds and tombstone contents are checked.
Each predecessor must fit the published map and committed segment occupancy.

A healthy writable instance atomically publishes the recovered overlay and
updated summary before accepting new writes. A read-only or degraded instance
keeps the overlay in RAM, bounded by the same 32 records. A later healthy reopen
replays and publishes it. Replaying a valid but unacknowledged native suffix may
expose its new values, as permitted by the existing write acknowledgement model.

Normal reads validate mapping sequence and committed address bounds. Scrub
walks the complete logical map, verifies the referenced records, recomputes live
counts and compares them with the summary. Startup intentionally does not scan
all historical records or prove every unused mapping value against data; silent
corruption detection on those paths belongs to protected page verification,
subsequent reads and full scrub.

## Interface and qualification

```
taushora block-create-checkpointed ID BLOCKS MEMBER...
taushora pool-block-create-checkpointed ID BLOCKS GROUPS
```

Existing inspect commands report `checkpointed_recovery` and
`recovery_records_read`. The latter counts records decoded during this
BlockVolume open, excluding underlying native/index recovery and later reads.

Tests cover clean restart, GC, replacement, sparse capacity beyond the legacy
RAM-map limit, concurrent access, separate-process file members, one-append
replay and malformed summaries. The array and pool interruption matrices, two kernel profiles, Clang sanitizers
and static GCC ASan/UBSan results are recorded in the [validation matrix](../vm-validation.md#checkpointed-block-recovery).
The dynamic GCC runtime failure and the separate source snapshots are listed there.

### Joined write and read path on four-member HC620 hardware

A writable single-group export can combine already queued adjacent requests with
identical write flags. The batch must fit a single segment and one mapping
transaction (64 records, 256 KiB). Each completion follows the common durable
root. A flush, read, discard, flag change, or nonadjacent address ends the
write prefix. Cross-group writes and requests that require GC take the existing
bounded path. The 32-record limit on recovery of an independently committed
native suffix still applies. A joined write publishes data and mapping together,
so it cannot create a larger suffix.

On a small joined root the Store writes the full checkpoint payload inside its
replicated, framed certificate sector. Descriptor feature bits are 3 for this
encoding and 1 for prepared shards. Existing media can be opened directly by
this implementation. Older binaries reject the new feature as soon as such a
sector is present. Operators upgrading a writable pool must also upgrade its
recovery tools. Larger roots use the prepared-shard protocol.

Before publishing the certificate, every member persists and verifies the new
COW pages and tail. When the data and metadata adapters share the same open
Linux block-device descriptor, the checkpoint also appends its completed stripes
before that member's flush and verifies those bytes afterward. All member
preparations finish before any member publishes a certificate. A torn certificate
does not pass the outer record CRC. Partial publication can recover the complete
new root read-only, subject to the RAID member budget. Writable assembly requires
all current members to have matching certificates. A retained open physical band
can serve another append to that band. Switching bands, explicit close, finish,
reset and recovery reclaim the open-zone budget.

A healthy 4 KiB read whose record fits in a sealed shard can read the header and
payload directly. On 4Kn the transfer is 8 KiB. The protected map supplies its
expected checksum, LBA and sequence. Failed validation or a missing member
uses the existing locked path with shard checksum verification and parity
reconstruction. The ublk worker may issue up to eight consecutive small reads
concurrently. It joins them before servicing subsequent mutations. Full scrub
continues to check data, parity, indexes and segment accounting.
