# S6 · Small files and mixed I/O on mounted filesystems

The [driver](../benchmarks/hc620/s6files.py) runs the same Linux file
operations on shoraFS and XFS. These are application timings. Keep them
separate from the [direct fio jobs](s6-method.md) and from in-process
[Format 3 measurements](shorafs-v9-perf.md).

## Run and replay

Use Python 3.11 or later and an absolute directory path. Smoke accepts
an ordinary directory and has a 50 s alarm. To exercise both programs
locally, run from the repository root.

```sh
mkdir -p local
out=$(mktemp -d "$PWD/local/s6-files.XXXXXXXX")
TMPDIR="$out" python3 -B -m unittest discover -s benchmarks/hc620 -p test_s6files.py
tool=benchmarks/hc620/s6files.py
report=benchmarks/hc620/s6files_report.py
mkdir "$out/work"
python3 -B "$tool" "$out/work" --smoke --label local-a > "$out/a.jsonl"
python3 -B "$tool" "$out/work" --smoke --label local-b > "$out/b.jsonl"
python3 -B "$report" --baseline local-a "$out/a.jsonl" "$out/b.jsonl"
```

Full runs require a dedicated mount with a different device number
from its parent. Verify the source, geometry, disposable status
and exclusive use before starting. Keep the [hardware guards](../benchmarks/hc620/README.md#before-reserving-the-disks)
and the [guest restrictions](s6-native.md#reproduce) in place. The driver
takes no devices and does no provisioning, mounting or cache administration.
It rejects symlink paths and the filesystem root, pins the directory
and creates one private `s6-files-*` directory. File creation is exclusive.
Successful runs remove the directory. On error or timeout inspect any
remaining directory before cleanup. Discard incomplete output.

Choose a common `series` identifier for one documented setup, including
the member set, layout, capacity, conditioning and cache budget. Use a
distinct label for each stack. Keep output on a separate filesystem.
For example, with the two mounts prepared **in turn** on the same members,
run each command at the corresponding step of round `rep`.

```sh
series=hm-raid10-hdd
rep=1
python3 -B "$tool" "$xfs_mnt" --full --series "$series" --rep "$rep" --label xfs-zoned > "$out/xfs-$rep.jsonl"
python3 -B "$tool" "$shora_mnt" --full --series "$series" --rep "$rep" --label shorafs > "$out/shora-$rep.jsonl"
```

Repeat with fresh deployments for rounds 2 and 3. Rotate stack order.
Full runs have a four-hour alarm and a five-minute timeout at each
worker barrier. A blocked process can still have to wait for the kernel
to return from uninterruptible I/O. The free-space check
covers the two simultaneous payloads (17 MiB smoke, 320 MiB full).
Allow additional space for metadata, dead extents, writeback and GC.
Full runs also hold the 256 MiB stream in memory.

```sh
python3 -B "$report" --baseline xfs-zoned "$out"/xfs-*.jsonl "$out"/shora-*.jsonl > "$out/cells.csv"
```

## Fixed order and verification

| Work | Smoke | Full |
|---|---:|---:|
| Directories of eight files per size and in the source tree | 2 | 128 |
| Appends per writer and separate rename transactions | 8 | 256 |
| Seeded file for each overwrite case and for the mixed writer | 1 MiB | 64 MiB |
| 4 KiB overwrites per standalone case | 64 | 4,096 |
| 1 MiB calls per sequential pass | 16 | 256 |

1. Create 4 KiB files, then repeat the whole sequence at 16 and 64 KiB.
   Each create includes write, file fsync and close. Sync each directory
   after its last create and last unlink. Between creation and removal,
   stat every file, list each directory and read every file. Repeat those
   three passes warm. Open a fresh [directory handle](shorafs-directory.md)
   for each listing. Check types, sizes, exact names and contents.
2. Three threads start together. Each appends 4 KiB to its own log with
   `O_APPEND` and calls fsync on every append. Sync the directory before
   starting. Reopen and check every log in order. Then time each temporary
   file create, 4 KiB write, fsync, close, rename to a new final name and
   parent fsync as one operation. Check every published file.
3. Start each overwrite case with a separate fully written and synced
   file. Draw 4 KiB positions uniformly with replacement. For the hot case,
   select 1/32 of the pages and rewrite each once per shuffled pass for
   eight passes. Sync every eight writes and any final partial batch.
   Reopen and compare the whole file, including untouched pages.
4. Write a large file sequentially with final fsync, then read it cold and
   warm. A second thread overwrites a separate populated file at one random
   4 KiB position per MiB. Repeat the positions with new contents each pass.
   Both workers start together and rendezvous every eight operations.
   The small writer syncs every eight writes. Check every sequential read,
   the file length and all bytes of the second file after each pass.
5. Extract a generated tar archive from memory, check all names and contents,
   then delete the tree. A sample covers one module directory and its eight
   C++ files. Sync each extracted file, then the directory and its parent.
   On deletion sync the empty directory before removal and the parent after.

Seed 47011 fixes the address traces and binary payloads. The driver
prepares data outside timed calls. It requests `POSIX_FADV_DONTNEED` on
the synced small and large files before the first read sequence. **Cold**
means first pass after this hint. It cannot evict dentries, guarantee page
eviction or clear daemon, tier or drive caches. The create and advice
steps already resolve the names. Warm repeats on the same mount without
another hint. shoraFS uses direct FUSE I/O and XFS can use the page cache.
These runs measure those paths with ordinary opens. No global cache drop
or remount occurs.

## Reading the comparison

Each successful invocation emits one JSON line with settings, run ID,
label, repetition, verification status and all 36 rows. Times use a
monotonic clock. Each sample includes the operation's syncs, descriptor
checks at open and any inline data checks. Preparation and separate
verification fall outside the timed phase. Concurrent rates use the
interval from first start to last finish, including
barrier waits. Individual call times exclude those waits. The two mixed
rows share one interval. A faster stream can spend time waiting for its
peer. List and tree rates count directories per second.

The [report](../benchmarks/hc620/s6files_report.py) reads JSONL or
JSONL.gz, checks the workload set, counts, raw nanosecond samples, rates
and nearest-rank latencies, and rejects duplicate runs or repetitions.
All labels need the same rounds and settings, including series, kernel,
Python version and profile. The series is an operator declaration.
The report cannot check the physical setup or independence of runs.

CSV rates use operations/s or MiB/s for the sequential stream. Report
the median of per-run rates, p50 and p99, and the largest observed maximum.
Each ratio divides the candidate value by the corresponding baseline
value. Smoke rows and previews with fewer than three paired rounds cannot
win. A full row wins only with a strictly higher median rate and no higher
median p99 over rounds 1–3. Read both mixed rows together. A row win
says nothing about the other workloads.

Follow the [S6 evidence layout](s6-hardware.md#archived-results) for a
hardware series. Keep the scrubbed run records, regenerated CSV, run
sheet and SHA256SUMS together under a new evidence directory. Keep raw
device identities, paths and command logs private. Readback here checks
live contents. It cannot establish recovery after unmount or power loss.

## Controls

* **CMR disks.** Use conventional XFS on healthy, fully synchronized
  mdraid. Match member count, RAID level, mirror layout, stripe unit and
  usable range. Check XFS stripe geometry. Record md metadata, bitmap,
  parity protection and XFS log placement. Wait for resync and rebuild
  to finish. A plain CMR disk lacks the sequential zones required by
  [native shoraFS](shorafs.md). CMR md versus physical HM-SMR is a
  cross-media reference. Keep it out of same-media win counts. File-backed
  emulation and the conventional prefix of an SMR disk are separate cases.
* **HM-SMR disks.** Ordinary md plus conventional XFS cannot perform
  arbitrary in-place writes to sequential-write-required zones. For an
  md control use [dm-zoned per member below md](hc620-dm-controls.md)
  and conventional XFS. Reset or independently condition the translation
  state between rounds. Record free conventional buffers and reclaim.
  For [zoned XFS](s6-native.md#geometry-and-checks) use a supported kernel
  and xfsprogs, a native zoned realtime export and protected conventional
  metadata on the same HDD array. Check realtime inheritance on a test
  file, zone capacities and open/active limits. Without a suitable
  random-write metadata device or zoned support this control is unavailable.
  It shares the native RAID layer with shoraFS. Keep it distinct from md.
* **Both.** Hold CPU, RAM, kernel, WCE and flush policy, scheduler,
  preconditioning, occupancy, idle criteria and mount options such as
  atime policy fixed where possible. Record deviations, versions, flags,
  stripe geometry, worker counts, metadata budgets, errors, member traffic
  and final drain time. Start HDD-only. Compare SSD tiers separately with
  matched budgets and persistence requirements. Do not disable barriers
  or count unsynced completion as durable. A fresh subdirectory alone
  cannot restore the initial device or cache state.
