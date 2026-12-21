# CMR characterization harness (S2, experiments C1–C6)

`cmr-bench.py` measures whether the conventional (CMR) zones at the start of a
host-managed SMR disk can serve as a durable small-write staging tier when there is
no non-volatile cache. It drives `fio` and a built-in commit driver against raw
block devices, so **it destroys data** in the ranges it writes. It targets four
Ultrastar HC620 disks (4Kn, 256 MiB zones, zones 0–523 conventional = 131 GiB, the
rest sequential-write-required, 128 open zones) and, for comparison, one Intel
Optane P4801X.

Local tests use fake devices and regular files. Hardware runs require explicit
device selection and a separate destructive invocation.

Requirements: Python 3.11+ (standard library only), `fio` with `zonemode=zbd`
support, `sdparm`, and util-linux (`blkzone`, `wipefs`, `lsblk`). `--execute` must
run as root. A dry run also needs read access to the devices (normally root) so that
it can read the zone report and the write-cache bit.

## Usage

```sh
# 1. Dry run (the default): read-only inspection, guard verdict, every command.
sudo python3 benchmarks/cmr/cmr-bench.py run \
    --hdd /dev/disk/by-id/wwn-0x5000cca2xxxxxxx1 \
    --hdd /dev/disk/by-id/wwn-0x5000cca2xxxxxxx2 \
    --hdd /dev/disk/by-id/wwn-0x5000cca2xxxxxxx3 \
    --optane /dev/disk/by-id/nvme-INTEL_SSDPEL1K375GA_xxxxxxxx

# 2. Destructive run: the same arguments plus both flags.
sudo python3 benchmarks/cmr/cmr-bench.py run ... --execute --i-understand-this-destroys-data

# 3. Tables and the decision rule from a results directory.
python3 benchmarks/cmr/cmr-bench.py report /var/tmp/taushora-cmr-20261209T120000Z

# Review the plan without hardware (fake HC620/P4801X devices):
python3 benchmarks/cmr/cmr-bench.py fake-fixture --hdd /dev/disk/by-id/wwn-A \
    --hdd /dev/disk/by-id/wwn-B --hdd /dev/disk/by-id/wwn-C \
    --optane /dev/disk/by-id/nvme-D > /tmp/fake.json
python3 benchmarks/cmr/cmr-bench.py run --fake-sysfs /tmp/fake.json --hdd /dev/disk/by-id/wwn-A \
    --hdd /dev/disk/by-id/wwn-B --hdd /dev/disk/by-id/wwn-C --optane /dev/disk/by-id/nvme-D
```

The first `--hdd` is `hdd0`. It runs C1–C4. C5 uses the first two and three
members by default. With `--protected-mix --c5-ways 2,3,4` each width runs
C4 again against the corresponding C5 commit rate. Only hdd0 runs the far
SMR stream. All selected mirrors receive the same log record in lockstep.
Unused members are inspected.

C6 defaults to offset zero. Supply both `--optane-offset 1088M` and
`--optane-length 8G` with `--optane-spans 1G,8G` for the dedicated data
slice. Both the commit driver and fio use the offset. An oversized span
or log is refused before any device mutation. `run --help` lists every knob: write-cache states,
runtime and ramp, spans, block sizes, queue depths, commit sizes and mode, C4 mixes
and zone count, C5 widths and Optane spans. With the defaults (60 s runtime + 10 s
ramp, three HDDs and an Optane) the plan has 148 runs and takes about 3 hours.

## Safety model

The harness refuses and exits non-zero unless every check below passes. A dry run
performs the same checks with read-only commands and prints the verdict.

1. **Dry run by default.** Without `--execute` the harness only reads sysfs,
   `/proc/self/mountinfo` and `/proc/swaps`, and runs `lsblk`, `wipefs --json` (no
   `-a`), `blkzone report` and `sdparm --get=WCE`. It creates no results directory,
   takes no lock and writes nothing. `--execute` also requires
   `--i-understand-this-destroys-data`. `--fake-sysfs` cannot be combined with
   `--execute`. The `commit-driver` subcommand also refuses to start without that
   flag.
2. **Explicit devices only.** Devices must be given as `/dev/disk/by-id/NAME`
   (`--hdd` repeated, optional `--optane`). The harness never scans for devices and
   never accepts `/dev/sdX`, other `/dev/disk/by-*` links or `-partN` names. The
   symlink must resolve to a block device that is a whole disk (no `partition`
   attribute, `lsblk` type `disk`). Two roles are refused as the same device if they
   share a node, a `major:minor`, or a non-empty serial or WWN. The serial and WWN
   check catches a dual-ported SAS disk seen through two paths.
