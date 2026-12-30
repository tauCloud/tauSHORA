# RAID10 with both stages

Format 4 rejects `--stage` and `--stripe-stage`. The [mount](../apps/shorafs/main.cpp)
allows both on writable Format 3. Neither file survives as a recovery
source. The file stage needs a RAM dirty map and the RAID stage has an
immutable RAM copy. The counts below compare Format 3 with both stages
and ordinary Format 4 on native v9. Neither uses a write log.

## One sync

The [cut test](../tests/fs/barrier_test.cpp) uses the
[small write seeds](shorafs-barriers.md#one-operation), four simulated
members and two 1 MiB scratch devices on the SSD. Pairs are 0/2 and 1/3.
A tail starts after a full 128 KiB stripe. A seal starts one page earlier.
Sizes below are KiB per command. Setup and assembly are excluded.

FUSE CREATE queues the name and inode edit. WRITE calls `shora_fs::write`.
FSYNC and FSYNCDIR call `shora_fs::sync` under the same guard. O_SYNC
and O_DSYNC do this inside WRITE. Sync drains pending appends, drains
dirty file pages and waits for `stripe_array::flush`.
[`edit::publish`](../src/fs/format.cpp) submits the append and mapping
as one ticket. [Installation](../src/array/stripe_io.cpp) selects scratch
or RAM. [Journal capture](../src/array/stripe_journal.cpp) takes the
pending delta. These steps precede the HDD batches, in order.

| Request | Tail before | Tail now | Seal, both |
|---|---|---|---|
| Overwrite 4 | T, R0, S | T, R0 | T |
| Append 0.5 | R1, S | R1, S | — |
| CREATE and write 4 | S | S | — |

- T writes 4 to file scratch at WRITE. Sync reads and verifies those 4.
  Extensions bypass this stage. R0 and R1 read 64 from HDD 0 or 1 to
  split the old extent. Append shares that read with the partial EOF
  page, preserving 512 bytes and padding the new page. A seal finds
  the old bytes in the mounted tail. No index reads occurred.
- S writes 4 to RAID scratch at installation and reads 4 for comparison
  at capture. Neither scratch device receives FLUSH or FUA. Format 4
  omits T and S. When sync drains one dirty file page, its indexed
  write now uses the RAM journal patch, including any earlier pending
  prefix. Larger drains and writes outside sync still use scratch.

The following HDD batches are unchanged for all three cases. Submit
each row in parallel and wait for every member before the next row.

| Path | Command | HDD 0 | HDD 1 | HDD 2 | HDD 3 |
|---|---|---|---|---|---|
| Tail only | Journal FUA | — | 8 | — | 8 |
| Seal only | Buffered shard write | 64 | 64 | 64 | 64 |
| Seal only | Zone CLOSE | yes | yes | yes | yes |
| Seal only | FLUSH | yes | yes | yes | yes |
| Seal only | Journal FUA | — | 4 | — | 4 |

CLOSE releases open-zone resources. FLUSH makes both copies of each
shard durable. A replayable journal copy must never reference volatile
shards, even before acknowledgement. The journal includes the edit,
zone delta and either the tail bytes or the sealed checksums. Its pair
rotates by LSN. One surviving copy must suffice. CREATE shares this
group with the write. A clean second sync issues nothing. These are
engine commands. Linux can implement FUA with a synchronous range write
or a write followed by fsync. Checkpoint, GC, history sampling and
background commits can change this trace.

The current protocol needs one HDD persistence round for tails and
two for seals. Concurrent flushes can share a target. A prior cached
shard removes R0 or R1 on a hit. Neither saves a persistence round. SSD-only
acknowledgement would require a durable replay protocol and a different
[loss contract](durability.md). A bound RFC 0047 log already makes that
trade on Format 3. Losing its only leg can lose acknowledged edits.

## Reads

The [read test](../tests/fs/stage_io_test.cpp) reopens a 64 MiB file
writable. Default caches, 64 KiB units, no FUSE read-ahead. READ checks
the file mapping and proof and updates access time under the mount
guard. For 32 waiting callers the test assigns shuffled intervals in
guard acquisition order (seed 620). Depth counts submitted data commands
awaiting completion. Both formats gave the same counts.

| Demand | Useful | HDD bytes | Commands on 0,1,2,3 | Size in KiB | Peak per disk / array |
|---|---:|---:|---|---:|---:|
| Scan 1 MiB, now | 64 MiB | 64 MiB | 12,12,7,7 | 512–2048 | 3 / 10 |
| Scan 128 KiB, both | 64 MiB | 64 MiB | 13,13,13,13 | 64–2048 | 2 / 8 |
| Scan 4 KiB, before | 64 MiB | 1 GiB | 3843,3905,3904,3842 | 64–512 | 1 / 2 |
| Scan 4 KiB, now | 64 MiB | 64 MiB | 14,11,9,12 | 64–2048 | 1 / 4 |
| 32 distinct 4 KiB, both | 128 KiB | 2 MiB | 8,8,9,7 | 64 | 1 / 1 |
| 16 adjacent pairs, before | 128 KiB | 2 MiB | 8,6,12,6 | 64 | 1 / 1 |
| 16 adjacent pairs, now | 128 KiB | 1 MiB | 4,3,6,3 | 64 | 1 / 1 |

The 4 KiB scan fell from 15,494 to 46 commands. Both copies serve
different reads. No metadata reads intervened with
the default index cache. With four index pages the distinct trace also
issued 8,9,6,8 synchronous 4 KiB reads. A cold page needs its whole
64 KiB proof. Previously a full-shard demand bypassed the cache or
consumed a prefetch. Repeated probes also trained extra mirror streams.
Now the [bounded cache](../src/array/stripe_read.cpp) can retain the
verified shard and repeated probes leave the last cursor alone.
The file proof still checks 1 GiB
in memory for the page scan. Reuse competes with other cache entries.

With four workers, [unlocked fills](shorafs-parallel-reads.md) let
four different member queues reach a barrier together on 32 distinct
cold 4 KiB reads. The serial control reached one. Both formats used
32 commands of 64 KiB each. At depth one, both policies used 32 for
distinct reads and 16 for adjacent pairs.

## Queued scans

The test keeps 16 requests of 1 MiB pending over 256 MiB. Four workers
choose among the oldest four in guard order (seed 620). Format 3 uses
both stages, a clean tier, 64 MiB split cache and default native budgets.
Replay member submissions through the [timing model](../src/device/timed.cpp)
and wait at each batch boundary. Idle time is model elapsed minus disk
busy time. Counts are per disk. Pairs are 0/2 and 1/3.

| Disk | Commands | MiB | KiB per command | Peak depth | Model seeks | Model idle ms |
|---|---:|---:|---:|---:|---:|---:|
| 0 or 1 before | 185 | 105 | 128–2048 | 3 | 131 | 83.2 |
| 2 or 3 before | 24 | 23 | 128–2048 | 2 | 11 | 1401.0 |
| 0 or 1 now | 38 | 67 | 512 or 2048 | 3 | 13 | 12.4 |
| 2 or 3 now | 32 | 61 | 512 or 2048 | 2 | 9 | 70.0 |

With ordered arrivals the old detector issued 142 commands. Gaps in
the run delayed refills and raised this to 418, with only 10 of 173
batches using all four disks. Doubling the window to 16 MiB still
took 312 commands. Tracking the last 32 request positions lets dense
forward runs use the existing 8 MiB window and refill on half-window
boundaries. The same copy policy now gives 140 commands, 124 of them
2 MiB, with all four disks in 29 of 38 batches. Choosing among all
16 requests instead gives 518 commands before and 194 now.

The four-worker trace read and checked 256 MiB both ways, with zero
synchronous index reads. The guard still serializes large requests,
including copies and CRCs. The model excludes this CPU work, FUSE
and drive firmware. It cannot predict mounted throughput.

## Reproduce

Run `shora_tests` with filters `shoraFS stage sync`, `shoraFS sync barriers RAID10`
and `shoraFS stage reads`. The matrix cuts before and after scratch I/O,
drops both files and tests cuts, tears, drops and errors at each member
mutation, including write pointer advances. It varies volatile cache
survival and removes up to one disk per pair. Read passes check that
no persistent event occurs. For the [FUSE test](../tests/integration/shorafs-barriers.py)
use `--format 3 --staged` or `--format 4` after the binary directory.
Add `--dispatch` to use libfuse over pipes.
