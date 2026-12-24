# S4 · HC620 retest with batched appends and Optane writeback

[Earlier comparison](shorafs-tiers.md) · [Call times](../benchmarks/results/s4-hc620-optimized.jsonl)
· [Pooled results](../benchmarks/results/s4-hc620-optimized.csv) · [Recovery tests](evidence/s4-optimized.log)

**Sequential write throughput reached 55.8–57.2 MiB/s** across the
three configurations, up from 11.8–12.3 MiB/s. HDD-only hot reads rose
from 750 to 3,836 IOPS. On the 512 KiB staging budget, bypassing
64 KiB overwrites brought their throughput back within 2% of both
unstaged modes. For this workload, start with append batching and the
read tier. Add write staging when small overwrite throughput matters
more than the maximum wait for sync.

## Application results

Each row pools two trials. Rates include explicit syncs and client work.
The change is relative to the same mode and workload in the
[previous build](../benchmarks/results/s4-hc620-tiers.csv), commit
`78651ee`. All latency columns are milliseconds. Percentiles use the
nearest rank over individual read or write calls. Each sequential row
has two syncs and each overwrite row has 16. The CSV also includes the
warm-up. The runs were on different volumes on the same array. Multiple
changes were enabled together, so this comparison cannot isolate the
contribution of each implementation change.

| Workload | Mode | MiB/s | IOPS | Rate change | p50 | p99 | Max | Sync max |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| Sequential 128 KiB | HDD | 56.673 | 453.38 | +379.4% | 0.104 | 15.608 | 154.312 | 5.118 |
| Sequential 128 KiB | Read | 55.758 | 446.07 | +352.9% | 0.109 | 16.026 | 158.630 | 5.085 |
| Sequential 128 KiB | Read + stage | 57.177 | 457.42 | +378.0% | 0.112 | 15.821 | 155.850 | 5.258 |
| Hot read 4 KiB | HDD | 14.986 | 3836.47 | +411.7% | 0.271 | 0.402 | 0.437 | – |
| Hot read 4 KiB | Read | 45.79 | 11722.22 | -3.4% | 0.084 | 0.141 | 0.349 | – |
| Hot read 4 KiB | Read + stage | 46.113 | 11805.03 | -6.1% | 0.083 | 0.128 | 0.192 | – |
| Overwrite 4 KiB | HDD | 4.073 | 1042.68 | +8.6% | 0.107 | 37.462 | 46.959 | 4.361 |
| Overwrite 4 KiB | Read | 4.033 | 1032.37 | +5.6% | 0.114 | 37.688 | 46.670 | 4.464 |
| Overwrite 4 KiB | Read + stage | 8.437 | 2159.95 | +14.5% | 0.087 | 0.195 | 74.914 | 86.586 |
| Overwrite 64 KiB | HDD | 6.72 | 107.52 | +6.2% | 0.501 | 44.617 | 53.878 | 6.118 |
| Overwrite 64 KiB | Read | 6.875 | 110.0 | +15.3% | 0.524 | 45.427 | 53.166 | 6.622 |
| Overwrite 64 KiB | Read + stage | 6.837 | 109.39 | +32.4% | 0.502 | 43.859 | 54.354 | 6.244 |

The read/write configuration reached 2,160 IOPS on small overwrites,
about twice the HDD-only rate. There were trade-offs. Its 4 KiB write
p99 rose from 0.169 to 0.195 ms and its slowest write from 56.3 to
74.9 ms. The worker shares the request lock, so a foreground write
can wait for a batch even without a capacity stall. With Optane, hot
read throughput was also slightly lower than before. Two runs per
mode cannot establish the cause of small differences. No timed call or
explicit sync took a second.

## What changed on the I/O path

- **Sequential writes.** Each mount used `--batch-appends`. The 512
  aligned 128 KiB EOF appends became 64 one-MiB batches per trial.
  Every eighth call normally pays for the HDD publication. The caller
  can see earlier bytes before publication and must check sync errors.
  The option is off by default. It adds at most one MiB of pending data
  per mount and works without a staging device.
- **Small reads.** Writable mounts keep checked CRC32C prefix states
  with a 64 MiB budget. Each 4 KiB cache miss within a verified extent
  can request one page. RAID10 still reads a 64 KiB shard. With the
  same 448 clean-tier hits per trial, the read tier now saves about 28 MiB
  of device reads versus HDD alone. Previously it saved 448 MiB.
  Both figures match the expected miss granularity. The external tier
  still lowers hot read latency. Full extent verification remains
  necessary for mount, GC and runs without prefix states.
