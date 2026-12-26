# S6-B smoke matrix on mounted shoraFS

The [guest driver](../benchmarks/hc620/s6guest.py) exercises the real
low-level FUSE frontend against four disposable file members. The goal is
to check the six fio workloads, direct I/O, post-write synchronization,
cache removal and reassembly before using physical media. All backing
files are on guest tmpfs. These results cannot establish HC620 seek or
Optane latency, steady-state GC behavior or the physical S6 thresholds.
The [RAID10 dispatch experiment](s6-dispatch.md) uses cloned guest
images and a separate mount per workload to compare admission policies.

## Results

All 144 fio jobs succeeded. All 24 files passed the offline check and
the complete 32 MiB readback after removing external caches. The guest
finished in 704 seconds. The [compressed records](../benchmarks/results/s6-guest.jsonl.gz)
include the fio JSON, separate sync timings, counters and hashes. The
[48-row CSV](../benchmarks/results/s6-guest.csv) gives three-round
medians, rate ranges, latency percentiles and observed queue depths.

T1 increased median random write IOPS on all four layouts, with more work
left for the explicit sync. Across the 24 random-write jobs per stack,
the median and maximum extra sync times were 7.58 and 48.10 ms for
HDD-only and 399.95 and 945.92 ms for T1. Keep this cost separate when
comparing the stacks. fio's timed random-write interval ends before
this sync.

The table reports medians across three fresh runs. Sequential rates are
MiB/s, random rates are IOPS and the last two columns are post-write
`fdatasync` times in milliseconds.

| Layout | Stack | Seq W | Seq R | R QD1 | W QD1 | R QD32 | W QD32 | Sync QD1 | Sync QD32 |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| RAID0 | HDD | 45.6 | 20.5 | 311.0 | 75.8 | 417.0 | 121.4 | 8.1 | 5.9 |
| RAID0 | T1 | 44.3 | 25.6 | 248.8 | 209.5 | 509.3 | 410.3 | 361.6 | 333.6 |
| RAID10 | HDD | 23.1 | 21.5 | 277.4 | 76.3 | 357.5 | 109.3 | 8.0 | 7.4 |
| RAID10 | T1 | 20.0 | 20.6 | 254.1 | 188.3 | 416.9 | 292.6 | 390.2 | 496.3 |
| RAID5 | HDD | 26.6 | 23.9 | 262.7 | 70.4 | 340.5 | 102.9 | 5.8 | 9.1 |
| RAID5 | T1 | 26.6 | 24.7 | 219.4 | 200.5 | 393.7 | 291.2 | 411.4 | 371.5 |
| RAID6 | HDD | 21.2 | 19.5 | 184.8 | 65.9 | 312.4 | 110.7 | 8.0 | 7.5 |
| RAID6 | T1 | 23.5 | 22.9 | 239.6 | 191.7 | 471.3 | 329.0 | 475.5 | 610.4 |

File staging accepted and drained 104.77 MiB. RAID staging accepted
43.56 MiB and bypassed 442.39 MiB. These counters cover the full mounts
including ramp traffic and can count the same bytes at both layers.
The clean tier recorded 386 writes and zero hits. The short run therefore
demonstrates cache population and removal without demonstrating any
benefit from clean-tier hits. No case reported a GC slice or blocking GC.

The requested depth bucket accounted for 100% of the random-workload
samples. Each sequential job transferred just 32 requests and spent
53.125% of the depth histogram in bucket 16. A maximum total latency
of at least one second appeared in 39 jobs, comprising 24 sequential
reads, two sequential writes, four QD32 random reads and nine QD32
random writes. The highest observed latency was 3.413 seconds on a
sequential read. fio's maximum identifies affected jobs but does not
give a count of individual stalls. CPU emulation and host contention
prevent assigning those delays to device service time.

## Method

The December 26 run used QEMU 8.2.2 TCG, `pc-i440fx-8.2`, `-cpu max`,
four vCPUs, 1,536 MiB RAM, Linux 7.0.0-44-generic, Python 3.12 and
fio 3.36. The guest had no network or attached disks. Other builds and
tests shared the host. All cases ran serially in one boot.

