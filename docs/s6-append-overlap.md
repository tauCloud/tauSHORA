# S6 · Computing source checksums during member I/O

The existing [deferred close](shorafs-band-close.md) experiment can now
overlap source-data CRC32C with member writes. In the four-caller
simulation with 2 ms of added service per member MiB, paired elapsed
time through sync fell by **3.86% on RAID10** with a 4 MiB append window.
The effect shrank at longer service times. Deferred close remains opt-in.

## Ordering

Only an eligible native v9 pipeline ticket with complete stripes,
deferred close, read-time verification and no staging batch takes
this path. RAID0 retains its existing member-parallel encoder.
Admission copies each source shard into ticket-owned storage and
calculates parity and parity checksums before submission. After
submission the caller hashes the original immutable input, including
the private prefix used when sealing an earlier partial stripe.
Identical mirrors receive the same checksum. Checksums are complete
before index prefetch or release of the zone lock. No caller span
survives admission. The normal poison and completion rules, FUA path,
durable ordering and format remain unchanged.

The [native recovery tests](../tests/array/v9_recovery_test.cpp)
reuse the caller's buffer, check every shard against independent
encoders, scrub, discard volatile state and compare the reopened
data. Cases include mirror, four-member RAID10, rotating RAID5 and
ten-member RAID6. The [file tests](../tests/fs/v9_test.cpp) also
exercise interrupted publication with deferred closes.

## Paired experiment

[216 trials](../benchmarks/results/s6-append-overlap.csv) ·
[18 summaries](../benchmarks/results/s6-append-overlap-summary.csv)

The table gives medians for the 2 ms setting with four callers. Times
are in milliseconds for **48 MiB**, with the baseline followed by the
candidate. Overlap is the time spent hashing input while at least one
member write was active. The final column is the median of six paired
percentage changes in wall time including the last sync.

| Layout and window | Submit | Wait for completions | Guard held | Overlap / source CRC | Including sync |
|---|---:|---:|---:|---:|---:|
| RAID10 direct | 0.57 / 0.52 | 101.62 / 96.85 | 118.92 / 115.29 | 4.08 / 4.91 | −1.25% |
| RAID10 4 MiB | 0.34 / 0.27 | 88.12 / 81.89 | 113.77 / 107.38 | 4.62 / 4.87 | −3.86% |
| RAID10 8 MiB | 0.29 / 0.27 | 83.89 / 80.49 | 113.74 / 111.10 | 5.10 / 5.21 | −2.03% |
| RAID5 6 MiB | 0.32 / 0.25 | 57.82 / 52.50 | 85.17 / 80.12 | 5.04 / 5.21 | −5.06% |
| RAID6 4 MiB | 0.32 / 0.33 | 85.86 / 80.95 | 117.47 / 113.44 | 4.80 / 5.04 | −2.66% |
| RAID0 control 4 MiB | 0.31 / 0.28 | 47.06 / 47.58 | 67.46 / 67.96 | — | +0.74% |

The worst increase in caller CPU time was 6.54% for RAID10 at 8 ms
per MiB with an 8 MiB window. For the RAID10 4 MiB row above, aggregate
member time divided by elapsed write time rose from 2.55 to 2.62.
Dividing by the union of member service intervals instead gave 3.34 and
3.26. Peak active writes remained four. None of these ratios describes
physical queue depth.

These instrumented measurements use `7338855` and the source CRC change
alone, Clang 18 at -O2. The integrated version also spells out the
existing non-batched requirement. Private timestamps delimited encoding,
submission, source CRC, prefetch, completion wait and close handling.
The baseline hashes input during encoding. Its separate CRC field
measures adjacent timer reads. Member intervals are recorded in the
simulator at the device adapter. Aggregate foreground wait can overlap
across callers. The production code has no additional timing calls.

Each trial uses the real maintenance worker on four in-memory members
with separate threaded queues and 16 MiB contiguous transfers. A sleep
of 0, 2 or 8 ms per member MiB precedes the simulated data write.
Each member has 44 zones of 256 MiB. Format 3 has 40 logical zones,
131,072 metadata pages, 16 MiB file cache, 64 MiB split cache and
512 MiB each of file and stripe staging. Stripe units are 64 KiB.
The callers issue consecutive 1 MiB appends under the filesystem
guard, then one sync, discard all volatile writes and scratch and
compare the entire file. All 10.125 GiB of cold readback matched.
Each pair alternates order by repetition. Layout, window and delay
vary in shuffled order. These tests exclude FUSE and real drive
latencies. The archive permits recomputing the summaries, without the
temporary source instrumentation used to collect the raw timings.

```sh
python3 benchmarks/shorafs_overlap.py benchmarks/results/s6-append-overlap.csv | cmp - benchmarks/results/s6-append-overlap-summary.csv
```