- **Writeback.** Each read/write trial staged 8 MiB of 4 KiB updates.
  Replacements absorbed 3.80 MiB, leaving 4.20 MiB dirty to publish.
  The worker issued 11 of the 105 runs. Peak occupancy was 388 KiB
  of 512 KiB, with no foreground pressure drains. Bridging short gaps
  rewrote 976 KiB of verified clean data per trial. This extra traffic
  is the cost of combining nearby dirty pages.
- **64 KiB overwrites.** All 32 MiB bypassed the small staging area.
  This avoids the previous cycle of sixteen direct slot writes and
  reads per request. The 64 MiB sequential file also bypassed Optane.
  Larger staging areas of at least 1 MiB still admit 64 KiB overwrites.
  The experiment provides no estimate for those larger budgets.

### Sync breakdown

The application times individual fsync calls. The daemon records
successful syncs, including an extra unmount sync per trial, from the
start of draining through the return of the native barrier. Time
waiting to acquire the filesystem mutex falls outside those counters.
The maxima in each column can come from different calls. All figures
below are milliseconds.

| Mode | Syncs | Drain total | Drain max | HDD barrier total | HDD barrier max |
|---|---:|---:|---:|---:|---:|
| HDD | 36 | 0.0109 | 0.0005 | 147.0740 | 5.9829 |
| Read | 36 | 0.0110 | 0.0007 | 145.6086 | 6.4822 |
| Read + stage | 36 | 744.5391 | 81.9373 | 161.5307 | 6.1067 |

For the read/write mode, the longest application sync after 4 KiB
overwrites fell from 138.845 to 86.586 ms. Explicit syncs accounted
for about 43% of this phase, down from 73%. The largest internal
drain still took 81.94 ms. The largest array barrier took 6.11 ms.
The next experiment should bound how much dirty work remains at
sync while monitoring write tails and clean gap traffic. After
64 KiB overwrites, the longest sync fell from 137.066 to 6.244 ms.

### Device traffic

Values are MiB from device-wide Linux block counters, with the four
HDDs summed. These cover warm-up and final verification on the initial
mount in addition to the measured phases. The final independent
remount is excluded.

| Trial | Mode | HDD read | HDD written | Optane read | Optane written |
|---|---|---:|---:|---:|---:|
| 1 | HDD | 123.26 | 209.89 | 0.00 | 0.00 |
| 1 | Read | 95.26 | 209.89 | 3.50 | 1.57 |
| 1 | Read + stage | 109.45 | 204.84 | 7.70 | 9.55 |
| 2 | Read + stage | 109.45 | 204.84 | 7.70 | 9.56 |
| 2 | Read | 95.51 | 209.89 | 3.50 | 1.55 |
| 2 | HDD | 123.25 | 209.89 | 0.00 | 0.00 |

## Scope and verification

The [workload and mount budgets](shorafs-tiers.md#workload-and-limits)
are unchanged. The host was tauNAS001 with Linux 7.3.4+deb13-amd64
and four HC620 host-managed drives on native RAID10. We kept the prior
volumes and created six new 3 GiB volumes with 512 metadata pages each.
The file cache used 64 KiB RAM. The RAID stripe cache and kernel FUSE
data cache were disabled. Read caching added 65,536 clean Optane slots.
Read/write caching added 512 KiB of direct scratch. All cache files
were fresh, on the existing ext4 filesystem within a length-limited
8 GiB mapping at offset 1 GiB. The mapping was detached at completion.

The [same client](../benchmarks/shorafs-tiers.py) ran HDD, read and
read/write, then reversed the order. Every run checked reads, compared
all bytes, unmounted, passed the read-only checker and reopened on
HDD alone with the expected SHA-256. Assembly and remount time are
excluded. No WCE change or physical interruption occurred. The 64 MiB
payload used 2.08% of each volume and triggered no filesystem GC.
These short tests cannot establish long-term behavior at high occupancy.

The [fault tests](../tests/fs/staging_test.cpp) check interrupted staging,
combined appends and dense writeback at 20, 22 and 20 persistence sites.
Four cut types, four persistence outcomes and three mirror configurations
give 2,976 recovery checks. They require the synced file to survive loss
of scratch. Separate tests cover a damaged late slot, sparse gaps, idle
publication, failed full-batch rollback and verified partial reads.
The [95% occupancy cases](../tests/fs/gc_test.cpp) use simulated drives.
See the [policy](rfcs/0034-shorafs-t1.md) for limits and failure semantics.

Recompute and verify the published table from the repository root.

```sh
python3 benchmarks/shorafs-tier-report.py benchmarks/results/s4-hc620-optimized.jsonl --verify benchmarks/results/s4-hc620-optimized.csv
```
