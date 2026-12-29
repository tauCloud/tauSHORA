# HC620 RAID10 write service and foreground waits

On December 26, 2026, deferring member CLOSE raised a 4 GiB sequential
write from **74.54 to 388.10 MiB/s**. FIFO admission reduced the largest
sequential read latency in the grouped configuration from **11,014 to
110 ms**. Both results are single observations. The [original
matrix](s6-hardware.md) uses three runs per cell, a different volume
size and no path timers. Its rate and P99 acceptance counts stand.

## Sequential writes

| Mode | MiB/s | fio P99 ms | Member data writes | CLOSE calls | REPORT calls | CLOSE in write callbacks, s |
|---|---:|---:|---:|---:|---:|---:|
| Base | 74.54 | 267.39 | 16,384 | 16,352 | 32,768 | 40.859 |
| Defer | 388.10 | 191.89 | 16,416 | 96 | 292 | 0.278 |
| Group | 398.33 | 160.43 | 2,084 | 76 | 292 | 0.264 |
| Fair | 365.49 | 166.72 | 2,084 | 104 | 384 | 0.451 |

In the base run, write callbacks held the guard for a total of 53.041 s.
CLOSE accounted for 77.0% of that time. A CLOSE phase includes waiting
for the member operations and any associated reports. The sum of the
four devices' latencies can exceed wall time because they work in
parallel. With deferral the member data-write count barely changed.
Grouping subsequently reduced that count by 87%, with only 2.6% more
throughput than deferral alone. The stage reported a 4 GiB bypass and
zero grouped bytes in both non-grouped modes.

## Waiting for the maintenance guard

| Mode | Sequential read MiB/s | QD32 read IOPS | QD32 write IOPS | Max read / random read / random write, ms | Random write post-sync ms |
|---|---:|---:|---:|---:|---:|
| Base | 482.34 | 144.75 | 2,623.93 | 8,490 / 30,085 / 4,039 | 738.36 |
| Defer | 391.25 | 117.17 | 3,671.22 | 10,468 / 30,117 / 2,329 | 548.47 |
| Group | 371.86 | 117.81 | 3,615.65 | 11,014 / 30,098 / 2,384 | 516.83 |
| Fair | 367.72 | 113.75 | 3,307.42 | 110 / 371 / 426 | 553.16 |

The slowest base sequential read callback waited 8,488.46 ms and held
the guard for 1.77 ms. While waiting it saw 4,094 other measured
acquisitions. The worst random read waited 30,074.93 ms and held the
guard for 10.15 ms with 4,353 intervening acquisitions. The upper bound
on any single member operation in either window was 41.83 ms. This
directly demonstrates starvation at admission in these runs. The
[116-second RAID6 observation](s6-hardware.md) predates the timers and
cannot be attributed from the RAID10 experiment alone.

In the grouped run the slowest callback of each read workload and
random write saw 4,094, 3,544 and 5,938 intervening acquisitions.
With FIFO all three saw 3. The count includes existing contenders.
The number of measured data callbacks lasting at least a second fell
from 29 to 0. FIFO cost 8.2% of sequential write throughput and 8.5%
of random write IOPS versus Group. Random read P99 rose from 295.70 to
325.06 ms. The measurements do not justify an unconditional switch for
every workload. fio also includes queueing outside the daemon. For
example, Fair's longest random read callback took 75.00 ms while fio
recorded a 371.33 ms maximum. The two maxima need not identify the
same request.

## Reproduction and limits

The [full-size v9 geometry](s6-full-v9.md) used four HC620 members.
Each mode used a new file on the same Format 3 volume, fresh external
caches, four workers, 16 MiB file cache, 64 MiB split cache, 65,536
index cache pages, 512 MiB file and stripe stages, the direct random
clean tier, `--pipeline-writes --pace-resets --path-stats --member-stats`.
The four modes ran once in order. Each row adds to the preceding row.

| Mode | Additional flags |
|---|---|
| Base | None |
| Defer | [`--defer-band-close`](shorafs-band-close.md) |
| Group | [`--append-window-mib 8 --align-append-window`](shorafs-append-groups.md) |
| Fair | [`--fair-requests`](s6-fair-requests.md) |

On current builds pass `--no-defer-band-close` for Base only.
The original build used immediate CLOSE by default.

fio 3.39 ran one direct libaio job at a time with no ramp. Each file
received a full sequential write with end sync, a full sequential
read (1 MiB, QD16), then 30 seconds each of random read and write
(4 KiB, QD32, seed 47011). The post-random-write sync is timed
separately and included in the callback window. Earlier files remain
on the volume until the cache-free, reversed, read-only assembly.
All four sets of 256 evenly spaced page samples matched their
pre-unmount digests. Because location, fragmentation, cache state and
order can affect results, these differences are diagnostic.

The diagnostic build uses `2323f34` with path instrumentation and the
optional sliced audit code. Audit slicing and the staging edit cache
were off for these four profiles. The CLI and FUSE daemon SHA-256
digests were `1c75ad6681c40822a2bd0a6749fc386d134a35357c176ee10a3fa9904d36bb3d`
and `bd8d38a3d3ab4100ff595dfa154ef823ab0f893541f1daf245ca88614eee5bfa`.

[Normalized snapshots](evidence/s6-paths/path-profiles.jsonl.gz) ·
[Measurements](evidence/s6-paths/measurements.csv) ·
[Phase definitions](shorafs-request-stats.md#time-inside-a-callback)

```sh
d=docs/evidence/s6-paths
(cd "$d" && sha256sum -c SHA256SUMS)
python3 benchmarks/hc620/s6paths.py "$d/path-profiles.jsonl.gz" | cmp - "$d/measurements.csv"
```
