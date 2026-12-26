# FUSE over io_uring

To test the frontend on an existing volume, use

```sh
"$bin/shorafs" mount files "$work/mnt" --workers 4 --fuse-uring-depth 4 "${members[@]}"
```

This option selects how requests travel between the kernel and the
daemon. Native member I/O has its own backend selection. Neither
setting implies that the other layer uses io_uring. The
[HC620 campaign](s6-hardware.md) pins an earlier executable.

## Requirements and limits

* Compile against libfuse 3.18 or newer with its io_uring support built
  in. Earlier headers retain the classic mount and reject the new option
  before opening any members or creating staging files. The experiments
  used [libfuse 3.18.3](https://github.com/libfuse/libfuse/blob/fuse-3.18.3/doc/README.fuse-io-uring),
  liburing 2.5 and libnuma 2.0.18.
* The kernel must support and enable the transport. shoraFS never
  changes a host kernel setting. libfuse can fall back to the classic
  channel after negotiation or setup failure. Initial traffic and some
  request types still need `/dev/fuse`. See the
  [kernel transport description](https://docs.kernel.org/filesystems/fuse/fuse-io-uring.html).
* The option takes a decimal depth from 1 through 32. shoraFS limits
  depth times configured CPU count to 512 entries. libfuse 3.18.3 can
  allocate a full payload buffer for each entry and a thread per queue.
  A 16-CPU machine at depth 4 can require 64 payload buffers. Budget
  separately for headers, thread stacks, the classic workers and caches.
  Process affinity alone does not reduce the configured CPU count.
* The default mount keeps the classic transport. `--workers` limits the
  classic worker pool. Ring threads can deliver additional concurrent
  requests. Both paths use the same admission, filesystem guard, replies
  and durability barriers.

## Verifying use

The option enables [request statistics](shorafs-request-stats.md),
including on read-only mounts. In the final stderr JSON object,
`fuse_uring_depth` is the configured value. Check
`request_read_uring`, `request_write_uring` and `request_sync_uring`
against the matching `*_count` totals. The counters use
`fuse_req_is_uring` at callback entry before replying. Zero is consistent
with a fallback or an empty workload. `*_worst_uring` is 1 when that
operation's slowest callback arrived through the ring.

The [integration test](../tests/integration/shorafs-uring.py) uses four
regular file members, RAID10 v9 and Format 3. Run each case with the
appropriately built binary in a separate disposable test environment.
The test itself never changes the kernel configuration.

```sh
python3 -B tests/integration/shorafs-uring.py "$old_bin" --expect unsupported
python3 -B tests/integration/shorafs-uring.py "$bin" --expect fallback
python3 -B tests/integration/shorafs-uring.py "$bin" --expect ring
```

In [two QEMU boots](evidence/shorafs-fuse-uring.log) of Linux
7.0.0-44-generic with four virtual CPUs,
the same binary requested depth 4. The guest boot parameter
`fuse.enable_uring` was 0 and then 1. The table counts ring callbacks
over all measured callbacks. The write mount used four workers, FIFO,
parallel reads and staging. A separate daemon then wrote another page,
completed fdatasync and was killed. After removing its staging file, the
test reassembled the members, checked the filesystem and compared the
whole file on read-only mounts with and without the ring option.

| Guest transport | Reads | Writes | Syncs | Read-only recovery reads |
|---|---:|---:|---:|---:|
| Disabled | 0/65 | 0/128 | 0/2 | 0/6 |
| Enabled | 65/65 | 128/128 | 2/2 | 6/6 |

Both cases recovered every byte. The old-header check used libfuse
3.14.0. These tests measure path coverage and recovery after a process
exit. They give no physical power-loss or throughput qualification.
