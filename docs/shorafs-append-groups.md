# Grouping large shoraFS appends

A writable Format 3 mount can use `--pipeline-writes --append-window-mib 4`.
Choose a whole number from 2 through 8. Without the new option complete
1 MiB appends still go straight to the filesystem. A window trades extra
copying and deferred work for larger requests to the member disks.
The [member encoding comparison](s6-direct-write.md) measures the
per-call CPU cost with the window disabled.
The [deferred CLOSE experiment](shorafs-band-close.md) keeps the same
request sizes and reduces physical zone commands on consecutive writes.
The [hardware campaign](s6-hardware.md) runs an earlier binary with no
such window. Its first RAID10 T1 pass recorded no file staging writes
during the two sequential passes and no grouped appends.

## Contract

A window accepts contiguous, page-aligned writes at EOF, at least 128 KiB
and smaller than the selected limit. The existing 8 MiB overwrite budget
and GC thresholds stay unchanged. A different inode, discontinuity, full
window or change between overwrite and append drains the previous group.
The normal space and metadata checks can shorten a group or send a request
directly. Readers see the buffered bytes. Sync drains the pending tail
before acknowledging durability. Nothing in RAM is required after sync.

This is a write-back option. Format 2, read-only mounts, per-request
durability and a write pipeline without adequate space cannot use the
fast path. The mount rejects a missing pipeline and invalid sizes.
A 1 MiB application write can reach FUSE as multiple short, unaligned
parts. In the guest, five ordinary Python buffers produced ten write
callbacks and bypassed the large window. The [mounted test](../tests/integration/shorafs.py)
uses page-aligned buffers. It checks pending reads and all 5 MiB after
a read-only remount. The [recovery test](../tests/fs/tree_test.cpp)
cuts a 3 MiB group and its following sync and checkpoint at 42 events.
Four fault types and three persistence policies give 504 recovery checks.
Before sync the file must contain the previous prefix or the entire group.
After sync it must contain the group.

## One ticket for a large extent group

A 5–8 MiB window used to exceed the 4 MiB limit for indexed writes.
The limit allows up to 1,024 translated 4 KiB mappings. Splitting off
data-only prefix tickets interrupted [deferred CLOSE](shorafs-band-close.md)
between consecutive groups. A 6 MiB RAID5 group also acquired intermediate
partial stripes even though 6 MiB is exactly 32 full 192 KiB stripes.

The v9 pipeline can now issue a preflighted Format 3 EOF group as one
ticket. The actual extent edit must fit 1,024 index changes. Checksums,
including a possible carried tail, must fit 64 keys. Physical buffers and
queue slots are charged at the existing limits. The normal pipeline handles
groups that miss those bounds. The change keeps the checks for a single
zone, a lease, read-time verification and write-back operation. No extra
window is enabled. The ticket owns the encoded buffers and waits for
member completion before installing the edit. Same-zone writes still
enter each drive in order.

The [8 MiB interruption test](../tests/fs/tree_test.cpp) covers 50
events, four fault types and three volatile persistence policies for
600 cold opens. A separate [member failure test](../tests/fs/v9_test.cpp)
fails the second 2 MiB piece on each drive in turn. The failed mount
refuses further syncs. Cold recovery retains the acknowledged prefix.
The test also covers mixed adapter transfer limits and falls back to
multiple tickets with a single queue slot or a write budget that fits
the member runs but leaves no room for a tail.

The [paired counters](../benchmarks/results/s6-append-queue.csv) use the
same benchmark driver against f4b84a067a and the updated library.
Each row writes 129 MiB with both staging devices enabled, then syncs
and performs a full cold byte comparison after simulated volatile loss
and removal of the staging devices. The ordered rows below enable
deferred CLOSE and advertise the Linux adapter's 16 MiB queue limit.
The four layouts matched each other on data tickets, queued writes
and CLOSE counts at 4, 6 and 8 MiB in this ordered configuration.

