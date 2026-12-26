# S6 · Native checksum dirty pages during 32 GiB sequential writes

Raising the native checksum budget from 4,096 to 8,192 pages removed a
foreground checkpoint in each of two 32 GiB writes on simulated
four-member RAID10 and RAID6. It also increased final journal work and
the amount of unsynced data lost in the simulated interruption. This
experiment measures command counts and recovered file prefixes. The
[HC620 campaign](s6-hardware.md) needs separate latency measurements.

[Probe](../benchmarks/shorafs-v9-overlay.cpp) ·
[Command counts](../benchmarks/results/s6-v9-overlay.csv) ·
[Recovery cuts](../benchmarks/results/s6-v9-overlay-cuts.csv)

## Which limit changes

The probe sets `array_options::dirty_page_limit` at **array creation**.
The [native layout](../src/array/stripe_format.cpp) reserves the
additional CoW space and records the limit in the checkpoint. Each
assembly test passes the opposite setting and checks that the persisted
value prevails. Neither changing the decoded clean-page cache nor
growing the file metadata arena changes that value.

The two [v9 overlays](../src/array/stripe_index.cpp) here belong to the
native checksum tree and the Format 3 file tree. Both variants keep the
file tree's dirty limit at 4,096 pages and its arena at 393,216 pages.
The decoded cache allows up to 65,536 pages per tree. Increasing the
checksum allowance reserves exactly 16 MiB more conventional space on
each member, from 16,751,230,976 to 16,768,008,192 bytes total per member.

Four-member RAID10 and RAID6 each seal 128 KiB of input per stripe.
With one checksum key per stripe and 64 keys per leaf, 32 GiB needs
4,096 leaves plus the path nodes above them. At the lower budget a
ticket can finish writing the data and find that
[installing the checksums](../src/array/stripe_io.cpp) would exceed the
available dirty nodes. It checkpoints the installed prefix and retries
the ticket. The limit is per tree and includes internal nodes. The
absolute boundary depends on which nodes were already dirty and which
values change. The higher budget can still fill on a longer workload.

## Commands and persistence

For both layouts the warm pass and the rewrite each issued 4,096
ordered groups of 8 MiB. Each group queued one 4 MiB write per member.
The 16,384 queued requests per pass wrote 64 GiB across the members.
No pass waited on the admission budget. The setting changes metadata
work and when the caller waits for it.

| Per pass, both layouts | 4,096 pages | 8,192 pages |
|---|---:|---:|
| Foreground checkpoints | 1 | 0 |
| Warm call triggering a checkpoint, MiB written through this call | 32,248 | none |
| Rewrite call triggering a checkpoint, MiB written through this call | 31,712 | none |
| Flush commands including the final sync | 12 | 4 |
| Journal groups at the final sync | 1 | 9 |
| Metadata FUA calls at sync, RAID10 / RAID6 | 2 / 3 | 4 / 4 |

With 8,192 pages the sync wrote 16,498,688 bytes on RAID10 and
24,748,032 on RAID6. Journal groups and physical FUA calls count
different units. The transaction still requires a data barrier and
all required journal replicas. At 4,096 pages much of the data had
already passed a checkpoint by the time the caller requested sync.

The following totals include both writes, both syncs, truncation,
cleanup and an explicit final checkpoint to include deferred work.
They exclude all recovery forks.

| Layout | Pages | Checkpoints | Flushes | FUA | CMR write bytes | Read bytes |
|---|---:|---:|---:|---:|---:|---:|
| RAID10 | 4,096 | 3 | 32 | 38 | 188,809,216 | 187,809,792 |
| RAID10 | 8,192 | 1 | 16 | 42 | 127,033,344 | 93,880,320 |
| RAID6 | 4,096 | 3 | 32 | 57 | 189,284,352 | 187,809,792 |
| RAID6 | 8,192 | 1 | 16 | 59 | 143,601,664 | 93,880,320 |

## Cold recovery

