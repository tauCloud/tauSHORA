# shoraFS FUSE dispatch and sequential reads

The [mount](shorafs.md) defaults to one FUSE worker and no frontend read
window. For a comparison on an existing volume, replace just the mount
command in the emulator example with the following command.

```sh
"$bin/shorafs" mount files "$work/mnt" --workers 4 --read-ahead 1048576 "${members[@]}"
```

| Option | Default | Limit |
|---|---:|---|
| `--workers N` | 1, or 32 with `--parallel-reads` | 1–32 classic FUSE workers. Multiple workers require libfuse 3.12 or newer. |
| [`--fuse-uring-depth N`](shorafs-fuse-uring.md) | off | Request a separate ring per configured CPU, 1–32 entries each and at most 512 in total. Requires libfuse 3.18 or newer. |
| [`--fair-requests`](s6-fair-requests.md) | off | Order foreground callbacks at the guard with 2–32 workers. |
| [`--adaptive-requests`](s6-adaptive-requests.md) | off | Allow guard competition for up to 20 ms of queue age with 2–32 workers. Mutually exclusive with strict FIFO. |
| [`--request-stats`](shorafs-request-stats.md) | off | Report callback admission and service times for reads, writes and syncs on unmount. |
| [`--path-stats`](shorafs-request-stats.md#time-inside-a-callback) | off | Include request stats, intervening guard acquisitions and exclusive service times on the calling thread. |
| `--read-ahead BYTES` | 0 | A 4 KiB multiple through 8 MiB. Zero disables the window. |
| [`--parallel-reads` / `--no-parallel-reads`](shorafs-parallel-reads.md) | queued only | Try all eligible 4 KiB misses or disable overlap. Requires a writable Format 3 or 4 mount, multiple workers, stripe cache and no frontend window. |

## Ordering and memory

The single-worker path uses `fuse_session_loop`. The optional libfuse worker
pool can receive and dispatch multiple requests while an earlier request
is running. One maintenance guard still protects the mount's mutable
filesystem, handle tables, trace samples, window and successful replies.
Concurrent operations take effect in lock acquisition order. An append
selects EOF and writes within the same critical section. After a write
returns, a subsequent sync covers it. Applications must synchronize racing
writers themselves if they need a specific order.

Workers add libfuse buffers and thread stacks. Mixing concurrent dispatch
with slow reads or syncs can increase time waiting for the guard. The
`--trace-requests` write and sync timestamps record callback entry before
acquiring it, acquisition under the guard and completion before reply.
Queueing in the kernel before callback entry is outside this interval.

There is one forward window per mount. After two adjacent reads on one
open handle, the second read may fetch whole multiples of the request
size through the configured byte limit, including the requested bytes.
Requests larger than half the limit go directly to the filesystem.
The fill runs synchronously through the normal read path, including
integrity checks and dirty data overlays. A failed speculative read
retries just the demand range. Errors in that range still reach the
caller. File handles use direct I/O, so a window hit can save backend
work but still involves a FUSE request.

Changing streams or seeking discards the previous window. A write,
size change, cache drop or release of any handle for that inode also
invalidates it. The bound applies to the retained buffer's allocation
including spare capacity. Temporary backend buffers, the independent
file and stripe caches and worker memory count separately.

On clean writable unmount, the JSON counters include the configured
`workers` and `read_ahead_bytes`, window fills (`read_ahead_fills`),
requests and bytes served from saved data (`read_ahead_hits` and
`read_ahead_served`), maximum retained allocation (`read_ahead_peak`)
and retries after speculative failure (`read_ahead_fallbacks`).
The worker setting is a cap. Actual overlap depends on the workload.

## Reproduction

Run the core test with a tests-enabled build. The integration script
requires Linux FUSE and creates disposable regular-file RAID10 members.

```sh
"$bin/shora_tests" "shoraFS read ahead"
python3 tests/integration/shorafs-frontend.py "$bin"
```

The core test injects corrupt future extents and allocation failures,
checks exact-range retries and rejects oversized retained allocations.
The integration test checks concurrent append ordering, parallel streams,
cross-handle overwrites, truncation and clean remount. It also kills the
daemon after successful syncs, removes the staging file and checks HDD
member recovery with the default frontend settings. This simulates process
and cache loss. Hardware power-loss testing remains separate.

A Linux 7.0.0-44 QEMU run with libfuse 3.14, four workers and a 64 KiB
window recorded 62 write and sync callbacks with up to four overlapping
callbacks and no overlapping transactions. It had 26 window hits and a
65,536-byte peak retained buffer. These figures describe the functional
test with emulated members. For throughput comparisons use the
[sequential benchmark](../benchmarks/shorafs-sequential.py) and keep
the volume layout, working set and staging settings fixed.
