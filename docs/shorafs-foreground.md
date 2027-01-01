# Bound Format 3 foreground I/O

One aligned 4 KiB overwrite, one 512-byte log leg, dense file, 32 workers,
kernel cache and no open. No credit wait or pacing. The supplied Xeon
mount did 10,700/s at depth 1 (93 µs mean interval, 66–80 µs median).
That is 4.7× short of 50,000/s in userspace. With fdatasync it did
1,930/s (518 µs per pair, sync p99 780 µs). The 2,900/s depth-32 run
was paced. Its unpaced rate is unknown.

These budgets predate the [logged worker loop and C++ pipe measurements](shorafs-workers.md).

## Request budget

The kernel enqueues a request, the daemon receives and decodes it,
waits for admission, serves it and replies. Kernel completion, copies,
wakeup and scheduling are transport costs. The null control sends a
WRITE-sized unsupported operation through libfuse and two pipes.
It includes Python and pipe overhead and excludes the FUSE kernel.
No mounted latency was measured here.

| Operation | Client µs, depth 1 / 32 | Packet CPU µs, depth 1 / 32 | Work after dispatch |
| --- | ---: | ---: | --- |
| Null | 8.8 / 286 | 3.0 / 0.7 | ENOSYS |
| WRITE | 25.4 / 754 | 11.0 / 8.0 | Prepare page, admit, append frame, publish overlay |
| WRITE + fdatasync | 41.1 / 913 | 6.4 + 11.1 / 6.0 + 0.7 | Two trips, one shared durable cut |
| READ resident | 15.5 / 314 | 4.2 / 6.0 | Take reference, check CRC, revalidate, reply |
| READ after reopen | 22.4 / 355 | 9.7 / 11.6 | Also read 4,608 bytes and refill on a miss |

Client medians on tmpfs include queueing. Separate `--profile` runs
time thread CPU from packet receipt through reply. The sync row shows
each packet median. Most queued syncs find their cut covered. At depth 1 the
WRITE residual over null is about 17 µs. At depth 32 use completion
spacing for throughput. Median WRITE throughput implies 28 µs per completion.
Optane at 500,000/s allows 2 µs and 64 µs mean latency at 32 outstanding.
The measured guard alone averaged 7.36 µs including preemption. Even
perfect parallelism elsewhere at that cost gives 136,000/s, 3.7× short.

There is no hardware-independent FUSE ceiling. An illustrative best
case holds the above serial cost and adds 8.1 µs of daemon work at
depth 1 (profiled WRITE minus null). Ignore storage and extra queueing.

| Transport | Assumed transport budget | Depth 1 writes/s | Depth 32 writes/s |
| --- | --- | ---: | ---: |
| Classic | 12.6 µs, 192k/s queued | 48k | 136k |
| Four cloned fds | 11.1 µs, 207k/s queued | 52k | 136k |
| Ring, ideal zero overhead | 0 µs, unlimited | 123k | 136k |

