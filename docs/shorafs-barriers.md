# Small synchronous writes on native v9

## One operation

[The benchmark](../benchmarks/shorafs-barriers.cpp) starts each case from
a synced file on four simulated members. It reopens writable, then times
one aligned random 4 KiB overwrite, one 512-byte append or CREATE and
a 4 KiB write, through one file sync. No staging files, log, GC or history
sample. Eight logical zones, 64 KiB units, 4 MiB rings, 512 metadata pages.
The seed occupies one stripe (tail case) or one stripe less 4 KiB (seal
case). For append the last page has 512 live bytes and 3,584 zero bytes.
The overwrite uses MT19937 seed 620 and an interior page. Setup, recovery
and the read-only check after dropping the caches are outside the timer.

Each row applies to all three operations on Formats 3 and 4, before
and after. Slots start at zero. RAID10 uses pair LSN mod 2 (here 1).
RAID5 and RAID6 start at LSN mod 4 (here 3) and wrap. Parity is fixed.
Sizes are per member in KiB.

| Layout | Path | Slot 0 | Slot 1 | Slot 2 | Slot 3 | Parallel rounds | Shared barriers |
|---|---|---|---|---|---|---:|---:|
| RAID10 | tail | – | J8 | – | J8 | 1 | 2 |
| RAID5 | tail | J8 | – | – | J8 | 1 | 2 |
| RAID6 | tail | J8 | J8 | – | J8 | 1 | 3 |
| RAID10 | seal | D0 F | D1 F J4 | D0 F | D1 F J4 | 2 | 6 |
| RAID5 | seal | D0 F J4 | D1 F | D2 F | P F J4 | 2 | 6 |
| RAID6 | seal | D0 F J4 | D1 F J4 | P F | Q F J4 | 2 | 7 |

1. On a seal, each file member buffers a 4 KiB pointer record followed
   by a 64 KiB data shard D or parity P/Q. All four slots run in one
   batch. The array joins them, issues CLOSE on all slots and waits.
   Originally CLOSE rewrote the pointer (another 4 KiB).
   Neither step issues a barrier. F is a zero-byte whole-member FLUSH.
   All four run together and all must succeed before any J.
2. J is one journal write with FUA, including header, final-group flag,
   zone delta, filesystem edit and alignment padding. A partial stripe
   adds a 4 KiB tail patch, including the old prefix and EOF padding
   on append. It needs no D, CLOSE, F or separate tail slot. A seal
   carries shard checksums instead. CREATE and first write are two edits
   captured together here. All J run together. Sync waits for every copy.
   Scheduled files use RWF_DSYNC or a write and fsync on rejection.
   The tail writes 16 KiB total (24 on RAID6). Including pointer records,
   a regular-file seal went from 296 to 280 KiB (300 to 284 on RAID6).
3. A clean follow-up sync has no commands. Ring or overlay pressure can
   substitute a checkpoint. On shared file views the page flush also
   covers dirty data. Verification precedes durable certificates and
   ring reuse. A non-inline root also invalidates the alternate bank
   before preparing shards. None of these 36 cases checkpointed.

## Latency

