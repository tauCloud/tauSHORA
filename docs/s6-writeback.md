# S6 · Packed writeback across a zone boundary

The [reproducer](../benchmarks/shorafs-writeback.cpp) uses four sparse
RAID10 members, native v9, Format 3 and in-memory scratch devices. It
checks that a staged rewrite can use a short hot-zone tail, or get a
clean space refusal and retry after online metadata growth. It also
measures the cost of that work. The simulation runs on a shared host,
without FUSE or physical device latency.

## Reproduce

Build with `--benchmarks=y` and run from the repository root. Every run
uses its own simulated member set. The program accepts no device paths.
Check the exit status and the final PASS on stderr before using the CSV.
A partial file may contain timings from an unsuccessful run.

```sh
mkdir -p local/writeback
export XMAKE_CONFIGDIR="$PWD/local/writeback/config"
xmake f -P "$PWD" -o "$PWD/local/writeback/out" -m release --tests=n --benchmarks=y --ccache=n
xmake -P "$PWD" -j2 shora_fs_writeback
bench=local/writeback/out/linux/x86_64/release/shora_fs_writeback
"$bench" --smoke > local/writeback/smoke.csv
"$bench" --smoke --small-index > local/writeback/smoke-growth.csv
"$bench" > local/writeback/full.csv
"$bench" --small-index > local/writeback/growth.csv
```

Both geometries have 160 physical zones per member, four spare bands,
156 logical zones and 64 KiB stripe units. The 32 GiB file fills 64
logical zones of 512 MiB each. The smoke case uses a 512 MiB file and
8 MiB logical zones. Both start with sequential 1 MiB writes of zeros.
The simulator elides zero pages while maintaining checksums, offsets
and write pointers.

Keep 65,536 decoded file-index pages and 8,192 checksum pages at most.
Enable the 64 MiB [split cache](s6-split-cache.md), append batching and
separate 512 MiB file and RAID stages. The clean file cache is disabled.
The two fixed passes modify 256 and 257 scattered 4 KiB pages. The next
32 batches each modify 4,096 pages (49 in the smoke case) with replacement
using an MT19937 stream seeded with 47011. Every 16 requests, offer one
writeback step if at least 8 MiB remain dirty. Every phase ends in sync.

Stamp each overwrite with a distinct serial. On a space refusal, grow
only when the array remains usable and the file stage has no dirty
bytes. Retry the same offset and payload exactly once. The small-index
case must do this once. The large arena must avoid it, preserve at least
90% of calls as packed ranges and first fill the hot zone in batch 32.
Immediately after the last sync, take a copy without either scratch device,
drop all volatile member writes and reassemble read-only before teardown.
Compare every byte with the latest serial at each file offset,
including the untouched zeros. This is a full simulated file comparison.

## Interpreting the rows

- `host_ms` includes preparing all calls, any explicit writeback steps,
  growth, retry and the ending sync. `sync_ms` measures just that final
  sync. Both refer to batches. Individual call P99 is outside this test.
- `drain_ns` and `barrier_ns` are cumulative sync-phase deltas. A batch
  that grows can contain multiple syncs. The checkpoint and journal
  counters can overlap the measured calls.
- `hdd_*` counts data-region traffic across members. `meta_*` counts
  conventional-region traffic, including mirrored metadata. `checks`
  counts full checkpoints and `jtxn` counts journal transactions.
- `dirty` and `peak` refer to RAID staging bytes. File `staged` and
  `drained` are per-phase byte deltas. A newer dirty copy can supersede
  an older page. At sync, total staged bytes must equal drained plus
  superseded bytes.
- Index occupancy, arena size, first hot-zone pages remaining and
  retries are end-of-phase readings. A writeback batch can spend time
  on both sides of a zone boundary.

## Recorded run

The [four traces](../benchmarks/results/s6-writeback.csv) ran with
the engine at `6de957a` and Clang 18 release settings. Each 32 GiB
test verified the full file after 131,585 stamped overwrites. Each
smoke test did so after 2,081 overwrites. The simulated cut drops all
unflushed volatile member writes. This does not test physical power loss.

| File | Arena pages, start → end | Growth batch | Peak batch ms | Peak final sync ms | CMR writes MiB | Full checkpoints |
|---|---:|---:|---:|---:|---:|---:|
| 512 MiB | 2,048 → 2,048 | none | 3.65 | 3.60 | 6.70 | 0 |
| 512 MiB | 160 → 2,048 | 16 | 37.78 | 34.16 | 40.09 | 38 |
| 32 GiB | 131,072 → 131,072 | none | 870.10 | 473.88 | 3,657.28 | 56 |
| 32 GiB | 9,984 → 16,384 | 19 | 810.08 | 422.20 | 3,852.97 | 68 |

The table counts just the 32 random batches of each run. The 32 GiB
large-arena run had 3,605 pages left in its first hot zone after batch
31. The last batch filled that zone and packed 4,093 ranges in 65 runs.
It took 870.10 ms including 468.54 ms for the ending sync. The older
[all-zero trace](rfcs/0039-shorafs-admission.md#32-gib-software-probe)
also took 65 runs and 4,093 ranges. Shared-host timing varied. A single
run below a second cannot rule out longer delays, particularly with
synchronous GC or device contention. This trace fills 64 of 156 usable
zones initially. See the separate [95% trace](s6-pressure.md) for GC.
