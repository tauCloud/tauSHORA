# S6 · Joining FUSE reads to native and Linux device traffic

[Layout and workload](s6-zoned.md) · [Read API](shorafs-jobs.md#observing-raid-reads-during-a-job) ·
[RAID10 samples](../benchmarks/results/s6-stripe-raid10.jsonl.gz) ·
[RAID10 counts](../benchmarks/results/s6-stripe-raid10.csv) ·
[RAID6 samples](../benchmarks/results/s6-stripe-raid6.jsonl.gz) ·
[RAID6 counts](../benchmarks/results/s6-stripe-raid6.csv)

The observation path uses `shora fs admin SOCKET stripe-reads` on both
read-only and writable mounts. The [collector](../benchmarks/hc620/stripe_windows.py)
reads native counters before the first member snapshot and after the
last. These snapshots enclose the FUSE window, which includes the
random ramp and any final file sync. All three layers use the mount's
monotonic clock. Read-ahead, concurrent reads, metadata activity and
maintenance can cross a boundary. The counters support comparisons
between intervals. They cannot identify the device that delayed a
particular read.

## Six Linux guest trials

The `group` bundle on T1 ran three times each on RAID10 and RAID6
with the binaries from `78c8cf0`. Each trial used a new four-member
null_blk array and a 32 MiB file, checked nine measurement windows
and verified a full digest after removing the cache files and
reversing the member order. The kernel was 7.0.0-44-generic, with
four TCG vCPUs, 3 GiB of guest memory and fio 3.36. The counts below
sum the three trials. The last column divides Linux member data bytes
by the number of read callbacks, including warm-up.

| Layout | Read | FUSE callbacks | FUSE hints | Cached shards | Prefetched shards | Native reads | Linux data reads | KiB per callback |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| RAID10 | Sequential | 96 | 0 | 924 | 924 | 132 | 132 | 1,024 |
| RAID10 | Random QD1 | 2,207 | 2,207 | 2,207 | 2,207 | 2,207 | 2,207 | 64 |
| RAID10 | Random QD32 | 11,241 | 1,773 | 11,057 | 1,770 | 1,746 | 1,746 | 10.13 |
| RAID6 | Sequential | 96 | 0 | 924 | 924 | 132 | 132 | 1,024 |
| RAID6 | Random QD1 | 2,212 | 2,212 | 2,212 | 2,212 | 2,212 | 2,212 | 64 |
| RAID6 | Random QD32 | 10,407 | 1,462 | 10,221 | 1,449 | 1,451 | 1,451 | 9.00 |

At QD1 each 4 KiB callback still generated a 64 KiB member read.
The parallel read hint can fetch a shard before the same callback
checks the cache under the filesystem guard. The hit counter includes
that lookup. Counting every hit as a saved read would overstate the
benefit. No eligible Optane hits were recorded at QD1. At QD32 there
were 155 on RAID10 and 166 on RAID6. The shared fio seed, packing
of the preceding writes, access order and queue depth change the
opportunities for reuse. See the [fixed-address control](s6-seeded-read.zh-CN.md).

None of the 54 windows reported a degraded read, retry or dropped
read-ahead window. These are software measurements on memory-backed
devices. They give no HC620 seek times or Optane durability evidence.

## Reproduction

Follow the [guarded guest setup](s6-zoned.md#reproduce) and install
`stripe_windows.py` next to the other benchmark modules. Add
`--s6-stripe-reads` to each invocation of `linux-zoned.py` with
`--s6-sequence LAYOUT shorafs-t1 group ROUND`. Keep the `S6R` JSON
objects in round order for each layout, without their prefix.

```sh
for l in raid10 raid6; do
    f=benchmarks/results/s6-stripe-$l
    python3 benchmarks/hc620/s6zoned_report.py "$f.jsonl.gz" \
        --reads --layout "$l" --stack shorafs-t1 --mode group | cmp - "$f.csv"
done
(cd benchmarks/hc620 && python3 -m unittest test_stripe_windows)
```

## Separate HC620 candidate profile

The [candidate validator](../benchmarks/hc620/t1_windows.py) requires
a new archive with its own builds, options and counters. It cannot add
runs to the [original matrix](s6-hardware.md). A full candidate set
contains RAID10 and RAID6 with T1, three rounds each, a 32 GiB
preconditioning write, reclaim, six timed file jobs and a 256-page
sample. The separate read-only verifier checks all live bytes after
the three cache files have been removed and the members reversed.

The profile keeps the original four FUSE workers, volume and external
cache sizes. It requests [8,192 checksum pages](s6-overlay-limit.md)
at array creation. Mount options enable FIFO admission, parallel read
hints, deferred closes, an 8 MiB append window, recent-write admission
and cached tree edits. RAID10 also enables nearby mirror reads.
The [RAID6 stream-joining experiment](s6-raid6-read-order.md) is
excluded. Capture keeps that flag through redaction so the profile
check can reject a run that used it.
Record request and member statistics and use an absolute admin socket
path. The comparison includes multiple changes. Attribute a change in
the results only to the combined configuration.

Capture requires the private lab log containing the matching `S6T`
records. The public replay needs the reduced evidence, checks, windows
and cold verification table. `--rounds N` expects exactly the first N rounds.
`--layout LAYOUT` selects a single-layout archive.

```sh
python3 benchmarks/hc620/t1_windows.py local/candidate --capture local/run.log
python3 benchmarks/hc620/t1_windows.py local/candidate --devices
python3 benchmarks/hc620/t1_windows.py local/candidate --reads
```

## Comparing three complete rounds

The [comparison program](../benchmarks/hc620/t1_compare.py) requires
the final 60-group baseline and a separate candidate archive. Each
candidate layout needs three complete T1 sessions with matching build
identities, nine nested measurement windows per session, a validated
32 GiB cold read and the same 256-page sample before and after cache
removal. It replays the public inputs, verifies the derived callback,
member and stripe CSVs and compares the two sets of three runs. These
measurements stay separate from the baseline score.

```sh
base=docs/evidence/s6-hc620
python3 benchmarks/hc620/t1_compare.py "$base" local/candidate > local/compare.csv
python3 benchmarks/hc620/t1_compare.py "$base" local/candidate --intervals > local/intervals.csv
```

The summary compares the median rates, P99s and P99.9s, the worst
maximum and the extra syncs. Positive rate change means higher
throughput. Positive latency change means longer waits. The `original`
and `s15` columns refer to the [two dm-zoned controls](s6-method.md).
The interval view keeps a row for every timed fio job. Queue, lock,
enrollment, read hint and hold refer to the same slowest data callback.
Sync is separate. The member peak columns bound the largest command
time across the four members during that window. For an unchanged
cumulative peak, the measured work and command count bound the
interval peak without assigning it to a particular request. Member
bytes per callback include the ramp, concurrent maintenance and any
post-write sync in the window.
