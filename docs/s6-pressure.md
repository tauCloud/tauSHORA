# S6 · Format 3 sustained overwrites at 95% logical occupancy

[中文说明](s6-pressure.zh-CN.md) · [Window data](../benchmarks/results/s6-pressure.csv)

The [simulation](../benchmarks/shorafs-v9-pressure.cpp) completed
98,304 overwrites, 12,288 syncs and 96 cache-free recoveries across
four layouts. All 1,254 MiB of recovered content matched the expected
bytes. There were no one-second calls. **GC moved 15.3 times as much
data as the foreground wrote.** With 38 of 40 logical zones live,
the filesystem repeatedly needed synchronous cleaning.

These are shared-host wall times for sparse in-memory v9 devices.
The simulation omits physical storage latency and FUSE. The 32 KiB
batches keep staging well below saturation. Evaluate full-drive
occupancy, cache saturation and physical power failure separately
from this trace and the [32 GiB hardware comparison](s6-hardware.md).

The [256 MiB zone trace](s6-realzone.md) repeats the 95% test with a
19 GiB file on RAID10. It reproduced multi-second stalls.

## Reproduce

The archived run used the engine at `66b758c`, GCC 13.3, xmake 3.1.1
and C++20 release mode. Run from the repository root. The executable
has no device or input path arguments. Check the exit status before
using the CSV. It emits each row only after verifying recovery.

```sh
mkdir -p local/pressure
export XMAKE_CONFIGDIR="$PWD/local/pressure/config"
xmake f -P "$PWD" -o "$PWD/local/pressure/out" -m release --tests=n --benchmarks=y --ccache=n
xmake -P "$PWD" -j2 shora_fs_v9_pressure
local/pressure/out/linux/x86_64/release/shora_fs_v9_pressure >local/pressure/run.csv
python3 benchmarks/shorafs_pressure.py local/pressure/run.csv
```

The [checker](../benchmarks/shorafs_pressure.py) validates all 96
windows, coverage, byte counts, GC and cache activity, stall counts
and timing consistency. It prints the rows of the table and aggregate
counters. Supply `benchmarks/results/s6-pressure.csv` to check the
archived run.

## Workload

Each configuration starts with four new simulated drives of 44 physical
128 KiB zones and 128 MiB sparse metadata space each. Use 4 KiB blocks,
64 KiB stripe units, 40 logical zones and 1,024 file index pages. Usable
capacities are 20, 10, 15 and 10 MiB for RAID0, RAID10, RAID5 and RAID6.
Fill one dense file to exactly 95% of usable capacity. Verify the live
fraction after every window.

All modes use the write pipeline with the clean file and native stripe
caches off. Stage 1 enables both file staging and RAID partial-stripe
staging, each with 1 MiB of volatile memory. Split 1 enables a 64 KiB
[checksum cache](s6-split-cache.md) independently.

Each configuration runs six consecutive windows of 1,024 aligned 4 KiB
overwrites. Start `std::mt19937(987654)` once per configuration. For every
four writes use the first eighth of the file for three page indices
and the entire file for the fourth. Generate fresh bytes for every
update. A run writes 24 MiB with repetitions. The trace need not touch
every page.

Call `maintain()` then `sync()` after every eight writes. Time the three
operations separately. Time each enclosing batch from data generation
through sync. These measurements overlap. Include generation, timing
and dirty-page checks in throughput. Exclude prefill and recovery.
Use nearest-rank p99 over 1,024 writes and 128 sync, maintenance and
batch samples per window.

Require an empty file stage after each sync. At each window boundary
check reclamation, relocation, writeback accounting and cache errors.
Fork a copy of the still-mounted members, discard unpersisted writes
and both staging layers, then open the copy read-only without split
hints. Check name, length, allocation and every byte before continuing
on the original mount.

## Observations

Throughput divides 24 MiB by the six measured windows' combined
duration. Latencies are worst window p99 / group maximum in ms.
Moved and read columns use MiB. Reads count Format 3 `payload_read`
before the separate replay and exclude lower-layer traffic.

