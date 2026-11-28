# Reclaiming conventional-volume workload

`block-steady` measures a finite, verified workload on fresh regular-file zoned
emulators. It does not measure physical HM-SMR devices, kernel ublk throughput,
cold-media recovery, or a production latency guarantee.

Build with the repository's pinned xmake and a supported compiler:

```sh
xmake f -m release --benchmarks=y --sanitizers=n
xmake -j2 taushora_block_steady
python3 benchmarks/block-steady.py build/linux/x86_64/release/taushora_block_steady > steady.jsonl
```

The Python runner creates a private temporary directory per profile. It removes
successful fixtures and retains a failed fixture for investigation. All members
are newly created regular files; no existing member or block device is opened.
`--directory PATH` selects the parent filesystem. Each profile runs in its own
process. Defaults cover mirror, RAID5 and RAID6, with no optional record cache
and with a 64-slot disposable cache. Use `--layout` and `--cache-slots` to select
profiles, and `--warmup` / `--operations` to set finite run lengths.

Every member has six 1 MiB physical zones plus 64 MiB of conventional metadata
reservation. Native placement uses five virtual zones, 4 KiB stripe units and
paged checksums. The conventional volume uses checkpointed format v3 and has
320 logical 4 KiB blocks for mirror or 640 for RAID5/RAID6. All logical blocks
are initialized and remain populated. This is 100% **logical-volume occupancy**;
the native spare, block GC headroom, record framing and parity remain reserved.
It is not 100% utilization of physical file capacity.

After initial population, a fixed-seed uniform-address workload performs 75%
4 KiB overwrites and 25% reads. Warmup lasts at least 1,500 operations and four
reclaimed segments. A configured cache must also receive at least four times
its slot count in writes. Measurement then runs 3,000 operations by default and
must include further reclamation. Every deferred write drives GC with a
256-record scan / one-record copy quantum. Write latency includes every such
quantum and retry needed to acknowledge that write.

JSONL records contain the binary/source hashes and host environment, measured
operation counts and wall time, write/read p50 and p99 latency, maximum write
latency, GC deferrals/copies/reclaims, bounded index-cache page counts, process
RSS and 500-operation time/reclaim windows. Latency sample buffers are allocated
and initialized before the initial measured RSS sample. RSS includes the test
process and its oracle; it is sampled every 256 operations and at the end, so
short-lived intermediate peaks may be missed. The separate process peak includes
setup and post-measurement validation. Neither RSS number establishes memory per
TiB or a bound at every supported geometry. GC copy counts exclude parity,
metadata, pointer journals and cache writes; they are not physical write
amplification.

Reads compare against a versioned independent oracle. Payload generation and
that comparison execute inside measured operations; these are verified pipeline
measurements, not isolated device service times. The final flush is included in
total wall time but not in per-request latency samples or the time windows.
After measurement, the cache is detached, all logical blocks are verified from
members, and a full scrub runs. All adapters are then closed and the members
reopened without the optional cache. Every block must match again and clean v3
recovery must decode zero historical records before a result is emitted.

The host page cache remains warm and filesystem `fsync` behavior is part of the
result. Report the filesystem, kernel, compiler, concurrent host activity and
run length with any numbers. Four warmup reclaims demonstrate repeated reuse;
they do not establish statistical stationarity. Inspect the windows and repeat
runs before attributing differences to caching or changing performance targets.