The first two inputs use [QEMU null random writes](https://www.mail-archive.com/qemu-block%40nongnu.org/msg124890.html),
one job, sync engine and AIO. Four threads reached 90.4k and 207k,
up 14% and 8%. The classic row infers single-thread rates from those gains.
These are different servers and machines. The AIO rate is a proxy for
saturated transport. [Clones](https://libfuse.github.io/doxygen/structfuse__loop__config.html)
split descriptors. [Rings](https://docs.kernel.org/filesystems/fuse/fuse-io-uring.html)
combine reply and fetch per CPU. Neither removes the sequencer. The
depth-1 target leaves 11.9 µs for transport at this CPU cost. No
transport here has demonstrated that on the Xeon.

## One commit

Per leg, away from segment boundaries, the old path made five preads
(two old heads, body and both new heads), three pwrites and three fsyncs.
The new path makes three [pwritev2 calls with RWF_DSYNC](https://man7.org/linux/man-pages/man2/pwritev2.2.html)
for 4,608, 512 and 512 bytes. No pread or separate flush. Adapter
ownership checks add nine getpid calls before and three after. This
excludes FUSE, waits and tracing. A rejected range operation falls back
to write and fsync. Short writes and I/O errors fence the session.

Persist the whole body on every leg, then A everywhere, then B everywhere.
Two legs can overlap within each phase. A split body uses N pwrites
and one fsync per leg before the two head calls. Release uses just the
two heads. A covered sync has no media work. Sync gathers already
queued writes without a timer. Keep [both heads](rfcs/0047-durable-write-back-log.md#why-both-heads-are-written).
A valid body alone cannot distinguish an unpublished suffix from a lost
publication. Open and installation still check the protected chain.

At 10–15 µs **per durable operation** the three waits alone would take
30–45 µs, or 22–33k individual syncs/s. This sensitivity uses the supplied
4 KiB device time. Actual FUA latency is unknown. With a group of g,
budget 30–45 divided by g µs per write for persistence, plus admission
and commit CPU. Even g = 32 leaves only 0.6–1.1 µs of the 2 µs target.
The regular file and raw adapter issue the same three range calls.
Prewriting helps avoid extent allocation. Direct I/O still permits
filesystem journal work. Raw-device cost and the file premium remain
unmeasured. The block test substitutes geometry on a regular file.

## Alternating runs

[Packet driver](../tests/integration/shorafs-foreground.py), baseline
`d5d9cd5`, tmpfs members, one prewritten 128 MiB log. Hold the installer
at its first member barrier after 64 pages. Overwrite the entire set
in random order. Sync outside each burst, or after each WRITE in the
sync cases. Each depth-32 slot waits for its own sync. Check every
read. Reopen separately per read depth to empty the image cache.
The host can cache the buffered log itself.

Median IOPS, before → after. Five pairs on tmpfs (1,536 pages, 128 sync
pairs), three on shared ext4 (512 pages, 32 pairs). Request stats on.

| Case | tmpfs depth 1 | tmpfs depth 32 | ext4 depth 1 | ext4 depth 32 |
| --- | ---: | ---: | ---: | ---: |
| WRITE | 28,015 → 29,648 | 37,631 → 35,695 | 40,901 → 18,373 | 11,456 → 24,723 |
| With sync | 19,027 → 18,467 | 45,330 → 29,449 | 1 → 3 | 27 → 63 |
| READ resident | 47,518 → 52,562 | 50,051 → 51,652 | 39,813 → 65,175 | 40,893 → 24,430 |
| READ reopened | 26,246 → 34,928 | 35,779 → 42,309 | 17,582 → 12,625 | 33,893 → 48,912 |

Buffered ext4 median depth-1 sync pair time fell from 1,041 to 304 **ms**.
Disk p99 is the worst of only 32 pairs. Host stalls dominate.
Three more alternating ext4 pairs compared old buffered with new
`--log-direct`. The sync pair median was 1,135 → 348 ms. Reopen took
46 → 670 ms. Reopened reads/s fell from 18,792 to 48 at depth 1 and
53,796 to 812 at depth 32. Keep regular files buffered by default.

Depth-32 WRITE packet CPU fell from 10.90 to 8.03 µs in five separate
profiled pairs. Copy, CRC, fixed page header and normal replies can
overlap. The final payload copy, ordered fields, SHA-256 chain, credit
checks and overlay edits remain serialized. Mean WRITE guard time fell
from 14.1 to 7.4 µs. FIFO handoff, scheduling and the two serialized
pipe ends remain. With stats off, seven pairs gave 16.2k → 32.7k/s at
depth 32, while null moved from 81k to 125k/s. No reliable WRITE rate
gain or 100k/s result.

The 6 MiB sequential seed through sync ran at 111 → 122 MiB/s.
Reopen through lookup took 68.5 → 68.5 ms. Writable peak RSS was
31,796 → 30,860 KiB. Three tmpfs pairs of `shorafs-log-service.py --bench`
gave 31.7 → 26.9 µs for create with fsync and 9.9 → 11.6 µs for unlink.
These small shared-host samples cannot exclude regressions at scale.

## Reproduce

Set `TMPDIR` to a tmpfs directory and `disk` to a disposable directory
on the log filesystem. Use release builds with `--shorafs=y`. Set
`old_bin` to the saved baseline directory for paired runs. Only the
mounted cases need `/dev/fuse`. The check kills its own daemon
after fdatasync and verifies one and two legs at both alignments.

```sh
xmake build -P . -j3 shora
xmake build -P . -j3 shorafs
xmake build -P . -j3 shorafs_dispatch
xmake build -P . -j3 shora_test_block_log
bin=bld/linux/x86_64/release
test=tests/integration/shorafs-foreground.py
TMPDIR="$disk" "$bin/shora_test_block_log"
python3 -B "$test" "$bin" --check
python3 -B "$test" "$bin" --before "$old_bin" --runs 5
python3 -B "$test" "$bin" --before "$old_bin" --runs 3 --disk "$disk" --count 512 --syncs 32
python3 -B "$test" "$bin" --mounted --check
python3 -B "$test" "$bin" --mounted --disk "$disk" --runs 3
```

Repeat the last command with `--clone-fd`, then separately with
[`--uring 4`](shorafs-fuse-uring.md). Check ring counts for fallback.
Add `--direct` for direct file trials or `--before "$old_bin"` to alternate.
The mounted probe uses O_DIRECT and 1 or 32 synchronous issuing threads
on one descriptor. It cannot establish single-issuer libaio behaviour.
