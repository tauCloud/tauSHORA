# S6-C · Native filesystem and raw rehearsal

The [guest test](../tests/integration/s6-native.py) runs one reduced
round of the [S6 job generator](../benchmarks/hc620/s6matrix.py) on
fresh v9 file members for each layout and stack. The goal is to check
job compatibility, zoning, synchronization and clean recovery before
any hardware measurements. The four guests ran concurrently under
QEMU 8.2.2 TCG with two virtual CPUs and 3,584 MiB RAM each. They used
Ubuntu Linux 7.0.0-44-generic, fio 3.36, mkfs.xfs 7.2.0 and
btrfs-progs 6.14 with zoned support. The guests had no networking or
physical disks. The [guest event stream](evidence/s6-native.jsonl)
contains all four runs in table order. The
[trace excerpts and SHA-256 hashes](evidence/s6-native.log) identify
the binaries, job generator and test scripts used for this run.

## Coverage

| Layout | Logical zone length / capacity | Raw | Zoned XFS | Zoned Btrfs | Verified reassemblies |
|---|---:|---:|---:|---:|---:|
| RAID0 | 128 / 128 MiB | 4/4 | 6/6 | 6/6 | 3/3 |
| RAID10 | 64 / 64 MiB | 4/4 | 6/6 | 6/6 | 3/3 |
| RAID5 | 128 / 96 MiB | 4/4 | 6/6 | 6/6 | 3/3 |
| RAID6 | 64 / 64 MiB | 4/4 | 6/6 | 6/6 | 3/3 |

Each job used one worker with libaio and direct I/O requested. A 32 MiB
sequential write and read used 1 MiB requests at QD16. The 4 KiB random
jobs requested QD1 and QD32, with one second of ramp and two measured
seconds. Random reads and overwrites targeted the same seeded file.
The write used `fallocate=none` and `end_fsync=1`. After each random
overwrite the runner timed a separate `fdatasync` on the file. Those
times are recorded separately from fio request latency.

The 24 sequential jobs each issued only 32 requests. Their fio QD16
bucket held 53.125% of requests. All 40 random jobs reported 100% in
the requested QD1 or QD32 bucket. Queue depth describes fio's submitted
work, without implying the same parallelism on the underlying media.

fio 3.36 reported `sync_ios=0` even on jobs with `end_fsync=1`. Guest
tracefs recorded 12 successful `fsync` calls from fio, one for each
sequential seed, and 24 successful `fdatasync` calls from Python,
covering 16 random writes and eight independent allocation probes.
A zero fio sync count cannot be used to rule out a final flush.

Raw has no random writes. The test requires an empty first sequential
zone and writes its first 32 MiB exactly once. It uses the entire first
logical zone for fio ZBD addressing, limits sequential I/O to the payload
and sets `read_beyond_wp=0`. The write pointer must stay at 32 MiB after
each read and after reassembly. This also covers the RAID5 gap between
zone capacity and address length.

## Geometry and checks

- All arrays use four simulated members with 32 MiB physical zones,
  192 MiB of conventional space per member, 512-byte logical sectors and
  a 64 KiB member stripe unit. The runner checks zone geometry, write-back
  and FUA through sysfs and `blkzone`.
- XFS uses 130 native data zones and a separate 22-zone native volume
  translated to a 512 MiB conventional device on the same array. Its
  paired export has open/active limits of 106/106. The formatter uses
  `-r rtdev=/dev/ublkb28,zoned=1`. The conventional device is
  `/dev/ublkb29`. The payload must have the XFS realtime flag before
  and after remount.
- Btrfs uses `-O zoned` and must retain DUP system and metadata profiles.
  Both standalone exports use 32 data zones and `--finite-zone-limits`
  on each start, advertising 31/31. This follows the
  [small-volume regression](vm-validation.md#btrfs-small-volume-retest).
- After the last job the runner hashes the full payload, unmounts any
  filesystem, cleanly shuts down the exporter, then reassembles the
  members in reverse order. The second export rechecks geometry and
  compares the SHA-256 digest. After recovery a separate 1 MiB
  `posix_fallocate` and `fdatasync` probe on a new file succeeded on
  all eight filesystem combinations. The probe is outside the fio run.
  Native scrub must pass for every case, plus translated metadata scrub
  for XFS.

## Reproduce

Use the [disposable VM lab](../scripts/vm/README.md) with a zoned-capable
kernel, matching userspace tools, Python 3, fio with libaio and the
repository directory structure. Load ublk_drv, xfs and btrfs in the
guest first. The runner requires the disposable marker, QEMU DMI vendor,
root, vacant ublk IDs 28 and 29 and a binary directory with `shora` and
`shora_ublk_lab`. It takes no external device paths. Preflight only
checks prerequisites. Each run creates its own regular files.

```sh
python3 tests/integration/s6-native.py "$bin" --preflight
python3 tests/integration/s6-native.py "$bin" --layout raid5
python3 tests/integration/s6-native.py "$bin"
```

Use repeated `--layout` or `--stack` arguments for a subset. The transcript
contains one JSON object per line after the `S6 ` prefix. A guest exits
nonzero on a rejected workload or a failed recovery check.

For the additional syscall evidence we mounted tracefs inside each
isolated guest, enabled `events/syscalls/sys_exit_fsync` and
`events/syscalls/sys_exit_fdatasync` during the script, disabled both
events afterwards and retained the fio and Python rows of `trace`.
The runner itself leaves tracing unchanged.

This is a functional rehearsal. Short jobs, virtual CPUs, RAM-backed
members, different per-stack volume sizes and small zones preclude
hardware comparisons. A clean remount does not establish crash or
power-loss durability. The full three-round, 32 GiB hardware matrix
remains a separate measurement.
