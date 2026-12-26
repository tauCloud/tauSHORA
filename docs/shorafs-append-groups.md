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

## Measured member requests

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
```