3. **Device not in use.** For each device the harness requires:
   - no partitions in sysfs and no `lsblk` children;
   - no holders (dm, md, bcache);
   - no mount of the disk or of any partition, checked in mountinfo by `major:minor`
     and by source path;
   - no swap on it;
   - no filesystem or partition-table type in `lsblk`;
   - no signatures from `wipefs`;
   - a successful `O_EXCL` open, which fails while the kernel has claimed the disk.
4. **Zone model.** Each HDD must report `queue/zoned == host-managed`, uniform zones
   matching `queue/chunk_sectors`, and a zone report that covers the whole disk. The
   Optane must report `queue/zoned == none`.
5. **Kernel and drive agree on the write cache.** For each HDD, `queue/write_cache`
   must match the drive's WCE bit (`write back` for 1, `write through` for 0). If
   they disagree, the block layer would strip or keep flush and FUA wrongly, so the
   harness refuses until the disk has been rescanned.
6. **Range verification.** The plan lists every byte range it reads or writes. Each
   HDD range is checked against the parsed `blkzone report`:
   - C1–C3 and C5 ranges, and the C2/C4 log region, must consist entirely of
     conventional zones.
   - The C4 stream range must be whole, zone-aligned sequential-write-required zones
     with capacity equal to length. It is the last `--c4-smr-zones` (default 128)
     zones of `hdd0`, as far from the conventional prefix as possible.
   - Offline and read-only zones are refused.
   - Spans larger than the contiguous conventional prefix are refused. `all` means
     that prefix (131 GiB on an HC620).
7. **Writes stay inside the verified ranges.**
   - Every fio job and every commit-driver run gets an explicit offset and size
     taken from a verified range.
   - Both receive the verified kernel node (`/dev/sdX`), never the by-id name, so a
     `:` in a by-id name cannot split fio's filename list.
   - fio HDD jobs use `--zonemode=zbd` and `--allow_mounted_write=0`.
   - Before each step the harness checks again that every write region and zone
     reset lies inside a verified range of the right kind.
8. **Exclusive hold for the whole run.**
   - Every disk the plan uses is opened `O_EXCL` before the first change and stays
     open until the end. While it is held, no mount, md or dm can claim the disk.
     The same descriptor carries a BSD lock, which tells udev not to probe the disk.
   - fio and the commit driver open the disk without `O_EXCL`, so the hold does not
     block them.
   - `flock` on `--lock-file` (default `/run/lock/taushora-cmr-bench.lock`, opened
     with `O_NOFOLLOW` and required to be a regular file) prevents overlapping runs.
9. **Re-validation during the run.** Before every step the harness confirms that
   each by-id link still resolves to the same node and `major:minor`, has no
   holders and is not mounted. Otherwise it aborts.
10. **Zone resets.**
    - Before every C4 SMR run the harness resets exactly the verified stream zones.
      It issues the `BLKRESETZONE` ioctl on the held `O_EXCL` descriptor rather than
      running `blkzone reset`, which wants its own exclusive open. The exclusive hold
      therefore never has to be released.
    - A ranged `blkzone report` must then show every zone empty, with the write
      pointer at the zone start.
    - fio's zbd mode may also reset full zones inside the same job range if a run
      wraps. The default 32 GiB range is sized so that a 70 s run does not wrap.
11. **Write cache changes and restore.**
    - Before changing anything the harness records the original WCE bit of every HDD
      it toggles in `wce.json` and prints it.
    - It changes the bit only with `sdparm --set=WCE=0|1`. This sets the current mode
      page and does not save it, so a power cycle also reverts it.
    - After every change it verifies the bit with `sdparm --get`. It then writes `1`
      to `/sys/block/X/device/rescan` so the kernel re-reads the caching page, and
      refuses to continue unless `queue/write_cache` matches. Without the rescan a
      SAS disk can keep a stale `queue/write_cache`, and a run meant to be durable
      would run cached.
    - A `finally` block restores the original state and verifies it the same way. It
      runs on success, on failure, on Ctrl-C and on SIGTERM/SIGHUP. Running children
      are killed first, and signals are ignored during the restore.
    - If the restore fails, the harness prints the manual `sdparm` and rescan
      commands and exits 1.
    - SIGKILL cannot be handled; `wce.json` then holds the original values.
