# Format 3 cold open

Native assembly reads the selected map slots and walks each radix tree
by level. It sorts up to 65536 references by slot, merges adjacent
pages and assigns runs in turn to present members. A run spans at
most 1 MiB. Fill the shortest gaps first, up to 128 KiB apiece and
at most four times the requested bytes per sorted group.
Each batch holds at most 32 requests and 4 MiB of transfer buffers.
Independent members can overlap. Each completion goes through the
existing page decoder before any child is followed. A bad page falls
back to individual replica reads. Strict scrub still checks every copy.

Inodes, extents and proof records share radix leaves. After journal
replay, the filesystem can read the durable tree again in physical order
and keep its verified records through the logical walk. The replay
overlay takes precedence. This keeps the original link, slot, checksum
and ownership checks in order. Read-only and writable mounts verify file
bytes on access. Only a full check needs the extra checksum scan to read
all live extents. Logged replay retains its existing data checks.

The temporary scan covers trees of at least 32 pages that exceed the
decoded cache and fit within 262144 filesystem pages or 65536 checksum
pages. At 2048 bytes per leaf this costs at most 512 MiB and 128 MiB
respectively, plus masks, lookup tables and traversal storage. Larger
trees and bounded readers keep demand lookups. A logged delta table
already holds the live records and prefetches groups of 1024 leaves.

## Offline checks

The replica walk follows the durable root. It sorts up to 65536 child
references per depth (at most 11 levels), with one bit per arena page
for duplicate detection. Each run reads every present member together,
up to 2 MiB each and 8 MiB total. On a failed run only that member's
requested pages are retried individually. Each page must match its
parent and the other copies. A cached canonical image still needs an
exact match on media. Conflicting valid replicas preclude repair.
Maintenance rechecks the damaged path before publishing a replacement.

Stripe audit and scrub read up to 1 MiB per member at once and check
each shard and reconstructed stripe separately. Format 3 check and
fsck sort up to 4194304 checksum intervals (128 MiB) by volume LBA.
They combine neighbouring intervals within a zone up to 1 MiB, crossing
gaps up to 64 KiB with at most 25% extra bytes. Longer existing proofs
are read in pieces. Fsck retains at most 16384 checkpoint chains per
batch and requires the whole extent CRC before repairing partial CRCs.

Detach checks the bound predecessor, checks the new replicas and stripes
after each publication (including a delta fold), verifies both final
banks and opens the ordinary filesystem for a full check. These checks
cover different durable states. Publication, recovery and the media
format are unchanged.

### Fragmented RAID10 fixture

Build with benchmarks enabled and run `shora_fs_offline 2048`. One
2 GiB file on four v9 members with HC620 zones, a 64 KiB unit and one
4 GiB log with 512-byte framing. Seed 620 selects 183488 distinct 4 KiB
overwrites (35%, rounded down to groups of 32). Installing them leaves
302669 extents and 10049 file index pages. Each operation opens fresh
handles. Fsck includes the preliminary array scrub.

| Operation | HDD commands before / after | MiB read before / after | Model seconds before / after |
|---|---:|---:|---:|
| Log detach | 222694 / 18973 | 17791.5 / 17680.5 | 154.18 / 32.02 |
| Fsck | 907375 / 11492 | 25661.5 / 9066.0 | 4770.98 / 27.91 |
| Ordinary mount | 4709 / 1129 | 122.1 / 245.8 | 12.14 / 3.24 |
| Logged mount | 2397 / 606 | 65.7 / 127.5 | 6.18 / 1.73 |
| Native audit | 143130 / 8317 | 5799.3 / 6135.4 | 204.63 / 13.35 |
| Log bind | 112584 / 9828 | 8927.1 / 8902.5 | 80.27 / 16.97 |

The [drive model](../benchmarks/log-timing.hpp) uses 250 MiB/s,
10 ms seeks and 100 µs per command. Increasing member numbers can
overlap. Times exclude CPU and log service. Mount reads more gap bytes
to save seeks. Detach fits its 65536-page decoded cache here. The
separate native audit uses the 64-page cache and reduces single-page
metadata reads from 53712 to 1064. These are simulated members.

## Earlier RAID10 open measurements

Run `SHORA_MILLION=1 shora_tests "open batches"` for a four-member
v9 image with one 1 MiB extent and 999999 shuffled, separated 4 KiB
writes. The default cache holds 64 pages per tree. Counts include
native assembly in the filesystem totals and exclude separate log
devices. Full check counts cover the filesystem open alone. The CLI
can also scrub the array first. A backward step is a lower starting
offset on the same member.

| Phase | Original metadata calls | First batched implementation | Backward steps before / after |
|---|---:|---:|---:|
| Native | 2138 | 1655 | 37 / 29 |
| Read-only mount | 3736805 | 3120 | 2064086 / 35 |
| Full check | 3736805 | 3277 | 2064086 / 46 |
| Logged read-only | 1973259 | 3154 | 985966 / 55 |

The original read-only mount used the full check. The mount now makes
zero file data calls and the full check makes 1000000.
The seeded queue trace had 91 native and 165 total read-only submission
groups, plus 32 direct calls in each case. Groups wait for verified
parents and bounded buffers. Selection and journal reads still issue
directly. The logged session owns its queues, so its call count gives
an upper bound on serial metadata waits. Member overlap rose from one
to four. A group can contain multiple requests for one disk. These
counters do not measure HDD latency.

With `SHORA_OVERWRITES=1` instead, 180000 random 4 KiB overwrites of
a 32 GiB file produced 356298 extents. Ordinary read-only open made
6153 member metadata calls in 228 groups plus 36 direct reads. Logged
read-only open made 6187 member metadata calls. Both overlapped all four
members and made zero data calls. The full check made 6179 metadata calls
and 435077 data calls.

The filesystem index took 3045 reads per pass for 16069 pages after
the overwrites and 1465 for 31749 pages in the million-extent case.
Building the latter wrote 2170605 filesystem pages in 95295 transfers
on one member. Capture already orders dirty pages by level and prefix.
One experiment would use actual free space to trigger the existing
long-run search, keeping the same dirty set and CoW reserve. It would
need to measure fragmentation on later fills.
