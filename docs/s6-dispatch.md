# S6 RAID10 FUSE dispatch comparison

This supplementary QEMU experiment isolates one fio workload per writable
mount and records the slowest read, write and sync callbacks with their own
timing breakdowns. It leaves the S6 matrix and production mount defaults
unchanged. All members and cache files live on guest tmpfs. Results describe
software behavior under this guest and host load. They cannot predict
HC620 or Optane latency, or establish a production scheduling policy.

## Three-round results

All [114 trials](../benchmarks/results/s6-dispatch.jsonl.gz) passed
cache-free readback. The [174 detail rows](../benchmarks/results/s6-dispatch.csv)
and [58 summaries](../benchmarks/results/s6-dispatch-summary.csv) include
64,266 measured callbacks in the reported operation classes. Of these,
one callback took more than one second. In round three of T1 QD32 random
reads with default admission, it spent 1,055.05 ms waiting for the guard
and 2.15 ms holding it. fio recorded a maximum of 1,119.40 ms. The other
fio run exceeding one second was the default T1 sequential write in the
same round. Its fio maximum was 1,276.90 ms, while the longest write
callback lasted only 130.60 ms.

Each cell reports **default / FIFO / adaptive**. Rates and fio P99 are
medians of the three runs. The callback maximum takes the single slowest
call across all three runs.

| Stack and workload | IOPS | fio P99 (ms) | Callback max (ms) |
|---|---:|---:|---:|
| T1, QD32 random read | 332 / 261 / 190 | 342 / 158 / 223 | 1,057 / 57 / 117 |
| T1, QD32 random write | 371 / 335 / 401 | 246 / 234 / 300 | 480 / 256 / 326 |
| HDD, QD32 random read | 300 / 367 / 401 | 300 / 96 / 103 | 418 / 30 / 37 |
| HDD, QD32 random write | 193 / 166 / 144 | 625 / 251 / 279 | 865 / 80 / 66 |

Strict FIFO reduced the QD32 callback maximum in every row. Both T1
random workloads and HDD random writes lost throughput. With the
optional 4 MiB window all six sequential write trials issued eight
append batches covering exactly 32 MiB each trial. The longest write
callback rose from 131 to 216 ms on T1 and from 80 to 222 ms on HDD.
These tradeoffs support keeping the options off by default.

The guest ran Linux 7.0.0-44-generic and fio 3.36 with four emulated CPUs
and 2 GiB of RAM. It used TCG on a shared host with concurrent builds and
other simulations. Each round ran T1 then HDD. The driver came from
`e5dade7` and the executables from the `09b01bf` source tree. Their SHA-256
digests follow.

```text
6b52f66aa7df808d02aad0b164881b0129b8358dbf2cdda82e79cb9fc58b05fd  shora
a2a350ed963a152675a79c4b0a34e7eb3bb04cd07f4ba5e311c979e7702044b6  shorafs
6dc650e993fa28767a316e9a2ea40331941d57c2a8f9534650aa9d223b296308  fio
```

The archive interleaves the two stacks. Recompute either CSV by passing
`../results/s6-dispatch.jsonl.gz --stack shorafs-t1 shorafs-hdd --window4`
to `s6dispatch_report.py` in `benchmarks/hc620`. Add `--summary` for the
second table. See the [Chinese results](s6-dispatch.zh-CN.md).

## Design

Each round creates four disposable file members with 4 MiB zones, a v9
RAID10 array with 64 KiB stripe units and a 16-zone Format 3 volume.
Every timed mount starts from a **fresh clone** of one of two images.

* Sequential writes start from the same empty formatted image in that round.
* After those trials, an unmeasured mount writes and syncs a 32 MiB file,
  checking its SHA-256 against a known pattern. Each 4 KiB page repeats its
  zero-based page index as a little-endian 64-bit integer. Sequential reads,
  both random reads and both random writes each start from a separate clone
  of that populated image. No mode inherits another mode's overwrites or
  the preceding QD1 write's placement when measuring QD32.

The runner records a fingerprint of the source member sizes, allocated
ranges and bytes during each copy. Images match across modes within one
stack and round. The seed content matches across all stacks and rounds.
Fresh mounts start with cold shoraFS RAM and clean external caches. Kernel
and host caches are uncontrolled.

All variants use `--workers 4 --request-stats --pipeline-writes`, a 256 KiB
RAM budget and no configured read-ahead. The T1 simulation adds a 16 MiB
direct clean tier with `--tier-random`, a 1 MiB file stage and a 1 MiB
stripe stage. The HDD simulation omits all three external files.