12. **Fresh results directory.** The results directory (`--results`, default
    `/var/tmp/taushora-cmr-<UTC time>`) must not exist. It is created with mode
    0700.

### Device identity

`devices.json` records model, serial and WWN only inside the local results
directory. by-id paths usually contain the serial or WWN, so `run.json` (the
arguments) and `commands.log` contain identities too. **Do not commit a results directory.** The
`report` output names devices only by role (`hdd0`, `optane`) and shows only the
kernel release, not the host name. It is the text intended for `docs/` evidence.

## Experiments

Every HDD experiment runs once per write-cache state (`--wce`, default `on,off`).
Every run lasts `--ramp` + `--runtime` seconds and measures only the runtime part.

| ID | What runs | Tool |
|---|---|---|
| C1 | Random write, 4/16/64 KiB × QD1/QD32 × no-FUA/FUA × spans 1 GiB, 16 GiB and the whole prefix, on `hdd0` | fio `rw=randwrite`, `offset=0`, `size=span`; FUA = `sync=dsync` |
| C2 | Sequential log commits in a 1 GiB region at LBA 0, one commit of N KiB each, N = 4/16/64/256/1024, in `fsync` and `fua` mode | commit driver, unpaced |
| C3 | 4 KiB random read, QD1/QD32, same spans as C1 | fio `rw=randread` |
| C4 | Far SMR stream (1 MiB, QD1, last 128 zones) alone, then concurrent with 64 KiB log commits paced at 30% (mix 70/30) and 50% (mix 50/50) of the log's standalone commit rate | fio for the stream, commit driver for the log, started together |
| C5 | 64 KiB log commits mirrored in lockstep to 2 and 3 HDDs | commit driver, one thread per member |
| C6 | C1 (spans 1 and 16 GiB) and C2 on the Optane | same tools, no zone mode, no write-cache toggle |

C4, C5 and the decision default use `fsync` commits; `--commit-mode fua` changes
that.

### Commit driver

`cmr-bench.py commit-driver` is an internal subcommand that `run --execute` starts as
a child process. It uses `O_DIRECT` writes from a page-aligned buffer. One commit is
one of the following:

- `fsync` mode: a `pwrite` of N bytes followed by `fsync`. On a block device,
  `fsync` is an empty `REQ_PREFLUSH`.
- `fua` mode: a single `pwrite` on an `O_DSYNC` descriptor. Linux sends it with
  `REQ_FUA` (`block/fops.c`).

Each commit is timed with `CLOCK_MONOTONIC` from the start of the write to the end of
the fsync, so percentiles are exact per commit rather than sums of separate write and
flush percentiles.

fio is not used for commits because it cannot time a write and its fsync as one
commit. I checked this with fio 3.36:

- per-I/O latency logs contain only the writes;
- `write_iolog` records issue times only;
- `thinktime` sleeps between the write and its fsync, so it cannot pace commits
  either.

With `--rate` the driver starts commits on an absolute schedule. If it falls behind
it catches up rather than sleeping. The latency never includes the pacing sleep.

With several devices, every commit is written to all members in parallel and
completes when the slowest member does: a lockstep mirror. Thread hand-off adds tens
of microseconds.

Samples are capped at `--max-samples` (default 4,000,000 commits, about 100 MB). A
run that reaches the cap stops early and is flagged `truncated`.

### Notes on the measurements

- **FUA.** If `queue/fua` is 0, the block layer emulates FUA with a post-flush.
  Every run records `queue/fua` and `queue/write_cache` of its devices in its meta
  file, and the report marks such FUA results `(emul)`. With the write cache off,
  FUA and flushes are no-ops, which is the effect being measured.
- **C4 mixes.** `SMR/LOG` means the log commits are paced at LOG% of the log's own
  standalone commit rate. That rate comes from the C2 run with the same write-cache
  state, mode and commit size. If C2 is not in the plan, C4 first runs its own
  log-only reference. The SMR stream is not throttled.
- **C4 results.**
  - SMR throughput loss = 1 − mixed SMR bandwidth / SMR-only baseline in the same
    write-cache state.
  - The log commit latency is measured under that interference.
  - The achieved log rate and share are recorded per run.
  - A mix is **invalid** if its achieved share is more than `--max-share-error`
    (default 5) points from LOG%, for example 21% instead of 30%. An invalid mix
    counts as neither pass nor fail.
