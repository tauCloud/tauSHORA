# S6 · RAID10 sequential reads

[Earlier measurements](shorafs-read-sequence.zh-CN.md) ·
[Contiguous-run traces](../benchmarks/results/s6-read-sequence.csv) ·
[Queued scans](shorafs-stage-io.md#queued-scans) ·
[Probe](../benchmarks/shorafs-read-sequence.cpp) ·
[RAID6 experiment](s6-raid6-read-order.md)

Four 7200 rpm SMR drives in two mirror pairs gave 387 MiB/s on a
32 GiB file, against 583 MiB/s for XFS on md RAID10. The job used
1 MiB sequential direct reads at QD16, 64 KiB units, an 8 MiB window
and 64 MiB stripe cache. Each drive read about 97 MiB/s in 50–80
commands/s of 1.2–2 MiB. Several consecutive commands can form one
run. Those counters alone cannot establish the skip distances.

## Calibration

The [disk model](../tests/support/read_timing.hpp) assumes 225 MiB/s
per drive, 0.1 ms per command and 8 ms for initial positioning or
reversal. Forward gaps cost the smaller of gap bytes at streaming
speed and a 1.5 ms seek, 0.5 ms settling and half a turn (4.17 ms).
The crossover is 1.39 MiB. These are assumptions for a 14 TB disk.
Other timing tests retain the fixed seek by default.

The probe verifies cold Format 3 reads on four simulated v9 members.
It approximates guard order by picking among the oldest four of 16
pending requests (seed 620). Data commands on one disk serialize.
Each batch waits for its slowest disk. The model excludes metadata,
CPU, FUSE and firmware.

With the old policy a 512 MiB replay gave 694.7 MiB/s (+79.5%).
The unexplained 586 ms over 70 nonempty batches comes to 8.37 ms
each. Charging one turn per batch (`fit_ns`) gives 387.8 MiB/s (+0.2%).
On the full 32 GiB replay, the disk model alone gave 739.6 MiB/s
(+91.1%). The same adjustment gave 415.4 MiB/s (+7.3%), 52–53
commands/s per disk, 1.96–1.97 MiB each and 103–104 MiB/s per disk.
The adjustment is a fit to one hardware result. The missing time
could instead scale with bytes. Neither the cause nor a hardware
speedup is established.

## Run length and refill

Once the gap costs a seek, doubling a run halves the seek cost per
byte. With four balanced disks, 2 MiB commands and one equal gap per
run, the disk model gives 820, 853 and 871 MiB/s for 16, 32 and 64 MiB
runs per disk. Zone ends, startup and batch waits reduce these rates.

For sealed RAID10 requests a whole number of stripes long, from 1 MiB
through a quarter of the window, the [reader](../src/array/stripe_read.cpp)
tracks 32 positions. It requires forward progress, density and adjacent
demands. Exact continuations take priority over bridging gaps. If two
scans overlap within 32 requests, only the leading one can refill.
A refill stops at the next recent stream or the sealed end.

An 8 MiB append window can carry a partial stripe through every group.
For example, after a 196 KiB prefix, an interior 1 MiB file read checks
17 shards of 64 KiB. The tree submits 1 MiB starting on the second
shard of a stripe, then 64 KiB. Requiring stripe-aligned starts excluded
the large request. The short read overlapped the next request and
interrupted training. With large callbacks serialized, the same idle
copy could win each successive demand.

The reader rounds down only the prediction and ignores a contiguous
suffix up to 64 KiB for training. While such suffixes arrive, writable
mounts keep verified shared edges in the stripe cache for reordered
requests, as well as clipped final fragments. Each file read still
verifies its whole checksum interval.

With the 196 KiB prefix, the ordered 32 GiB replay went from 285 to
784 MiB/s in the disk model. Batches using all four members went from
0 of 65,535 to 4,032 of 4,480. Picking among the oldest four gave
752 MiB/s. Neither new run fetched a shard twice.

The first pair covers up to 4 MiB of logical data per copy. With eight
recent positions, subsequent spans double to half the active stream's
cache share, capped at 256 MiB. Each of two data members reads half
a span. The other half of the cache covers forward lookahead and late
requests. Refills normally issue half a window per copy, rounded down
to stripes, with both copies charged to the in-flight budget. A jump
can refill both halves. Member commands remain at most 2 MiB.

The [guard test](../tests/fs/stage_io_test.cpp) stops member callbacks
until both demand disks, then all four refill disks, have entered.
After training, ordered 1 MiB requests hit the cache through the end.
Four interleaved streams shared 64 MiB with 4 MiB runs per disk.
The guard still serializes filesystem calls. Refills are synchronous.
Idle time on hardware remains unknown.

## Replay results

Before and after the change, at default budgets on 512 MiB. Rates
are disk-model MiB/s before the RAID10 adjustment. Gaps count
noncontiguous commands on the same member.

| Layout | Commands | Gaps | MiB/s |
|---|---:|---:|---:|
| RAID0 | 1636 / 1636 | 1236 / 1236 | 242 / 242 |
| RAID10 | 268 / 268 | 72 / 46 | 695 / 748 |
| RAID5 | 1518 / 1518 | 1296 / 1296 | 148 / 148 |
| RAID6 | 1010 / 1010 | 862 / 862 | 129 / 129 |

RAID0, RAID5 and RAID6 also matched for ordered arrivals and selection
among all 16. With all 16, RAID10 at 64 MiB cache and 32 MiB window
read 523 MiB for 512 MiB demanded. Reverse and ten random permutations
of the 256 MiB probe triggered no prefetches. Shuffling within 16 raised
mean commands from 206.6 to 209.2 and reduced gaps from 131.8 to 124.2.

## RAID10 budgets

In the 512 MiB sweep the largest tested window at each budget won
with one turn per batch. The table replays those choices and the
defaults on 32 GiB. Runs give target and mean contiguous MiB per disk
after the change. Peak is the observed stripe cache in MiB.

The old default took 44.304 s in the disk model, leaving 40.368 s
unexplained against hardware. Two alternative fits use this full run.
The batch estimate adds 9.73 ms per nonempty batch. The byte estimate
adds 40.368 s per 32 GiB. Rates are before / after in MiB/s.

| Cache / window MiB | Run | Peak | Disk only | Per batch | Per byte |
|---|---:|---:|---:|---:|---:|
| 64 / 8 | 16 / 13.2 | 43 | 740 / 790 | 387 / 401 | 387 / 400 |
| 64 / 32 | 16 / 13.7 | 59 | 719 / 794 | 584 / 628 | 381 / 401 |
| 128 / 64 | 32 / 22.9 | 115 | 738 / 816 | 657 / 710 | 386 / 407 |
| 256 / 64 | 64 / 32.6 | 195 | 686 / 822 | 609 / 715 | 372 / 409 |

At 64 / 8 the gap count fell from 4308 to 2486. At 128 / 64 all four
members took work in 556 of 617 batches. Modeled idle time was
2.0–3.3% per disk before adding any unexplained delay. Every row
read exactly 32 GiB from members.

On disk, hold `--read-inflight-bytes 67108864` fixed. With
`--stripe-cache-bytes 67108864`, compare `--readahead-window 8388608`
and `33554432`. Then try `--readahead-window 67108864` with
`--stripe-cache-bytes 134217728` and `268435456`. The last doubling
adds under 5 MiB/s in either fit. Keep the defaults pending hardware
traces of member offsets and time between batches.

## Reproduce

Build with benchmarks and shoraFS enabled. Set `bin` to the release
binary directory. The sweep uses 4, 8, 16, 32 and 64 MiB windows up to
half the cache. To repeat the control, link the same probe and timing
model with the array reader and internal header from `f32dd10`.

```sh
xmake -P . -j 4 shora_fs_read_sequence
"$bin/shora_fs_read_sequence"
"$bin/shora_fs_read_sequence" --sweep
"$bin/shora_fs_read_sequence" --long
"$bin/shora_fs_read_sequence" --shifted
"$bin/shora_fs_read_sequence" --shifted-long
"$bin/shora_tests" 'shoraFS stage reads'
python3 tests/integration/shorafs-reads.py "$bin" --scans shifted
python3 tests/integration/shorafs-reads.py "$bin" --scans shifted --logged
for layout in raid10 raid5 raid6; do
    python3 tests/integration/shorafs-reads.py "$bin" --scans "$layout"
done
```

The shifted probes use the aligned 8 MiB append window. The suffix
after `raid10+` gives the prefix in KiB. `segments` counts native zone
reads, `prefetched` counts shards and `repeated_kib` counts repeated
shards by offset across both copies. The long probe uses 32 GiB.

The Python checks use disposable file members and require FUSE.
Add `--dispatch` for libfuse over pipes with `shorafs_dispatch`.