Each cut copies durable media and device write pointers and drops
all volatile member buffers. Every copy is independently assembled
writable, including normal journal replay and recovery checkpoint work,
then mounted. The assembly byte columns cover just that assembly,
before mounting the recovered filesystem. The live experiment continues
with its original devices. No physical power interruption is involved.

| Recovered file length in MiB, both layouts | 4,096 pages | 8,192 pages |
|---|---:|---:|
| First barrier hook before publication in either pass | 0 | 0 |
| Warm pass before sync | 32,240 | 0 |
| Rewrite before sync | 31,704 | 0 |
| After either successful sync | 32,768 | 32,768 |
| After truncation, sync and reclamation | 0 | 0 |
| After final explicit checkpoint | 32,768 | 32,768 |

Cold recovery after sync can cost more at the higher setting. For
example, on RAID10 just after the rewrite sync, writable assembly
read and wrote 35,721,216 and 3,424,256 CMR bytes at 4,096 pages.
At 8,192 pages these rose to 133,918,720 and 93,896,704 bytes.
After the final checkpoint both wrote just 32,768 bytes on assembly.
A clean shutdown and a simulated cut immediately after sync exercise
different amounts of journal replay.

The first hook is `barrier.flushed`. On the smaller budget it fires
during foreground checkpointing. On the larger one the first barrier
is at the end-of-file sync. For a shared flush domain, the checkpoint
can use its own metadata flush after the hook. Neither hook implies
that publication has completed. An earlier checkpoint only happens to
preserve more of this unsynced stream. Applications requiring a
recoverable prefix must explicitly sync it.

## Method and reproduction

Each sparse member has 51,632 sequential zones of 256 MiB, 4 KiB sectors
and a 128-zone open limit. The native v9 volume has 130 logical zones and
64 KiB stripe units. Format 3 uses an 8 MiB append window, deferred
CLOSE and paced resets. File and stripe staging and the external tier
are off. The caller appends
1 MiB at a time with the 64 MiB split cache enabled. An initial sync
makes an empty file durable. Between passes, truncate it, sync and
collect until live and written bytes both reach zero, then wait for
the background physical reset queue.

A different marker byte per pass and per 8 GiB region starts each
8 MiB group. The last MiB carries an extra marker. This changes a
key in each checksum leaf on rewrite even when most bytes are zero.
The test-only adapter separates the first nonzero sector of a run
so the sparse fixture can share large all-zero buffers. Queued data
requests are counted before that split. CMR commands and traffic use
the timed member counters. Reports include simulated observations around
zone management calls. Counts do not measure Linux block-layer splits.

For each nonempty recovered file the driver compares 4 KiB at every
8 MiB marker and at 256 evenly spaced MiB positions including the
first and last MiB. These samples and recovered lengths cannot detect
arbitrary corruption elsewhere. The probe does not exercise torn
sectors, missing members, FUSE scheduling or concurrent applications.
The caller issues one filesystem request at a time without a separate
commit timer or filesystem maintenance worker.
No simulator wall time is used to estimate hardware throughput.

From the repository root, build the benchmark in release mode with
`--benchmarks=y`. Set `bin` to the binary directory. The reference
build used Clang 18 with C++20. This replay keeps temporary files on
the project disk.

```sh
set -eu
xmake -b shora_fs_v9_overlay
mkdir -p local
work=$(mktemp -d local/overlay-XXXXXX)
"$bin/shora_fs_v9_overlay" raid10 4096 --smoke >"$work/smoke.csv" 2>"$work/smoke.cuts"
for layout in raid10 raid6; do
    for pages in 4096 8192; do
        name="$work/$layout-$pages"
        "$bin/shora_fs_v9_overlay" "$layout" "$pages" >"$name.csv" 2>"$name.cuts"
    done
done
awk 'NR==1 || FNR>1' "$work"/raid*.csv >"$work/counts"
awk 'NR==1 || FNR>1' "$work"/raid*.cuts >"$work/recovery"
cmp "$work/counts" benchmarks/results/s6-v9-overlay.csv
cmp "$work/recovery" benchmarks/results/s6-v9-overlay-cuts.csv
```
