# Measuring Linux member operations

See [four-device sequence replay](s6-zoned.md) for a worked example
joining these counters to FUSE and fio observations.

Each Linux zoned member owns a [timing counter set](../include/tau/shora/device/member_timing.hpp)
shared by its conventional metadata and sequential data views. The
counters start disabled. Call `io_timing().enable()` on the member
and take a copy with `io_timing().snapshot()`. Disabling preserves
all previously collected counters and peaks. Each attempt samples
the enable flag once at the start. Disabled attempts skip the clock.

## Measurement boundaries

| Path | Start | End |
|---|---|---|
| Synchronous and thread helper | Immediately before pread, pwrite, pwritev2, fsync or a zone ioctl | Return, including retries for interrupted operations where permitted |
| io_uring | After preparing one submission entry | When the issuer consumes its completion |

The [adapter](../src/device/linux_zoned.cpp) times a helper operation
at the underlying syscall, including each part of a read-modify-write.
The [ring](../src/io/uring_queue.cpp) times only its own descriptors.
This includes delay before kernel submission and completion processing
on the issuer. Neither clock includes the entire software queue,
request preflight, final callback delivery or caller reap. Other
operations can overlap this time, including work on the same member.
Summing these times gives device-path work and can exceed elapsed time.

There are twelve operation classes. Data and metadata each have
`read`, `write` and `fua` buckets. The latter covers a request with
`RWF_DSYNC`. It does not establish the hardware command used by the
kernel. Flushes share a single bucket. Zone reports, opens, closes,
finishes and resets count issued ioctls, including reports surrounding
a management command. A cached report or rejected write with no
device attempt contributes no sample.

| Field | Meaning |
|---|---|
| calls, failures | All timed attempts and the subset with an error or a short transfer |
| bytes, failed_bytes | Aligned transfer sizes for complete and failed attempts respectively. Short transfers charge their full requested length to failed_bytes. Flushes and zone ioctls charge zero bytes. |
| total_ns, max_ns | Sum and largest single duration in nanoseconds across successful and failed attempts |

An unsupported synchronous durable write may fall back to ordinary
write and flush. This contributes one failed durable attempt and
separate records for the fallback. The timer preserves the syscall
error code. A failed sequential write is never retried just to obtain a
measurement. There is no change to write order, persistence or recovery.

## Reading counters

On a physical Linux FUSE mount add `--member-stats` to the existing
`--linux` options. A read-only mount accepts the flag too. Sampling
starts after assembly and filesystem initialization, just before
starting maintenance and the FUSE loop. The final stderr object
contains `member_io`, including final filesystem sync on a writable
mount. The default output is unchanged.

With an admin socket outside the mount, read the current counters
without acquiring the foreground filesystem guard.

```sh
shora fs admin "$socket" member-io
```

The response contains `begin_ns`, `inputs` and `end_ns`. The timestamps
bracket collection on the daemon's monotonic clock. Array entries
follow the input path order at mount, which can differ from logical
slot order. Each entry contains the twelve operation buckets. A
replacement opened later does not inherit the input's counters.
Use fresh mounts to compare different member sets. The response has
no device identifiers and there is no reset command.

The snapshot lock is private to one member and protects only numeric
updates and copies. Nothing holds it across an I/O. Counters include
attempts that completed before the snapshot. A request spanning two
samples contributes its entire duration to the second interval.
Subtract cumulative counts, byte totals and total time. Never subtract
maxima. An increased peak identifies the interval maximum. An unchanged
peak is an upper bound.

## Matching request windows

Also enable `--request-stats` for the [S6 sampler](../benchmarks/hc620/s6member.py).
Use a single controller for all measured work on a four-member mount.
The controller takes a member snapshot before starting a callback
window, then another after checking the window has drained. Pass
the full daemon report after clean unmount. The verifier checks all
callback counts against lifetime totals, the clock boundaries,
monotonicity between windows and the final member sample.

```python
from s6member import MemberWindows

capture = MemberWindows(cli, socket)
with capture.phase("write"):
    write_and_sync()
with capture.phase("read"):
    verify_file()
# After unmount, stats is the daemon's final JSON object.
record = capture.record(stats, ["write", "read"])
```

Store one record per line. To reproduce per-input results in
nanoseconds from an archive with these phases, run

```sh
python3 benchmarks/hc620/s6member.py samples.jsonl.gz write read
```

Each row identifies the mount by file order and the input by its
zero-based position. Equal `peak_min_ns` and `peak_max_ns` indicate
an exact result. Otherwise the lower bound is the rounded-up mean
and the upper bound is the smaller of the interval total and
lifetime peak. Background I/O can occur outside the measured phases.
The tool checks these gaps for consistent counters and excludes their
work from both adjacent phases.

## Guest checks

The [member tests](../tests/device/device_test.cpp) check errors,
short operations, enable transitions and concurrent sampling. The
[ring tests](../tests/io/uring_test.cpp) distinguish queued attempts
from helper dispatches and preflight refusals. Use
`TAU_SHORA_REQUIRE_URING=1` with the `io uring queue` filter to reject
a fallback-only pass. The [disposable Linux test](../tests/integration/linux-device.cpp)
also checks two different sector sizes, shared metadata and data
timing, failed kernel writes and zone management on memory-backed
null_blk devices.

The [Linux guest run](evidence/s6-member-io.log) passed 225 queue
assertions with the ring required. All 16 journal FUA writes used
the ring. The adapter passed 123 checks at each sector size, 512
and 4096 bytes. The same boot exercised ublk and pool recovery.
The host's fallback-only queue run is excluded from those counts.

The [mounted Linux tests](../tests/integration/linux-zoned.py) also
passed on RAID0, RAID10, RAID5 and RAID6 with v8/Format 2 and
v9/Format 3. The tests query real Linux member counters before and
after sync, kill the daemon after a further volatile overwrite,
discard the caches and check the file after reverse assembly. They
also check final counters on a read-only RAID10 mount and reject a
member snapshot reset. The backing devices in that VM are volatile.
