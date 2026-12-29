# S6 · Linux zoned member sequences

[Three-round results](s6-zoned-results.md) · [中文实测](s6-zoned-results.zh-CN.md) ·
[FUSE, stripe and device reads](s6-stripe-reads.md)

The [guest driver](../benchmarks/hc620/s6zoned.py) runs the
[file sequence](s6-sequence.md) through the Linux zoned adapter on
four fresh, memory-backed null_blk devices. This lets us count zone
commands and separate device time from time in the filesystem.
Guest timings include virtual CPU scheduling. These runs have no
head movement, platter latency or persistent Optane and do not enter
the [HC620 performance comparison](s6-hardware.md).

## Trial design

Each member has four conventional and 28 sequential zones. An 8 MiB
zone holds 6 MiB of data. The logical block size is 4 KiB and the
open and active limits are both 16. Create a v9 array with 64 KiB
stripe units, four reserve bands and one 24-zone Format 3 volume.
Keep one writable mount through warm-up, reclamation, sequential
write and read, random reads and writes at both depths, and a full
digest. The 32 MiB sequential writes include fio's end sync. A
separate fdatasync follows each random write. Random jobs use a
one-second ramp and two seconds of measurement. The callback and
member intervals include the ramp.

| Mode | Changes from base |
|---|---|
| base | Four workers, pipelined writes, paced resets, request and member statistics |
| defer | Enable deferred band close only |
| group | Defer close, fair admission, parallel reads, nearby mirror reads on RAID10 and grouped appends up to 8 MiB (6 MiB on RAID5). T1 also admits recent writes and caches staged tree edits |

The `explicit-close` profile passes `--no-defer-band-close` for base and
`--defer-band-close` for defer and group. Older records have no profile
field and used the old immediate default for base. The verifier checks
each set against its own flags and rejects mixed profiles.

The two stacks are HDD only and T1 with 767 clean slots and two
16 MiB stages on tmpfs. Both use a 256 KiB file cache, a 4 MiB
split cache and 1,024 index cache pages. The defer pair isolates a
single change. Group tests a bundle and cannot attribute a gain to
any one flag. Rotate the layout and mode order across three rounds
and alternate the two stacks in each pair. Each mount starts fresh.

After the writable unmount, discard all three T1 files. Check the
filesystem and array using member order 3, 2, 1, 0. Remount
read-only without any cache files and compare SHA-256 over the
whole payload. Emit one record only after successful teardown.

## Reproduce

Prepare the [disposable QEMU guest](s6-guest.md) with FUSE, configfs
and zoned null_blk. Mount configfs at /sys/kernel/config. Place the
S6 Python modules alongside the two Linux integration scripts and
install shora, shorafs, the Linux adapter test and fio under /bin.
Use the guest marker and private tmpfs required by the sequence.
No drive paths are accepted. For one trial inside the guest run

```sh
python3 -B linux-zoned.py /bin/shora /bin/linux-device --shorafs-only /bin/shorafs \
    --s6-sequence raid10 shorafs-t1 group 1
```

For all 72 trials use the tuples from `s6zoned.order(rep)` for
rounds 1, 2 and 3 in order. Keep only complete lines beginning
with `S6L ` and remove that prefix before saving JSON Lines. The
[offline verifier](../benchmarks/hc620/s6zoned_report.py) checks
the exact requested set, order, binary and kernel identity, flags,
fio results, cache loss, digest, callback reconciliation and
[member deltas](linux-member-timing.md). It also requires traffic
to all four members on both large writes, physical reads, flushes
and resets, and rejects failed device attempts. Replay from the
repository root with

```sh
python3 benchmarks/hc620/s6zoned_report.py benchmarks/results/s6-zoned-smoke.jsonl.gz \
    --layout raid10 --stack shorafs-t1 --mode group --rep 1 --devices
python3 benchmarks/hc620/s6zoned_report.py local/linux.jsonl > local/phases.csv
python3 benchmarks/hc620/s6zoned_report.py local/linux.jsonl --summary > local/summary.csv
python3 benchmarks/hc620/s6zoned_report.py local/linux.jsonl --devices > local/members.csv
```

The [independent smoke trial](../benchmarks/results/s6-zoned-smoke.jsonl.gz)
produces 13 phase and operation rows and 432 device rows. Across
four members the sequential write used 20 data writes, 12 closes and
44 zone reports. The QD32 random write used 276 data writes, 272
closes and 552 reports. Call counts include background work in
the same interval. Operations can overlap across members and the
sum of their times can exceed wall time. Peaks are bounded by the
cumulative samples when a new maximum is absent. Neither count
nor elapsed time establishes which device delayed a given callback.
