# Logged FUSE workers

On the supplied Linux 6.18 tmpfs mount, 32 libfuse workers did
12–15k 4 KiB random writes/s at depth 32 with 64 background requests.
Two did 34–36k. One did 34–37k at depth 1. A larger queue alone did
not help. These figures predate the new loop.

## Receive and sync

Writable bound mounts request 64 background operations and congestion
at 48, leaving room above depth 32. Linux can clamp both
[INIT values](https://github.com/torvalds/linux/blob/v6.18/fs/fuse/inode.c).
With multiple workers on the shared FUSE descriptor, one thread receives and
serves small requests. The others sleep. A cold read, large transfer,
synchronous write, native sync wait or credit retry passes reception
to the most recently parked worker. If all are busy the first finisher
takes over. Buffers stay with their callbacks. After three consecutive
waits of at most 50 µs between small packets, the sole receiver polls
for twice the smoothed gap plus 2 µs, capped at 50 µs. One longer wait,
a different packet or a handoff resets it. Polling holds no guard.

A sync passes reception on before its commit. That costs two context
switches, more than a small commit to a fast log. If the last eight
commits took less than 100 µs each, at most 64 KiB is pending and no
other packet is readable, the receiver commits without a handoff and
keeps the guard. One slower commit restores the handoff, so a stuck
log delays other requests for a single commit at most.
The guard covers edits and the switch to the new durable prefix. A
foreground FSYNC can release it for log I/O. The installer and native
barriers can still stall the queue.

The shared loop defaults to `--log-receivers 1`. With
`--log-receivers 2` an extra thread can receive queued direct 4 KiB
writes, copy pages and compute CRCs. It stops at the first other
packet or a full 16-entry queue. The dispatch thread processes the
prepared writes in order. It can keep the guard for up to 16 ready
writes and sends each success reply after unlocking. A handoff ends
the batch. Fair queuing, tracing and request stats keep individual
guard acquisitions. No second receiver runs during FSYNC lookahead.

The shared loop leaves one worker for reception, full-page writes,
FSYNC and FORGET. With at least three workers it also reserves room
for a 4 KiB READ ahead of large reads and partial writes. At saturation
it saves excess read and partial-write packets before libfuse creates
requests. A finishing reader drains those packets even after reception
stops. Each request resolves its handle and visible data at admission.

A file FSYNC can look ahead through at most 32 packets including itself.
Only immediately readable small WRITEs and file FSYNCs join the burst.
A lone sync goes straight through after a zero-time poll. Each saved sync
runs the normal callback and liveness check. The first commit covers the
visible edits and subsequent covered cuts need no media writes. Successful
sync replies leave the guard first. No worker waits for a batch to fill.
Each saved packet stays with reception until its own callback starts.
A terminating READ, LOOKUP, GETATTR or STATFS can go first. A sync on
another file still covers the visible prefix, including native references.

With cached opens, [Linux 6.18](https://github.com/torvalds/linux/blob/v6.18/fs/fuse/file.c#L464-L529)
holds the inode lock across FUSE_FSYNC until the reply. The
[write path](https://github.com/torvalds/linux/blob/v6.18/fs/fuse/file.c#L1321-L1358)
also takes it for direct I/O. Threads sharing an inode cannot queue
concurrent FSYNC packets there. Different inodes and the dispatch pipes
can. A longer batching delay can extend the kernel lock hold.

A 4 KiB inline WRITE prepares the page before the guard, appends to the
visible group and replies. The caller wakes and issues fdatasync. After
admission and any native dependencies, a lone compact commit inside a
segment uses one 4608-byte body FUA, then one 1024-byte head FUA per leg.
Independent mirrors overlap within each phase. While one callback waits,
a spare can receive WRITEs for the next cut. A covered sync checks the
error latch and replies without device I/O.

| One in-segment 4 KiB overwrite | Single leg | Mirror | Ordered phases |
|---|---:|---:|---:|
| Previous 512-byte log | 3 FUAs | 6 FUAs | 3 |
| Paired 512-byte heads | 2 FUAs | 4 FUAs | 2 |
| 4096-byte log | 3 FUAs | 6 FUAs | 3 |

These are device interface calls. Linux uses `pwritev2(RWF_DSYNC)`
for a log FUA with no explicit flush. Rejection falls back to a write
and fsync. Multiple body ranges take one flush per leg before the head
phase, including any ranges staged during WRITE. Floor publication takes
two more FUAs per leg when space is released.

Admission and session waits pass the receive turn before sleeping.
During native submission, published names, attributes, space and pinned
images remain observable. A real atime edit and a mutable read window
still wait. See the [one-second trace](shorafs-gaps.md) for installer
handoffs and the cost of committing a full group.

Use `--classic-loop` to compare libfuse's pool with the same INIT settings.
One worker, read-only mounts, cloned descriptors and requested io_uring
use libfuse's own loops, including an io_uring fallback.

## Direct opens

For concurrent overwrites within EOF, try `--kernel-cache --parallel-direct-writes`
with a writable log. O_DIRECT opens return FOPEN_DIRECT_IO and
FOPEN_PARALLEL_DIRECT_WRITES without KEEP_CACHE. On libfuse before 3.15
the daemon encodes OPEN directly. CREATE gets direct I/O and needs a
reopen for the parallel bit. [Linux 6.18](https://github.com/torvalds/linux/blob/v6.18/fs/fuse/file.c#L1239-L1297)
still serializes append, growth and cached-mode writes. Avoid overlapping
ranges if ordering matters. Sync is still explicit.

* `--no-open` cannot return per-handle flags. Dropping it restores OPEN
  and RELEASE traffic. The default cached mode still supports mixed opens.
* In parallel mode a conflicting buffered or direct OPEN returns EBUSY
  until the last opposite handle reaches RELEASE. Close all such handles,
  unmap, and allow for asynchronous RELEASE. A cached mapping pins its file.
* Use a buffered open for shared mmap. Direct handles exclude MAP_SHARED.
  Linux can still allow [MAP_PRIVATE](https://github.com/torvalds/linux/blob/v6.18/fs/fuse/file.c#L2166-L2193).
  Do not rely on a private mapping to observe concurrent writes.

## C++ pipe results

Median writes/s, seven alternating runs on a shared host, libfuse 3.14,
one dense file, tmpfs members and one 512-byte-frame tmpfs log. Each
run used 8,192 writes or 1,024 write/fdatasync pairs per cell. The
installer was held after warmup. No pacing or credit retry. The saved
baseline includes the earlier [foreground changes](shorafs-foreground.md).

| Depth | Senders | After each write | Old 1 worker | Old 2 | Old 32 | New 32 |
| ---: | ---: | --- | ---: | ---: | ---: | ---: |
| 1 | 1 | — | 45,196 | 49,586 | 43,039 | 44,756 |
| 32 | 1 | — | 59,643 | 51,982 | 31,285 | 60,778 |
| 32 | 4 | — | 70,828 | 46,355 | 19,905 | 57,591 |
| 1 | 1 | fdatasync | 21,057 | 23,478 | 20,260 | 24,924 |
| 32 | 1 | fdatasync | 48,559 | 49,934 | 33,075 | 47,095 |
| 32 | 4 | fdatasync | 38,505 | 33,647 | 14,288 | 39,443 |

New 32-worker depth-32 writes ranged from 39,948 to 67,355/s with one
sender. An earlier five-run series gave 58,576/s with one and 68,214/s
with four. A sustained 60k is unproven. Pipe framing serializes senders
and bypasses VFS locks, device polling, OPEN and kernel scheduling.
On a subsequent shared tmpfs mount the owner measured 34–39k writes/s
at depth 1 and 14–27k at depth 32 with the new loop and 32 workers.
These figures precede the wait and installer changes. Reopen cost is unknown.

Five more alternating pairs used the same binary and input buffering.
At 32 workers, switching from `--classic-loop` to the new loop took
depth-32 writes from 36,132 to 55,856/s with one sender and 40,902 to
60,346/s with four. One-sender sync pairs rose from 25,862 to 46,276/s
at depth 32 and fell from 24,136 to 23,196/s at depth 1.

The cut test holds a log commit, queues 16 interleaved writes and syncs,
checks all WRITE replies before release and one further body and head
pair, then kills and reopens. Mixed
runs hold a separate log read and delay native shard reads by 1 ms,
one 4 KiB read per 128 writes. The client checks replies and restart data.

## Run

Set `TMPDIR` to a scratch tmpfs with room for file members and a 2 GiB
log. Build `shora`, `shorafs`, `shorafs_dispatch` and `shorafs_stress`
with tests and shoraFS enabled. The 3.18 pipe fixture needs libfuse
built with `-Denable-custom-io=true`.

```sh
bin=bld/linux/x86_64/release
testdir=tests/integration
python3 -B "$testdir/shorafs-workers.py" "$bin" --check
python3 -B "$testdir/shorafs-demand.py" "$bin"
python3 -B "$testdir/shorafs-demand.py" "$bin" --bench "$old_bin" --runs 15
python3 -B "$testdir/shorafs-receivers.py" "$bin" --receivers 2
python3 -B "$testdir/shorafs-workers.py" "$bin" --workers 32 --receivers 2 --senders 1,8
python3 -B "$testdir/shorafs-workers.py" "$bin" --workers 32 --cpu --count 3072
python3 -B "$testdir/shorafs-log-sync.py" "$bin" --direct --before "$old_bin"
python3 -B "$testdir/shorafs-waits.py" "$bin"
python3 -B "$testdir/shorafs-workers.py" "$bin" --before "$old_bin" --runs 7 --sync 1024
python3 -B "$testdir/shorafs-workers.py" "$bin" --workers 32 --classic --sync 1024
python3 -B "$testdir/shorafs-workers.py" "$bin" --mixed --workers 2,32 --senders 1,4,32 --sync 512
```

The demand test gates member reads on disposable files with both
receiver counts. To reproduce the stall, build the original engine
with the dispatch gate and test-only scan limits, then run the test
with that binary directory and `--baseline`. The `--bench` option
alternates two builds for 16,384 verified 4 KiB reads per sample.
It checks the source counters and rejects any native data read.

For the sync matrix use an existing disposable mount with
`--kernel-cache --no-open --workers 32 --parallel-reads` and room for
32 GiB plus free space for rewrites. Repeat on freshly bound media per
build. The pipe run uses a small working set and reports pair latency.
The mount uses fio libaio at depth one per job and reports sync latency.
Both include 512-byte appends and create, write, fsync and close.

```sh
python3 -B "$testdir/shorafs-foreground.py" "$bin" --check --mounted
python3 -B "$testdir/shorafs-log-sync.py" "$bin" --mount "$mnt" --seconds 30 --size-mib 32768
```

For a real mount with fio, run the worker sweep then compare no-open,
ordinary OPEN and parallel OPEN. The last two commands include 32 psync
jobs on the same file, a warm open/close loop and mapped-page checks.
Each cell starts after a drain. Exclude cells with pacing or retries.
Check the reported sync samples per write and actual io_uring use.

```sh
probe=tests/integration/shorafs-worker-mount.py
for n in 1 2; do
  python3 -B tests/integration/shorafs-receivers.py "$bin" --mounted --receivers "$n"
  python3 -B "$probe" "$bin" --modes no-open --rate --receivers "$n" --runs 2
done
python3 -B "$probe" "$bin" --classic --workers 1,2,32 --modes no-open --cases w1,w32
python3 -B "$probe" "$bin" --workers 1,2,32 --modes no-open --cases w1,w32
python3 -B "$probe" "$bin" --workers 32 --runs 3
python3 -B "$probe" "$ring_bin" --workers 32 --uring 4
```
