# Format 3 cold open

Native assembly reads the selected map slots and walks each radix tree
by level. It sorts up to 65536 references by slot, merges adjacent
pages and assigns runs in turn to present members. A run spans at
most 1 MiB and at most twice the requested bytes including gaps.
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
decoded cache and fit within 65536 filesystem pages or 16384 checksum
pages. At 2048 bytes of record payload per leaf this costs at most
128 MiB and 32 MiB respectively, plus masks, lookup tables and traversal
storage. Other trees, bounded readers and fsck keep demand lookups.
There is no change to checkpoint publication or the media format.

## Counted RAID10 opens

Run `SHORA_MILLION=1 shora_tests "open batches"` for a four-member
v9 image with one 1 MiB extent and 999999 shuffled, separated 4 KiB
writes. The default cache holds 64 pages per tree. Counts include
native assembly in the filesystem totals and exclude separate log
devices. Full check counts cover the filesystem open alone. The CLI
can also scrub the array first. A backward step is a lower starting
offset on the same member.

| Phase | Original metadata calls | Current metadata calls | Backward steps before / after |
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
