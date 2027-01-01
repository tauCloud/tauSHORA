# shoraFS small files

## Where time went

One client and one libfuse worker on one CPU, direct I/O, four regular files
on ext4, native v9 RAID10, 64 KiB units and 128 MiB metadata per member.
The [packet profile](../benchmarks/results/shorafs-create-profile.csv)
uses pipes. The driver supplies the requests. A real mount can send a
different sequence.

Format 3 before the change, 1,000 new files in one directory, 4 KiB each.
Times are means in µs. Service runs from a complete input packet to the
next read, including the reply. Wait covers the guard and enrollment.
Hold measures work under the guard. A separate empty control file adds
one LOOKUP, CREATE and RELEASE to their respective means.

| Packet | Per file | Service | Wait | Hold | Input sleeps | Voluntary / involuntary switches in service |
|---|---:|---:|---:|---:|---:|---:|
| LOOKUP miss | 1 | 2.34 | 0.041 | 2.15 | 0.074 | 0 / 0.45 |
| CREATE | 1 | 6.71 | 0.087 | 6.45 | 0.551 | 0 / 0.45 |
| WRITE | 1 | 13.92 | 0.069 | 13.65 | 0.552 | 0.11 / 0.62 |
| RELEASE | 1 | 4.77 | 0.038 | 4.49 | 0.428 | 0 / 0.93 |

Elapsed time was 38.08 µs/file, daemon CPU 21.81 µs. A separate simulated
library run took 2.57 µs for empty creation and 13.36 µs including the
write. These are independent measurements. The daemon had
1.96 voluntary and 2.50 involuntary switches/file. Input sleeps
count voluntary switches reading a packet, a proxy for worker wakeups.
Only a mount can show Linux's request mix, asynchronous RELEASE, FORGET
batches, cache hits, kernel copies, queueing and actual scheduler wakeups.