- **Zone mode.** fio HDD jobs use `zonemode=zbd`. Conventional zones accept random
  writes, and all ranges are zone-aligned, so fio does not round them.

### SCSI counter attribution

When Linux exposes both `ioerr_cnt` and `iotmo_cnt`, each measured step
records them before submission and after completion on every HDD. A
change stops the run and enters WCE restoration. Each device rescan
has separate before and after counters in `wce.json`. A rescan can
increment `ioerr_cnt` even with idle media. Establish this with isolated
per-device controls and inspect the kernel log before attributing such
a delta. Never subtract a fixed allowance from data I/O counters.

## Results directory

| File | Content |
|---|---|
| `run.json` | arguments, `uname -a`, `fio --version`, sdparm/blkzone/lsblk versions, verified ranges, notes, `fake` flag |
| `devices.json` | per role: by-id path, node, `major:minor`, size, model/serial/WWN, queue attributes, zone geometry, WCE at inspection |
| `wce.json` | original WCE bits, every change with sdparm read-back and kernel `queue/write_cache`, restore status |
| `commands.log` | timestamped destructive actions: sdparm, rescans, zone-reset ioctls, every fio and driver command line |
| `runs/<id>.meta.json` | experiment, parameters, exact argv of each program, `queue/fua` and `queue/write_cache` per device, C4 reference and target rate, start/end, status |
| `runs/<id>.json`, `runs/<id>.log` | fio JSON output and fio's stdout/stderr |
| `runs/<id>.commit.json`, `runs/<id>.commit.log` | commit-driver result (commit rate, exact commit/write/sync percentiles, per-member percentiles for C5) and its stderr |

Run IDs encode the parameters, for example `c1-wce1-bs4k-qd32-fua1-span131g`,
`c2-wce0-fsync-n64k`, `c4-wce1-mix70-30`, `c5-wce0-ways3-fsync-n64k` and
`c6-c2-fua-n4k`.

## Decision rule (`report`)

`report RESULTS` prints one table per experiment and then evaluates the S2 rule
separately for each write-cache state. The commit mode is `--decision-mode`
(default `fsync`, the group-commit fsync of the plan) and the commit size is
`--commit-kib` (default 64). All three conditions must hold:

1. **C2 group-commit p99 ≤ 20 ms** (`--max-commit-p99-ms`).
2. **C4 log commit p99 under interference ≤ 20 ms**, for every valid mix. The C4 log
   must have run in the decision mode.
3. **SMR throughput loss ≤ 15%** (`--max-smr-loss-pct`) in the worst valid C4 mix.

FUA results are always reported. They decide the rule only when `--decision-mode fua`
is given explicitly. The C4 log must then also have been run with
`--commit-mode fua`.

A state **fails** as soon as one valid measurement fails. It is **inconclusive** if
nothing fails but data is missing or a mix is invalid.

Verdicts:

- **Consider staging** only when the same WCE state passes all three gates
  and every planned C5 width and its protected C4 mixes have complete,
  passing measurements. Missing protected evidence keeps the minimal WAL.
  No benchmark changes the storage policy automatically.
- **CMR holds only metadata and a minimal WAL** if the rule fails for every state.
  Without T1, durable small writes go directly to open SMR zones and GC repacks them.
- **Inconclusive** otherwise. `report` then exits with status 2.

C3 has no automatic rule. CMR is not used as a data read cache unless the C3 table
contradicts that expectation. C5 and C6 are reported for the cost of a protected
WAL and the benefit of T1.

## Tests

```sh
python3 -m unittest benchmarks/cmr/test_cmr_bench.py
```

The tests use `FakeSystem` with a fake fio and a fake commit driver. They cover:

- argument parsing;
- blkzone parsing;
- every guard refusal, including a stale kernel write cache and a duplicated serial
  or WWN;
- plan generation and range containment, including C4 rates taken from C2;
- the commit driver itself, run against regular files: pacing, range containment,
  mirroring and the sample cap;
- execution:
  - WCE restore after a failure, SIGTERM and SIGHUP;
  - a WCE read-back mismatch and a stale `queue/write_cache` after a set;
  - a failing restore (exit 1 with the manual command);
  - `lock_device` failing after WCE was recorded;
  - device changes, mounts, zone-reset verification, the lock file (including a
    symlinked one) and the fresh-directory rule;
- the report: decision rules, invalid C4 mixes, FUA emulation marking and the
  threshold options.

No test opens a block device.
