# Small random reads in the shoraFS clean tier

A 6 GiB clean cache holds 786,431 verified 4 KiB pages. In a uniform
32 GiB sweep, a warmed tier can cover about 9.375% of requests. Replaying
a short list of the *same* addresses gives a different result. The 32,768
request replay hit 98.34%, while another shuffle hit only 0.35%. Keep
the policy opt-in and report both traces when evaluating a workload.
For small writes followed by reads of the same locations, see the
[separate publication policy](shorafs-recent-writes.md). It admits
verified staged pages to the clean tier after publication.

[Full per-pass counters](../benchmarks/results/shorafs-tier-random.csv)
come from the file and record cache implementations with an in-memory
adapter. They measure service counts and clean-tier traffic. HDD latency,
Optane wear, FUSE request splitting, RAID read amplification, the 512 MiB
dirty stage and fio throughput require a separate device run.

## Reproduce

Enable the benchmark targets and run the standalone executable.

```sh
xmake f -m release --benchmarks=y
xmake build shora_fs_tier_random
xmake run shora_fs_tier_random
xmake run shora_fs_tier_random 32768
```

No input devices or paths are accepted. With no argument the executable
writes the CSV header and all 18 rows. An optional page count from 1 to
8,388,608 selects one six-row comparison. The reference uses GCC 13.3
with libstdc++ on x86-64 Linux. Use the same standard library for exact
trace reproduction because implementations of `std::shuffle` may differ.
`trace_crc32c` covers the ordered little-endian 64-bit byte offsets. Check
that both policies have matching trace CRCs for each pass.

Each policy starts with a fresh synthetic device, a 16 MiB RAM cache
and an empty proof directory. The backing loader returns one verified
4 KiB page with the requested byte offset in its first eight bytes and
zeros in the rest. The adapter stores the nonzero prefixes of the header
and payload and checks all omitted bytes before compressing them. The
benchmark verifies every returned byte. CPU time for these checks and
compression would distort device performance estimates, so the CSV omits
timings.

For each count, both policies start a Mersenne Twister at seed 2026
and shuffle all 8,388,608 page numbers once. The cache stays attached
for three passes.

1. `cold` reads the first requested number of distinct pages.
2. `replay` issues exactly the same requests in the same order.
3. `reshuffled` shuffles the entire domain again using the continuing
   generator, then reads the new prefix. The short traces can now address
   pages never seen in the first two passes.

## Results

The default policy recorded zero external hits on all nine passes.
The following table shows the opt-in random policy. Fill traffic counts
the complete records written to the clean tier.

| Requests per pass | Cold fills | Cold writes (MiB) | Replay hits | Replay rate | Reshuffled hits | Reshuffled rate |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 32,768 | 32,225 | 251.76 | 32,225 | 98.34% | 115 | 0.35% |
| 262,144 | 226,094 | 1,766.36 | 226,094 | 86.25% | 6,970 | 2.66% |
| 8,388,608 | 786,431 | 6,143.99 | 786,431 | 9.375% | 786,430 | 9.375% |

All three exact replays issued zero new tier writes. Reshuffling wrote
30,840, 160,997 and 1 additional records, respectively. The short traces
show the cold-start cost of a changing workload. Filling a small number of
pages across a much larger file does little for unrelated future addresses.

For each row, `requests = ram_hits + tier_hits + backing_reads`. Divide
`tier_hits` by `requests` for the fraction served externally. The
`tier_misses` column counts failed record probes only. When no expected
CRC is available, the file cache bypasses the device entirely.
`tier_fills` counts complete record insertions. `write_calls` and
`write_bytes` count adapter calls and bytes excluding initialization.
Each random fill combines header and data into one aligned 8 KiB write.

## Admission and correctness

The default automatic policy requires a second touch while the page is
in RAM history. This history covers 4,096 addresses at 16 MiB. Distinct
random pages in these long permutations leave the history before replay.
The optional `--tier-random` policy lets an isolated verified one-page
miss occupy an empty slot or replace a different file or version. A
collision within one snapshot requires a recent second touch or an
explicit selection. This avoids repeatedly displacing the entire previous
pass. A direct-mapped position shared by the record and its volatile proof
also avoids a second set of independent collisions.

Demand reads spanning multiple pages bypass the external tier under this
policy. The last 16 single-page addresses suppress fills for adjacent pages
of the same file in either direction. A continuous scan can initially admit
its first page. Interleaved readers beyond that short history and strided
access can still be classified as random. Concentrated access to colliding
addresses can underutilize capacity. With no RAM history, automatic fills
cannot displace a different page in the same snapshot. Explicit prefetch
remains available with a sufficient RAM budget. The opt-in flag does not
turn on automatic admission in manual-only mode.

Only the authoritative verified reader can establish a learned checksum.
The attachment, inode, version, size, page and expected CRC must agree
before a hit. A missing tier, damaged record or torn overwrite falls back
to the verified source. A remount starts cold, even when the cache file
survives. Committing a content change retires the entire inode version.
That conservative choice reduces reuse under mixed writes but avoids
carrying a stale proof through truncation, regrowth or rollback.

## Investigation of an exploratory crash

An earlier standalone probe exited once with SIGSEGV in the default
policy after printing the first full-domain pass. The same binary reran
successfully. A build with a signal backtrace handler and subsequent
release runs also completed. The original cause remains unknown.

The lifetime review found no escaping loader reference. Each synchronous
reader is now scoped to a single pass, the experiment owns its image and
cache for all three passes, and each policy gets a separate instance. The
page-number vector is shuffled in place without resizing while a view is
live. The old probe accepted an unchecked request count and assumed fixed
I/O shapes. The tracked version checks argument bounds, device offsets,
record sizes, compressed suffixes, page contents and the accounting
identity above. The failing invocation used a valid count, so these checks
do not establish a cause for that exit.

The cache tests passed under GCC release, per-request durability and a
Clang AddressSanitizer/UndefinedBehaviorSanitizer build of the cache code
and tests. The exploratory default path also completed two full 32 GiB
passes under those sanitizers. The tracked benchmark was checked with
libstdc++ bounds assertions and a 32,768-page sanitizer comparison.
Leak detection was disabled for these runs.