The timed loop sends no OPEN or SETATTR. Separate GETATTR and mode SETATTR
probes took 12 and 61 µs once. FLUSH, GETXATTR and ACCESS returned ENOSYS
in 5.5, 5.5 and 4.6 µs once. [Linux](shorafs-posix.md#kernel-cache)
remembers the first two and checks permissions itself. Suppressing FLUSH
can also suppress error checks. Positive and negative timeouts help reused
names, and no-open helps reopens. Neither removes a first miss for each new
name. Keep the zero default timeouts and the existing cache options.

## Changes and limits

- CREATE and WRITE still publish separate edits for immediate visibility.
  No per-file commit is required. At 20,000 files there were three placement
  scans and 19,997 tail hits. No worker handoff precedes the guard.
- For indexed writes ending within a stripe, install the resident edit
  under the admission locks and grow an unshared tail in place. This skips
  the FIFO and repeated prefix copies on 19,375 of 20,000 writes. Seals,
  preceding tickets, scratch transfers and cold pages keep the existing path.
  Fixed writes that cannot seal skip member buffer acquisition.
- One WRITE in the original 20,000-file profile held the guard for 1.082 s,
  including 1.081 s in submission. The 4 MiB journal pressure limit forced
  a commit. [Large file-backed mounts](durability.md#shorafs-small-files)
  now allow 8 MiB. The new run had zero budget waits and an 8.54 ms maximum
  WRITE. The slowest directory sync rose from 336 ms to 2.02 s in those
  runs. Host latency varied. The limit still applies to longer bursts.

[Member totals](../benchmarks/results/shorafs-create-io.csv) include replicas.
At 1,000 files the write loop issued 124 data writes (8,126,464 bytes),
no metadata writes and no barriers. One shared sync issued four FLUSHes
and two journal FUAs (565,248 bytes in one directory). At 20,000 files
both builds wrote 163,840,000 data bytes in 2,500 writes. Including the
shared sync, two journal transactions became one, eight FLUSHes became
four and six FUAs became four (507 → 494 journal bytes/file in one
directory). Neither burst checkpointed. With fsync per file both issued
39,988 journal FUAs and six checkpoints at 20,000. File fsync, O_DSYNC
and directory fsync keep their barriers. A crash can lose more unsynced work.

## Measurements

[Times in µs](../benchmarks/results/shorafs-create.csv) compare `14945d4`
with this change. Library times are elapsed and process CPU on simulated
members, including all syncs, without emulated device delays. Dispatch wall
time includes Python, pipes and scheduling. CPU covers the daemon. The ext4
control uses Python syscalls. Each cell is the median of three run means,
except file-backed fsync (one run of 32 per case due to device latency).
The full fsync loop runs by default.

Create, write 4 KiB and close, µs/file before → after, excluding sync.

| Files | Directories | Format 3 dispatch | Format 4 dispatch | ext4 |
|---:|---:|---:|---:|---:|
| 1,000 | 1 | 62.9 → 125.8 | 95.9 → 61.9 | 15.1 |
| 1,000 | 64 | 45.1 → 58.3 | 43.9 → 45.8 | 11.5 |
| 20,000 | 1 | 166.1 → 36.1 | 137.3 → 58.3 | 14.1 |
| 20,000 | 64 | 102.2 → 51.4 | 146.9 → 57.9 | 9.7 |

The 1,000-file runs never hit the limit. Three dispatch medians regressed
on this shared host. At 20,000, simulated library time including one
shared sync fell from 20.05 to 18.22 µs/file in one directory on Format 3
and 15.17 to 13.67 on Format 4. Dispatch still pays for round trips, two
edits and mirrored stripe writes. Stat and open/read also remain slower
than local ext4.

On real FUSE mounts (Linux 6.18, WSL2, Format 3, one directory) both
builds alternated on a busy host. At 20,000 files, create, write and
close took a median of 388 µs before and 226 µs after over 12 runs each,
with minima of 126 and 47 µs. At 1,000 files the minima were equal
(47 µs). ext4 took 6 µs. Stat, open and read, rename and unlink showed no
change beyond noise. Most of the remaining gap is the FUSE round trips.

Each case has fresh members. Create empty files, remove them, create with
one 4 KiB write, stat, open and read, rename, unlink, then create with a
write and fsync. Separate phase syncs are outside the timers. `barrier`
times the whole library sync following `write`. `write_and_shared_sync`
includes that sync per file, paired within each run. Dispatch uses known parents,
a positive LOOKUP for stat, LOOKUP/OPEN/READ/RELEASE for read and single
RENAME and UNLINK packets. It excludes FORGET and waits for every reply.

## Reproduction

Use a release build with libfuse 3 and the tests and benchmarks enabled.
For the baseline use the same benchmark sources with the original library
and `--matrix 4`. Use the original daemon for unprofiled dispatch.
The profile requires the timing instrumentation on both builds.
The pipe transport emits `packet opcode count service_ns input_sleeps
voluntary involuntary` totals under `SHORAFS_DISPATCH_PROFILE=1`.

```sh
mkdir -p local/tmp
export TMPDIR="$PWD/local/tmp" XMAKE_CONFIGDIR="$PWD/.xc" PKG_CONFIG_PATH="$PWD/local/s3"
xmake f -P . -m release --shorafs=y --benchmarks=y -o local/bld
xmake -P . -j 6 shora shorafs shorafs_dispatch shora_fs_create shora_tests
bin=local/bld/linux/x86_64/release
b=benchmarks/shorafs-create.py
for i in 1 2 3; do taskset -c 6 "$bin/shora_fs_create" --matrix 8; done
taskset -c 6 python3 "$b" "$bin" dispatch --profile --format 3 --dirs 1
for f in 3 4; do python3 tests/integration/shorafs-create.py "$bin" --dispatch --format "$f" --burst; done
for mode in dispatch local; do
    for n in 32 0 0; do taskset -c 8 python3 "$b" "$bin" "$mode" --sync-files "$n"; done
done
```

With scheduler tracepoint access, count wakeups issued by the whole
process tree, including setup and teardown, in a separate run.

```sh
perf stat -e context-switches,sched:sched_wakeup -- \
    python3 "$b" "$bin" mount --profile --files 20000 --dirs 1 --format 3
```

On a FUSE host, count requests separately from timing. Debug counts
include directory setup and syncs. Use the same filesystem for scratch
and the local control. Remove `--sync-files` for all per-file syncs.

```sh
python3 "$b" "$bin" mount --profile --debug --files 1000 --dirs 1
python3 "$b" "$bin" mount --sync-files 32
for f in 3 4; do
    python3 tests/integration/shorafs-create.py "$bin" --format "$f" --burst
    python3 tests/integration/shorafs-create.py "$bin" --format "$f"
    python3 tests/integration/shorafs-sync.py "$bin" --format "$f"
    python3 tests/integration/shorafs-unlink.py --bin "$bin" --format "$f"
    python3 tests/integration/shorafs-kernel-cache.py --bin-dir "$bin" --format "$f"
done
```

## Logged Format 3

A short directory page records the end cookie on that open handle.
Rewind still checks live names and attributes. A late FORGET now dates
its orphan removal. The first name admitted behind a frozen prefix gets
its own 10 ms window. Previously it could inherit an expired deadline
and start another checkpoint immediately. Explicit sync still commits
the preceding edits.

The following are before → after medians of 22 alternating runs per
build, split equally between two CPU pairs on a shared host. Dispatch
used four tmpfs file members, RAID10, one log file, 32 workers,
`--kernel-cache --no-open` and 128 eight-file directories. CPU covers
the daemon including maintenance. Wall time includes the Python driver
and pipes. Packet counts are inputs. Linux can skip even the READ on a
page hit. List includes one directory GETATTR, READDIRPLUS with checked
attributes and an EOF probe between OPENDIR and RELEASEDIR.

| Operation | Packets/op | CPU µs/op | Ops/s |
|---|---:|---:|---:|
| Warm list, directory | 5 | 69.1 → 55.1 | 6921 → 8581 |
| Warm read, file | 1 | 25.0 → 23.0 | 21341 → 23802 |
| Unlink, file | 2.125 | 40.1 → 38.4 | 15671 → 17494 |
| Delete, module | 21 | 653.7 → 449.6 | 1612 → 1511 |
| Mixed small, cycle | 8.125 | 251.4 → 191.5 | 3451 → 3718 |
| Mixed write, MiB | 2.133 | 2410.6 → 2299.9 | 247 → 244 |

Mixed small creates, writes, overwrites, renames, reads and removes.
Mixed write interleaves 128 MiB of stream writes with 4 KiB overwrites.
The mounted run uses the full parallel S6 streams. Rates were sensitive
to scheduling. On one CPU, nine runs gave 2465 → 3197 deletes/s.

In five separate I/O traces, delete took 414 → 280 log commits and
2868 → 204 member reads for 256 directory syncs. Mixed small took
170 → 45 commits and 996 → 196 reads for 16 syncs. The virtual run
uses 4 KiB files and polls every 50 µs of simulated arrivals. With
the last FORGET after each module sync in both builds, modeled member
time fell from 2081 to 1332 ms across the tree. Remembering EOF cut
child visits from 3072 to 1024. Warm list and read did no
member I/O. These runs do not measure the physical mount.

### Writable directory cache

The [logged directory cache](shorafs-posix.md#kernel-cache) can save
READDIRPLUS and the EOF request. S6 times child stats separately. Its
file read loop also stats the parent, so a warm listing can need just
OPENDIR and RELEASEDIR. Add GETATTR if the directory attributes expired
or the preceding daemon listing invalidated atime. A cached rewind on
the same handle can cost zero requests.

These are separate dispatch medians over 11 alternating runs per case
with the same geometry. The hit column assumes a complete resident
listing and omits the two packets. Linux decides hits on a mount.

| Directory fstat | Packets before → hit | CPU µs/list before → miss → hit | Lists/s before → miss → hit |
|---|---:|---:|---:|
| Cached | 4 → 2 | 43.5 → 57.4 → 22.6 | 12150 → 12657 → 24412 |
| GETATTR | 5 → 3 | 59.3 → 50.2 → 32.2 | 8824 → 7758 → 13451 |

Cached names do not renew the one-second child timeouts. For `ls -l`,
an expired or evicted name can cost a LOOKUP per entry. A live name
with stale attributes can need GETATTR. Large passes can outlast the
timeout and adaptive READDIRPLUS can switch to plain READDIR.
Unlink still needs UNLINK and one FSYNCDIR per eight files in S6.
Final FORGET pins down when an open victim can be reclaimed. Linux
can delay or batch it.

Build with tests, benchmarks and shorafs enabled. Use the same drivers
and dispatch instrumentation on both builds. Run timing, callback CPU
and I/O traces separately. Use `--warm-attrs` alone for the four-packet
case. The last three commands require FUSE.

```sh
xmake -P . -j 3 shora shorafs shorafs_dispatch shora_fs_log_names
bin=bld/linux/x86_64/release
b=tests/integration/shorafs-log-names.py
"$bin/shora_fs_log_names"
python3 "$b" "$bin" --count 128
python3 "$b" "$bin" --count 128 --profile cpu
python3 "$b" "$bin" --count 128 --profile io
python3 "$b" "$bin" --count 128 --cache-hit
python3 "$b" "$bin" --count 128 --cache-hit --warm-attrs
python3 tests/integration/shorafs-log-readdir.py "$bin"
python3 tests/integration/shorafs-log-readdir.py "$bin" --mounted
python3 "$b" "$bin" --mounted
python3 "$b" "$bin" --mounted --profile io
```