| Window, MiB | Data tickets | Queued member writes | CLOSE | RAID5 stripe staging, bytes |
|---:|---:|---:|---:|---:|
| Off | 129 | 516 | 4 (12 on RAID5) | 8,454,144 |
| 4 | 33 | 132 | 4 | 2,162,688 |
| 6 | 43 → 22 | 172 → 88 | 84 → 4 | 2,752,512 → 0 |
| 8 | 33 → 17 | 132 → 68 | 64 → 4 | 2,162,688 → 1,114,112 |

Of 64 pairs including swapped requests and a 2 MiB adapter control,
24 reduced ticket and CLOSE counts, and 19 reduced queued writes.
Data bytes, FLUSH, FUA, journal transactions and checkpoint counts
matched in every pair. A 2 MiB adapter still needs two writes for a
4 MiB member run. With that limit, ordered RAID10 at 8 MiB kept 132
queued writes and reduced CLOSE from 64 to 4.

Counters come from sparse simulation with no FUSE scheduling or background
commit timer. The counted adapter executes each request over 2 MiB
as two smaller writes, counted as one queued write. Kernel splits and
hardware concurrency are unmeasured. The software queue peak counts
issued requests whose completions have not been processed. It cannot
determine device queue depth or throughput. Test 4 and 6 MiB on hardware
before selecting a default, including per-call tail latency and final sync.

## Earlier measurements before single-ticket groups

The [benchmark](../benchmarks/shorafs-append-groups.cpp) sends 129 writes
of 1 MiB followed by sync. It checks every byte again with volatile data
and both scratch devices discarded. The [128 cases](../benchmarks/results/s6-append-groups.csv)
cover RAID0, RAID10, RAID5 and RAID6 with four simulated members each,
64 KiB stripe units, 40 data zones and a 64 MiB split cache. Run each
layout with and without 512 MiB each of file and stripe staging, in order
and with one pair of neighbours swapped every 16 requests. In both modes
the file stage accepted zero bytes. Every window preserved the total
member data bytes of its control.

| RAID10 ordered window, MiB | Groups | Data writes | Zone reports | Model elapsed, ms | Write P99, ms | Last sync, ms |
|---:|---:|---:|---:|---:|---:|---:|
| Off | 0 | 516 | 1,036 | 345.197 | 2.483 | 16.746 |
| 2 | 65 | 260 | 524 | 319.597 | 4.567 | 19.230 |
| 3 | 43 | 172 | 348 | 310.796 | 6.650 | 16.746 |
| 4 | 33 | 132 | 268 | 306.797 | 8.733 | 19.230 |
| 5 | 26 | 204 | 212 | 306.497 | 10.917 | 25.480 |
| 6 | 22 | 172 | 180 | 304.497 | 13.000 | 23.396 |
| 7 | 19 | 148 | 156 | 302.996 | 15.083 | 23.396 |
| 8 | 17 | 132 | 140 | 301.997 | 17.167 | 19.230 |

These rows have staging enabled. With swapped neighbours, 4 MiB needed
192 data writes and 388 reports. In ordered RAID5 a 3 MiB group contains
16 whole stripes. It avoided all 8,454,144 bytes of temporary **RAID**
staging seen without grouping. A 4 MiB group still staged 2,162,688
bytes there. Longer windows can split at lower-layer transfer limits.

The [timing model](../include/tau/shora/device/timed_device.hpp) charges
the member commands and overlaps independent disks. Each call finishes
before the next one starts. File staging CPU costs, FUSE scheduling,
external device latency and the NAS queue depth are outside this model.
P99 is the 128th sorted sample out of 129. The increased per-call tail
on RAID10 is a reason to keep this optional and measure real queues
before selecting a default.

```sh
xmake f -m release --benchmarks=y
xmake build shora_fs_append_groups
xmake run shora_fs_append_groups
xmake run shora_fs_append_groups --queued-runs
```