| Mode | Additional flags | Scope |
| --- | --- | --- |
| default | none | six workloads |
| fair | `--fair-requests` | six workloads |
| adaptive | `--adaptive-requests` | six workloads |
| window4 | `--append-window-mib 4` with default dispatch | sequential write only, optional |

The first three modes rotate their start order each round. The optional
window control always comes last. Use the measured append counts and bytes
to check whether batching occurred.

The runner uses the existing S6 smoke jobs with one direct libaio job,
1 MiB QD16 sequential transfers, and 4 KiB random operations at QD1 and
QD32. Sequential write includes `end_fsync=1`. Each random job uses 1 s
ramp and 2 s measurement. Random write has a separately timed fdatasync
after fio exits. The seed and input range remain fixed. Timed runs can
complete different amounts of work, including during ramp.

Every accepted case exits cleanly, removes all external caches, checks
the filesystem and array, then remounts read-only without caches and
verifies the entire file. Read cases compare against the known seed.
Write cases compare against a digest captured after the sync and before
unmount. This checks persistence of the observed result across a clean
remount. It does not validate every fio payload or simulate a power failure.

## Run in a disposable guest

Use the designated root QEMU guest with the project marker, private tmpfs
on `/tmp`, FUSE, fio and a matching `shora` and `shorafs` build. Copy
`s6dispatch.py`, `s6guest.py`, `s6archive.py` and `s6matrix.py` together
from `benchmarks/hc620`. The runner takes a binary directory and never
accepts member paths. Preserve stdout separately per invocation.

```sh
set -e
python3 s6dispatch.py "$bin" --stack shorafs-t1  --window4 > t1.log
python3 s6dispatch.py "$bin" --stack shorafs-hdd --window4 > hdd.log
```

Extract only the `S6D` lines from successful runs. Keep the JSONL files
in run order. Each has 57 records for three rounds with the window control,
or 54 without. To diagnose a single round, pass the same `--rep 1`,
`--rep 2` or `--rep 3` to both execution and reporting.

```sh
for stack in t1 hdd
do
    sed -n 's/^S6D //p' "$stack.log" | tr -d '\r' | gzip -n > "$stack.jsonl.gz"
done
```

## Recompute offline

Run from `benchmarks/hc620` with the two extracted files. Omit `--window4`
throughout for the three-mode comparison only. A single-stack run takes
one file and one stack name. The reporter validates fio data, completeness,
mode counters, image and digest agreement, cache accounting and timing
invariants before emitting any rows.

```sh
python3 -B -m unittest -v test_s6dispatch
set -- t1.jsonl.gz hdd.jsonl.gz --stack shorafs-t1 shorafs-hdd --window4
python3 s6dispatch_report.py "$@" > ../results/s6-dispatch.csv
python3 s6dispatch_report.py "$@" --summary > ../results/s6-dispatch-summary.csv
```

The complete two-stack run including window4 produces 174 detail rows and
58 summary rows. Each write trial contributes a separate sync row. Only
the main operation row has fio rates, total latency P99 and maximum, and
fio process wall time. Random-write sync rows report `post_sync_ms`.
The summary gives medians across trials, sums callback counts and counts
at or above 1 s, and takes **one** slowest callback per group, identified
by `worst_rep`. A median of trial P99s is not a pooled percentile.

## Read the timings

Callback times use nanoseconds. For each slowest callback the following
equalities hold.

```text
worst_wait_ns = worst_queue_ns + worst_lock_ns + worst_enroll_ns
total_max_ns = worst_wait_ns + worst_hold_ns
```

Queue measures admission through the gate, lock includes acquiring the
maintenance guard and leaving the gate, and enrollment includes any
release and reacquisition for writable admission. Hold runs from admission
through service under the guard. Independent wait and hold maxima may
describe other callbacks. Never add those two maxima. See
[request timing](shorafs-request-stats.md) for the full definitions.

The mount totals include ramp. The write trial's additional validation
reads are omitted from the reported callback classes. Read trials perform
their verification only on the separate read-only mount. Queue peak,
adaptive grace passes and append counters cover the entire writable
mount and repeat on its sync row. They may include validation or metadata
traffic. A pass counts permission for a new arrival to race for the
guard while the oldest waiter is younger than 20 ms. It does not prove
that a request overtook another.

FUSE callback timings exclude kernel queues, waiting for a worker, and
the final unmount sync. One application operation can generate several
callbacks. Compare fio and callback distributions separately. The slowest
callback need not belong to the slowest fio operation.
