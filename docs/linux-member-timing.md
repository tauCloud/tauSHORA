# Measuring Linux member operations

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

The snapshot lock is private to one member and protects only numeric
updates and copies. Nothing holds it across an I/O. Counters include
attempts that completed before the snapshot. A request spanning two
samples contributes its entire duration to the second interval.
Subtract cumulative counts, byte totals and total time. Never subtract
maxima. An increased peak identifies the interval maximum. An unchanged
peak is an upper bound.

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