Each round ran RAID0, RAID10, RAID5 and RAID6 in order. Each layout ran
first with HDD-only simulation, then with T1 simulation. Every case used
four **new** sparse member files, each with 20 data zones of 4 MiB and
32 MiB of metadata. Native format 9 used a 64 KiB stripe unit, 17 pool
zones and 16 volume zones. shoraFS explicitly selected format 3.

| Layout | Logical zone length | Writable per zone | Volume data capacity |
| --- | ---: | ---: | ---: |
| RAID0 | 16 MiB | 16 MiB | 256 MiB |
| RAID10 | 8 MiB | 8 MiB | 128 MiB |
| RAID5 | 16 MiB | 12 MiB | 192 MiB |
| RAID6 | 8 MiB | 8 MiB | 128 MiB |

Both configurations used four FUSE workers, pipelined appends, no FUSE
forward window, and a 256 KiB in-process file cache. HDD-only means the
external tier and both scratch files are absent. T1 adds a 16 MiB direct
clean tier, 1 MiB of file write staging and 1 MiB of RAID partial-stripe
staging. RAID stripe staging and file staging have separate counters.

The [shared plan](../benchmarks/hc620/s6matrix.py) selects `smoke=True`.
One fio client uses libaio, `direct=1` and seed 47011 on a single 32 MiB
file. The first operation creates the file with `fallocate=none`, writes
it once in 1 MiB requests at QD16, then runs `end_fsync=1`. Sequential
read covers the same range once. Next come random read and write at
QD1, then random read and write at QD32. Each random job uses 4 KiB
requests, a one-second ramp and two timed seconds. The file must already
exist after the first job. No extra prefill or hot-file pinning is used.

Each random write is followed by a separately timed `fdatasync` on a
reopened descriptor. This interval excludes the reopen and is outside
fio's IOPS, latency and wall-time figures. The wall measurement includes
fio startup and any ramp. The rate uses fio's own runtime. Percentiles
use total `lat_ns`, including submission. Warm-up can leave operations
in flight, so the shared parser validates byte, submitted and latency
counts with the configured depth bound.

The guest computes SHA-256 over the complete final file after both random
writes. It unmounts cleanly, checks cache error and dirty counters, deletes
all three T1 files when present, checks format 3 offline, verifies healthy
v9 assembly, and mounts again read-only without any cache paths. Only an
exact length and hash match yields a record. This checks preservation of
the observed post-sync state across a clean restart without caches. It
does not independently reconstruct fio's random payload or simulate a
power cut. Scratch data is removed when each case exits.

## Reproduction

Use the [disposable VM lab](../scripts/vm/README.md), with root inside
the QEMU guest, its marker file, `/dev/fuse`, writable tmpfs at `/tmp` and
`/dev/shm`, `umount`, fio with libaio, Python 3.12, and the two release
executables built with `--shorafs=y`. The recorded guest ran an
initramfs with serial output. Copy the driver and `s6matrix.py` to the
same directory. Set `bin` to the directory containing `shora` and
`shorafs`. Capture guest standard output outside the guest.

```sh
python3 benchmarks/hc620/s6guest.py "$bin"
```

Use `--layout raid5 --stack shorafs-t1 --rep 1` to diagnose one case.
For the complete report, require a successful guest exit, then extract
the 24 records from a full run. The offline report rejects omissions,
duplicates, cache errors, misplaced sync timings and mismatched readback.

```sh
sed -n 's/^S6G //p' guest.log | tr -d '\r' | gzip -n > guest.jsonl.gz
python3 benchmarks/hc620/s6guest_report.py guest.jsonl.gz > guest.csv
python3 benchmarks/hc620/test_s6guest.py
```

The recorded binary SHA-256 digests identify the development build.

```text
984076718cd765b7e172250269210e44508757626544c5563532b6c069ce94c6  shora
b35edf84b8d6d8ad0e1735d8c507a2f06aac81ab46c283da76475a3d134850dc  shorafs
6dc650e993fa28767a316e9a2ea40331941d57c2a8f9534650aa9d223b296308  fio
b9bf9d1463a63a53512e473f3589e66097eb6d40981d6059af231b6ef251a3b9  vmlinuz-7.0.0-44-generic
```

Use the [continuous sequence](s6-sequence.md) to preserve cache and placement history across jobs.
