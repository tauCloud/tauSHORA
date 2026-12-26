# S6 RAID10 candidate probes

This is a guest-only comparison of opt-in changes on one executable build.
The [existing dispatch matrix](s6-dispatch.md), hardware plan and production
defaults stay unchanged. All four sparse file members, cache files and mounts
are created on disposable QEMU tmpfs. The measurements cover guest CPU,
FUSE, scheduling and storage software. They cannot predict HC620 or Optane
performance, physical durability, or timings on an unloaded host.

## Matched trials

The [driver](../benchmarks/hc620/s6candidate.py) uses native v9 RAID10,
64 KiB stripe units, a Format 3 file volume, four FUSE workers and
`--request-stats --pipeline-writes`. Its 24 logical zones of 8 MiB
each leave eight zones beyond the 128 MiB seed, including the filesystem
reserve. It creates one empty image per round
and populates it once outside the read trials. Each timed mount receives a
fresh sparse clone. The driver records the image fingerprint, exact flag
list, kernel, fio version and executable SHA-256 digests. One round has
16 mounts. Three rounds have 48 mounts and 102 nonempty operation rows.
Mode order rotates each round. When both stacks run together, the runner
also alternates which stack runs first. Every mount completes a sync,
clean unmount, removal of all three T1 files if present, native health and
filesystem checks, then a read-only remount and a full-file digest check.

| Suite | Workload | Variants per round |
|---|---|---|
| write | 32 MiB sequential write, 1 MiB QD16 | default, deferred band close, deferred plus a 4 MiB append window |
| cold | 1,024 random 4 KiB reads across 128 MiB at QD32 | default, fair, parallel, fair plus parallel |
| recent | T1 only, fixed sparse 4 KiB overwrites followed by two read passes | default, admission of recent writes |

Both fio jobs use direct libaio, one job and seed 47011. The sequential
payload consists of `0x5a` bytes. fio issues the final fsync. The 4 MiB
append control must show eight batches covering the whole payload.
Unwindowed 1 MiB appends take the direct path. Deferred close being enabled
does not establish how many closes were avoided.

**Cold** means the file has not been read in this mount. The deterministic
seed contains each page number plus one, repeated as a little-endian
64-bit value. The file spans twice the default 64 MiB RAID cache. RAM
file caching is limited to 256 KiB and T1 has 256 direct-mapped 4 KiB
payload slots. The same finite random prefix is issued without ramp or
time limit. Fixed work prevents faster variants from advancing farther
in the offset stream. Later requests can still hit a previously loaded
stripe. The file members themselves are memory-backed. The final
fdatasync runs outside fio.

**Recent writes** use the same seed file but a separate clone. One-page
file RAM capacity, 128 distinct pages spread across the file and distinct
slot indices isolate recent-write admission. Each new page repeats the
negative of its original value. The runner flushes all writes before
reading the same permutation twice. It verifies every byte immediately
and samples tier counters before writes, after fdatasync and after each
pass. The expected first pass is 0/128 eligible hits in the default mode
and 128/128 with `--tier-recent-writes`. The second pass is 128/128 in
both modes. A final fdatasync follows. These synchronous Python probes
measure individual pread calls at depth one. Rates use the sum of their
call durations, excluding comparison and snapshot time. P99 is nearest
rank. This deliberately collision-free pattern does not estimate a
real workload's hit rate.

## Run and verify

Use the designated disposable root guest with FUSE, fio, a private
`/tmp` tmpfs and matching `shora` and `shorafs` binaries. Copy
`s6candidate.py`, `s6dispatch.py`, `s6guest.py`, `s6archive.py` and
`s6matrix.py` together. Keep sufficient RAM and tmpfs space for two
simultaneous RAID10 images and the daemons. The program takes only a
binary directory and optional stack, round and suite selectors.

```sh
set -e
python3 -B s6candidate.py "$bin" > candidate.log
sed -n 's/^S6C //p' candidate.log > candidate.jsonl
```

Export only records from successful invocations. In `benchmarks/hc620`,
run the [offline validator](../benchmarks/hc620/s6candidate_report.py).

```sh
python3 -B s6candidate_report.py candidate.jsonl > candidate.csv
python3 -B s6candidate_report.py candidate.jsonl --summary > candidate-summary.csv
python3 -B -m unittest test_s6candidate
```

For a diagnostic subset, pass matching `--stack shorafs-t1`, `--rep 1`
or `--suite cold` options to both programs. Keep mode order intact within
each stack, suite and round. Run both stacks together for a comparison.
Their initial image fingerprints must match in each round. Summary output
requires all three rounds.
The validator rejects missed callbacks, interrupted or failed requests,
unexpected cache activity, image mismatches, incomplete timings, mixed
builds and changed parameters. It emits nothing until the complete
selection passes. The report's fio P99 values are total request latencies.

## Timing interpretation

Callback timing fields are nanoseconds. The worst callback has
`worst_wait_ns + worst_hold_ns + worst_hint_ns == total_max_ns`.
Wait includes queue, lock and enrollment time. For an unlocked read hint,
both guard acquisitions contribute to wait and hold. The hint covers
the intervening unlocked work. Only parallel reads can emit hint fields.
Summary output sums callback counts, takes medians of per-run metrics and
preserves all paired fields from the single slowest callback per group,
including its round. Separate wait, hold and hint maxima may come from
different requests. fio and FUSE clocks bracket different work.