| Layout | Stage | Split | MiB/s | Write | Sync | Batch | Resets | Moved | Read |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| RAID0 | 0 | 0 | 5.02 | 8.765/22.950 | 0.325/0.793 | 24.396/26.130 | 794 | 373.5 | 423.6 |
| RAID0 | 0 | 1 | 5.37 | 7.947/11.208 | 0.185/0.825 | 15.646/16.769 | 794 | 373.5 | 373.5 |
| RAID0 | 1 | 0 | 4.61 | 0.012/0.052 | 21.604/21.692 | 21.650/21.735 | 810 | 381.6 | 431.6 |
| RAID0 | 1 | 1 | 4.40 | 0.009/0.162 | 32.758/39.918 | 32.808/39.970 | 810 | 381.6 | 381.6 |
| RAID10 | 0 | 0 | 3.35 | 11.372/14.902 | 1.095/4.901 | 26.745/28.633 | 1460 | 341.3 | 372.4 |
| RAID10 | 0 | 1 | 3.67 | 8.062/39.557 | 0.791/5.038 | 20.500/46.105 | 1460 | 341.3 | 341.3 |
| RAID10 | 1 | 0 | 3.41 | 0.009/0.739 | 23.299/87.061 | 23.346/87.108 | 1575 | 370.1 | 401.6 |
| RAID10 | 1 | 1 | 3.29 | 0.009/2.008 | 28.134/92.213 | 28.202/92.266 | 1575 | 370.1 | 370.1 |
| RAID5 | 0 | 0 | 3.61 | 18.089/34.479 | 4.178/4.641 | 42.533/44.331 | 1031 | 363.0 | 404.4 |
| RAID5 | 0 | 1 | 4.43 | 9.819/30.309 | 0.225/1.295 | 18.325/38.364 | 1031 | 363.0 | 363.0 |
| RAID5 | 1 | 0 | 3.59 | 0.016/1.590 | 32.602/59.508 | 32.669/59.558 | 1099 | 388.6 | 429.8 |
| RAID5 | 1 | 1 | 3.56 | 0.010/4.039 | 30.355/30.456 | 30.425/30.534 | 1099 | 388.6 | 388.6 |
| RAID6 | 0 | 0 | 4.50 | 5.454/6.729 | 0.103/0.213 | 13.892/14.106 | 1460 | 341.3 | 372.4 |
| RAID6 | 0 | 1 | 4.33 | 5.517/12.421 | 0.130/0.221 | 15.652/16.425 | 1460 | 341.3 | 341.3 |
| RAID6 | 1 | 0 | 3.78 | 0.007/0.131 | 15.598/18.157 | 15.654/18.205 | 1575 | 370.1 | 401.6 |
| RAID6 | 1 | 1 | 3.81 | 0.008/0.062 | 18.641/19.257 | 18.690/19.321 | 1575 | 370.1 | 370.1 |

The longest write, maintenance step, sync and whole batch took 39.557,
4.694, 92.213 and 92.266 ms respectively. Staging reduced individual
write p99 while shifting the delay to sync. Compare whole batches
alongside write latency.

* 384 MiB of foreground writes triggered 19,608 logical resets and
  19,608 blocking GC calls. The 5,859.0 MiB relocated exclude RAID
  redundancy and metadata. Tiny zones and two zones of remaining space
  put unusually high pressure on the collector.
* The file stage accepted 192 MiB, drained 190.797 MiB and replaced
  1.203 MiB before writeback. The RAID stage saw 69,010 writes.
* Paired split on/off runs matched in resets and relocated bytes for
  every window. There were 10,164 split hits and zero misses. Across the
  48 windows with hints, payload reads fell from 3,237.5 to 2,929.5 MiB,
  equal to the relocated bytes in each window. The hint cache covered
  the whole volume. Larger working sets can collide and evict entries.

## Short packs and maintenance

The [baseline](../benchmarks/results/s6-pressure-baseline.csv) at
`20579fd` and [retest](../benchmarks/results/s6-pressure-prefix.csv)
use the same stamped workload, after the write admission changes.
Each includes 96 successful cache-free checks. The
[placement rules](rfcs/0039-shorafs-admission.md#short-packs-and-exact-fits)
let a staged pack use a smaller, independently funded prefix.

| Work over 384 MiB of overwrites | Baseline | Retest |
|---|---:|---:|
| Relocated MiB | 5,874.70 | 5,513.21 |
| Logical resets | 19,662 | 18,462 |
| Blocking collections without staging | 9,490 | 8,186 |
| Blocking collections with staging | 10,172 | 7,924 |
| Collections completed by maintenance | 0 | 2,352 |

Relocation fell by 6.15% and blocking collections by 18.07%. Repeating
the runs in reverse order reproduced the work counts. Timing varied.
In the linked runs the worst window sync p99 fell from 16.710 to
10.788 ms and the longest batch from 28.298 to 13.944 ms, while the
longest maintenance call rose from 0.946 to 6.200 ms. The exact-fit
maintenance rule only applies to small zones. The
[256 MiB device-zone trace](s6-realzone.md) measures the larger case.