The [timing model](../benchmarks/README.md#native-timing-model-rfc-0023-s1-3)
charges 8 ms per seek, 4.2 ms per FUA or dirty FLUSH, 100 µs per command
and 240 MiB/s transfer. It includes zone commands and reports, excluding
emulator pointer records, host time and FUSE. Results in ms for both
formats and all three layouts follow.

| Operation | Tail before | Tail after | Seal before and after |
|---|---:|---:|---:|
| Overwrite | 20.693 | 20.693 | 26.577 |
| Append | 29.053 | 20.693 | 26.577 |
| Create and write | 12.333 | 12.333 | 26.577 |

On the tail path, overwrite reads one 64 KiB checksum interval from slot 0
(2 on RAID5). The append used to read one for page alignment, then
the same interval to split the old extent. On RAID10 it read slot 1
then 3, RAID5 slot 2 twice and RAID6 slot 1 twice. The second read
depended on the first even on mirrors. Reuse saves one seek, command
and transfer here. Create needs no read. In the seal cases the old
page is still in the recovered tail and no member read is needed.

Separate wall runs use the threaded engine and sleep 10 ms for each
FLUSH and FUA, independently or under one shared lock. These runs include
host scheduling and CPU time with no seek or transfer delay. The
[per-case results](../benchmarks/results/shorafs-barriers.csv) give
medians in ns. Four pairs ran sequentially, two in each order, with
five trials per case. Two more pairs ran the binaries concurrently
on separate arrays to sample the same host load. The table gives
median ms before → after across three operations and two formats
(120 samples per revision sequentially, 60 concurrently).

| Layout | Path | Parallel | Shared | Concurrent, parallel | Concurrent, shared |
|---|---|---:|---:|---:|---:|
| RAID10 | tail | 10.474 → 15.323 | 20.565 → 23.426 | 10.948 → 11.275 | 21.393 → 21.076 |
| RAID10 | seal | 20.986 → 25.863 | 61.398 → 66.661 | 24.696 → 23.161 | 65.308 → 65.509 |
| RAID5 | tail | 10.497 → 13.688 | 20.649 → 23.383 | 11.857 → 12.136 | 21.518 → 21.845 |
| RAID5 | seal | 21.639 → 25.661 | 63.771 → 66.729 | 23.971 → 23.987 | 64.545 → 64.801 |
| RAID6 | tail | 10.750 → 13.125 | 30.819 → 32.709 | 10.762 → 10.691 | 31.013 → 30.992 |
| RAID6 | seal | 21.361 → 25.125 | 71.829 → 76.327 | 21.717 → 21.628 | 72.377 → 72.305 |

The later code was slower in the sequential comparison. The difference
did not hold consistently under concurrent load. There is no demonstrated
wall-time gain.

Four independent members cost one 10 ms wait on a tail and two on a
seal. Serializing the same commands adds 10 and 40 ms respectively
(20 and 50 on RAID6). This assumes a separate service time per file.
A host filesystem can merge flushes or add its own journal and seek
costs. These measurements cannot apportion the latency of a mounted
hard disk or establish a lead over RAID+XFS.

## Ordering and recovery

One parallel persistence round is the minimum for a dirty tail. Losing
all volatile caches without it can erase the edit. Any complete verified
copy can replay it. A torn or absent last group with no surviving valid
copy leaves the predecessor. Success needs both members of a mirror
pair, two RAID5 members or three RAID6 members so every permitted
survivor set has a copy.

A seal needs two rounds under [J1–J4](durability.md). FUA covers only
its range. Even writing journal bytes before a combined file flush can
leave a valid group on one member with other shards still volatile.
Independent loss plus permitted missing members can then leave too few
shards to reconstruct the published stripe. With F before J, a cut
during data or FLUSH leaves the previous mapping and tail. Advanced
pointers trigger remap before reuse. During J either the old state or
the complete edit can survive, with every referenced shard durable.
The header and payload CRCs, epoch, LSN chain and transaction end
distinguish them. Any reported commit failure still poisons the array.

The file emulator now keeps OPEN and CLOSE in memory. Neither moves
the write pointer. Reopen already converts open states to closed or
empty according to that pointer. A cut before or after CLOSE therefore
has the same outcomes. The last write's pending slot, flush mark and
other durable slot stay intact. Reset and finish still wait for both
flushes. No barrier changes in either path.

Alignment can now pass one verified interval of at most 64 KiB to
the split during the same write. Reuse requires the same LBA, length
and filesystem transaction. An intervening GC publication invalidates
it. Both users validate the zone generation and check the current CRC
proof. This changes no persistence state.

The native commit lock rechecks the durable target. One sync covers
all earlier writes, including those to other files. The mount guard
serializes mutations and syncs. An intervening edit needs new coverage.
O_SYNC and O_DSYNC wait under the guard, so they cannot batch later
writes without a change to admission.

## Checks

In release write-back mode with `--benchmarks=y --shorafs=y`, build
`shora_fs_barriers`, `shora_tests`, `shora`, `shorafs` and `shorafs_dispatch`.
Run the benchmark without arguments for raw per-slot CSV. Run the test
filters `shoraFS sync barriers RAID10`, `shoraFS sync barriers RAID5`,
`shoraFS sync barriers RAID6` and `file zoned`.

The queue trace checks submission of the entire batch before the first
completion and the join before the next batch. Three concurrent native
flushes with one target must share one transaction. The sparse simulator
injects cuts before and after, a 511-byte tear, a drop and an I/O error
at 372 sites, including pointer advances and CLOSE commands. Each dirty
member cache independently survives or disappears. With controls, 11,292
images gave 94,260 healthy and permitted degraded assemblies. Recovery
checks the file contents and names. A successful sync must survive.
Separate file tests compare raw pointer slots and reopen after CLOSE.

With `bin` set to the binary directory, run the following on disposable
regular files. Add `--dispatch` to exercise libfuse over pipes without
a kernel mount. Only the mounted run times the write and sync. Both
kill the writer after sync, check offline and compare on read-only reopen.

```sh
for f in 3 4; do
    python3 tests/integration/shorafs-barriers.py "$bin" --format "$f"
done
```
