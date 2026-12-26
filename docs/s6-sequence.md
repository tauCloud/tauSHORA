# S6 · Following a workload through one mount

See [54 complete sequences](s6-sequence-results.md) or the
[Chinese report](s6-sequence-results.zh-CN.md) for the measured
callback waits, application latency and recovery checks.
The [Linux zoned variant](s6-zoned.md) uses the same file jobs with
four memory-backed zoned block devices and per-member timing.

The [sequence driver](../benchmarks/hc620/s6sequence.py) rehearses the
application order of the [hardware matrix](s6-hardware.md) on a small
RAID10 volume. Unlike the [isolated tests](s6-candidate.md), the file,
placement decisions, cache history and maintenance worker persist
from one measured job to the next. The [window verifier](../benchmarks/hc620/s6windows.py)
reconciles nine phases with the complete daemon report at unmount.

| Phase | Required work |
|---|---|
| Warm | 32 MiB sequential write, 1 MiB QD16, final sync |
| Reclaim | Truncate and sync, collect until both written and live data are zero |
| Sequential write and read | 32 MiB each, 1 MiB QD16, final sync on write |
| Random read and write at QD1, then QD32 | 4 KiB, 1 s ramp and 2 s measured per job, extra timed fdatasync after each write job |
| Digest | SHA-256 over all 32 MiB before unmount |

The warm and measured writes have the same fio parameters and distinct
callback windows. The digest covers the final mixed workload. The
driver requires a clean exit, removes all scratch files, checks native
v9 and Format 3, remounts read-only with members 3, 2, 1, 0 and compares
the entire file with that digest. This detects changes across remount.
The independent known-content tests remain important for detecting an
incorrect result already present before unmount.

## Modes

Each repetition uses a fresh sparse source and one identical copy per
trial. Each copy has four file members, 24 logical zones of 8 MiB,
64 KiB units, four FUSE workers, a 256 KiB file cache and at most
4 MiB for split checksums. The T1 configuration adds 767 clean slots,
first-touch random fill and two independent 16 MiB staging areas.
Plain and T1 use the same native v9 pipeline, reset pacing, index
budget and request statistics. Mode order rotates by repetition.
Each adjacent pair alternates which stack goes first.

| Mode | Enabled in addition to base |
|---|---|
| base | No additional options |
| fair | FIFO admission |
| parallel | Concurrent verified short reads |
| paired | FIFO and concurrent reads |
| nearby | Paired plus nearby mirror selection |
| balanced | Nearby plus deferred close and, on T1 only, recent-write retention |
| window4, window6, window8 | Balanced plus a 4, 6 or 8 MiB append window |

The final three configurations allow split windows. The verifier
requires 64 append calls and 64 MiB of append data across the warm
and measured passes. It separately checks each pass's 32 write
callbacks and sync. The number of batches must respect the window
limit and the sync between passes. Timed random writes include ramp
traffic in the staging proof. Callback counts include the ramp.
fio reports its measurement interval. No per-request attribution
between fio and the daemon is implied.

## Run and verify

Use the disposable guest described in [S6-B](s6-guest.md), with the
CLI, writable FUSE daemon, fio and the S6 Python modules. The program
requires the guest marker, QEMU vendor and a private tmpfs at /tmp.
No raw device path is accepted. Run inside the guest with

```sh
python3 -B s6sequence.py /bin
```

Retain complete lines with the `S6W ` prefix removed. The host-side
[reporter](../benchmarks/hc620/s6sequence_report.py) checks all 54
mounts by default. To select a subset pass the same options to both
programs. The summary requires all three repetitions. Rates and fio
latencies use medians over the three runs. Callback maxima and their
component times come from the same slowest callback. Sums include
all repetitions. Use these commands from the repository root.

```sh
python3 benchmarks/hc620/s6sequence_report.py local/all-sequences.jsonl > local/phase.csv
python3 benchmarks/hc620/s6sequence_report.py local/all-sequences.jsonl --summary > local/summary.csv
python3 benchmarks/hc620/s6sequence_report.py benchmarks/results/s6-sequence-smoke.jsonl.gz --rep 1 --stack shorafs-t1 --mode window6
```

The last command replays a [single verified T1 smoke mount](../benchmarks/results/s6-sequence-smoke.jsonl.gz).
It contained 8,400 random write callbacks, 34,406,400 bytes staged and
drained, and five sync callbacks. All nine windows reconciled, with
the warm and measured writes completing in twelve append batches
combined. The smoke record is separate from the comparison.
