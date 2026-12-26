# S4 · Partial stripes below shoraFS

**Leave RAID staging off by default.** For identical sync
boundaries, moving pending journal patches from RAM to a simulated scratch
device changed neither HDD write amplification nor the HDD model's sync p99.
Grouping sixteen appends per FLUSH cut HDD write traffic by 39–45% but
increased the modeled p99 of each FLUSH from 25.28 ms to 33.94–66.52 ms.
A longer interval also exposes more unsynced data to loss. Keep the
application’s required durability boundaries.

[The RAID stage](rfcs/0040-raid-stripe-staging.md) holds a disposable
copy of incomplete stripe data. It replaces the second in-memory copy
used for the next journal transaction. The array keeps its current tail
for reads and recovery from scratch errors. A full stripe bypasses scratch.
A successful FLUSH or FUA covers the corresponding member writes and
protected journal data. Recovery reads only the HDDs. shoraFS can also
buffer random writes at file level. Its sync must drain those writes
before waiting for the array.

## Four-member comparison

The [raw samples](../benchmarks/results/s4-raid-staging.csv) come from
[the native RAID benchmark](../benchmarks/raid-staging.cpp) on Linux
6.18.40.1 under WSL2, x86-64, Clang 18.1.3 with `-O2`. Both modes use
in-memory member simulators, 4 KiB logical blocks, 64 KiB per member
per stripe, two logical zones and four 4 MiB physical zones per member.
Each run submits 2,048 single-threaded 4 KiB appends alternating between
the two logical zones, with 2,048 or 128 explicit FLUSH calls. Each run
starts with empty media. Inline operation omits timer ticks. One mode uses
the existing RAM patch path. The other adds a 1 MiB in-memory scratch
device. They use the same member-run batching.

Each pair is **RAM / scratch**. The table shows medians of three runs,
alternating which mode starts. Each run uses nearest-rank p99.
Throughput covers the complete write and sync loop. Wall-clock times
include the simulator and scheduling on a shared host. They carry no
estimate of actual Optane latency.

| Layout | Writes per FLUSH | Host MiB/s | Append p99 µs | FLUSH p99 µs | HDD bytes per logical byte | Model FLUSH p99 ms |
|---|---:|---:|---:|---:|---:|---:|
| RAID0 | 1 | 146.9 / 148.4 | 65.8 / 62.0 | 54.7 / 44.2 | 3.498 | 25.28 |
| RAID0 | 16 | 165.0 / 166.4 | 64.5 / 65.7 | 205.7 / 197.3 | 2.003 | 33.94 |
| RAID10 | 1 | 191.6 / 189.0 | 48.4 / 50.8 | 68.8 / 70.5 | 6.061 | 25.28 |
| RAID10 | 16 | 238.3 / 235.8 | 51.5 / 52.8 | 223.2 / 209.5 | 3.689 | 50.33 |
| RAID5 | 1 | 160.3 / 158.0 | 60.5 / 60.6 | 60.6 / 57.4 | 5.646 | 25.28 |
| RAID5 | 16 | 188.5 / 188.1 | 62.5 / 64.1 | 246.7 / 275.6 | 3.229 | 33.94 |
| RAID6 | 1 | 164.1 / 161.4 | 57.0 / 56.0 | 80.1 / 76.5 | 8.212 | 25.28 |
| RAID6 | 16 | 213.3 / 214.2 | 59.7 / 61.3 | 282.4 / 254.6 | 4.543 | 66.52 |

HDD bytes count all successful member data and metadata writes during
the loop, including redundant shards, journal replicas and any intervening
checkpoints. Divide their sum by 8 MiB. Creation, readback, scratch traffic
and post-run verification are excluded. The final column uses the
[RFC 0023 disk model](rfcs/0023-write-back-journal-and-async-io.md)
with default parameters. It accounts only for member commands. The two
single-valued columns matched across all six samples for each row.
Actual HC620 plus Optane latency and shoraFS fsync remain separate
hardware measurements.

## Recovery checks

Every benchmark sample discards the array object, scratch device and
volatile member caches without a closing checkpoint. A read-only assembly
must reproduce both write pointers and every byte before the sample is
printed.

The [regression suite](../tests/array/raid_staging_test.cpp) also interrupts
every member event in a trace spanning a sub-page patch, a sealed stripe
and second-zone tail, FUA, checkpoint rotation and a new-epoch FLUSH.
The trace has 44 events on RAID0, 48 each on RAID10 and RAID5, and 52 on
RAID6. Across the 192 cuts the suite rotates pre-command and post-command
cuts, torn and dropped writes and I/O errors. It also rotates the four
simulator policies for volatile member writes. Each recovery must match
the last successful transaction or the complete in-flight one.

Other cases cover an absent or corrupted stage, a stale stage on reopen,
member loss within the layout's redundancy budget, pressure and timer
drains, adapter stalls, a reset, scratch reuse and 64 KiB transfer limits
at the maximum 512 KiB stripe size. These are software faults. Physical
power-loss qualification remains open.

## Reproduce

```sh
xmake f -m release --tests=y --benchmarks=y
xmake shora_tests
xmake run shora_tests native-raid-staging
xmake shora_raid_staging
xmake run shora_raid_staging > /tmp/raid-staging.csv
```

The benchmark needs a write-back build. With no arguments it runs entirely
in memory. To measure the cost of the direct-I/O adapter on an available
scratch filesystem, pass a **new directory** as the sole argument. This
creates 24 separate 1 MiB scratch files plus file headers. The files remain
for the caller to remove. Only the stage uses that filesystem. The HDDs
still run in memory.
