# Reusing overlay leaves during GC

The 342235e baseline authenticates a leaf on first use during a
[full walk](../../shorafs-extent-scan.md). On later probes it can
reuse a weak reference to a clean page, but it searches the overlay
map again for each dirty leaf. Under random writes a single leaf
can supply 32 extent records. Many of those searches repeat.

## Lifetime and failure handling

The index now allocates one reference-counted token lazily when
recording an overlay shortcut. All overlay leaves in that index can
share its control block. Each directory entry holds the same sized
weak handle as for a clean page, with an alias to the leaf. The
index mutex covers both promotion and every access to that alias.
Only the index retains a strong reference between probes. Token
allocation failure disables shortcuts for the rest of this walk.

A deferred edit invalidates the token before assigning nodes.
Checkpoint acknowledgement invalidates it before erasing nodes,
including entries that have become clean. Even leaves that stay
dirty take a fresh route from the root. Capturing a checkpoint
can update child references in internal nodes, but the shortcut
only applies to leaves. Neither an overlay access nor its shortcut
counts as a clean-page cache hit.

The regression forces a checkpoint between probes of the same
overlay leaf, reduces the cache to one page and evicts the newly
clean copy. The next probe must read through the current root.
The same fixture checks a failed independent audit, retry and
degraded cold recovery. No guard release, skipped audit, FUA
change or on-disk format change is involved.

## Same-state comparison

During a 16-batch uniform [maintenance trace](../../shorafs-maintenance.md)
on the small geometry, an experimental build ran each full GC tree
walk twice under the same guard. Within each phase, successive pairs
alternated which implementation ran first on each thread. Each
variant got a fresh shortcut directory and wrote all visited extents
to a separate vector. The driver required equal vectors before using
the result. It made a fresh independent pair for the pre-reset audit.
No replay results were reused between phases.

The paired CSVs record one row per comparison. Column `phase` uses
`p` for planning and `a` for audit. Times measure traversal including
recording the vector, excluding comparison, the original visitor,
sorting and physical operations. CPU time uses
`CLOCK_THREAD_CPUTIME_ID`. Wall time includes scheduling. Both runs
used four adaptive writers pinned to one logical CPU on a shared host.
Both recovered all 2,550,136,832 bytes after 65,536 updates and loss
of volatile data and both staging devices.

| Build and edit cache | Phase | Pairs | Nodes per variant | Baseline CPU ms | Candidate CPU ms | Saving |
|---|---|---:|---:|---:|---:|---:|
| [GCC 13, off](gcc.csv) | Planning | 71 | 5,021,534 | 953.81 | 889.55 | 6.7% |
| GCC 13, off | Audit | 64 | 4,592,769 | 906.72 | 879.87 | 3.0% |
| [Clang 18, on](clang.csv) | Planning | 71 | 5,061,112 | 988.46 | 904.56 | 8.5% |
| Clang 18, on | Audit | 64 | 4,593,659 | 978.35 | 860.24 | 12.1% |

The GCC run used `-O2`. The second run used Clang 18 with
`-O3 -DNDEBUG` for the instrumented index, tree and GC translation
units and the same GCC library for other code. The two configurations
differ in both compiler and edit-cache setting. Compare within rows.
The saving is one minus the ratio of the summed CPU times.

## Ordinary runs

One separate GCC 13 run per implementation used the unchanged
maintenance driver, edit cache off, with the same workload. The
[validated summary](summary.csv) includes all actor counters and
timings. Full planning time over 16 batches was 1,647.2 ms before
and 1,455.2 ms after. Final audits took 1,143.3 and 999.6 ms in total.
The baseline reset 65 zones and the candidate reset 64, so the
aggregate difference also reflects different scheduling. Both
complete cold comparisons passed. This small simulation does not
establish hardware latency, a bound on guard wait or behavior on
a 19 GiB file.

Use the baseline and candidate executables separately with
`--smoke --writers 4 --adaptive --batches 16`. Redirect stdout
and stderr to a CSV and matching log. To verify the ordinary
runs and total the paired measurements, run from the repository
root.

```sh
dir=docs/evidence/s6-overlay-scan
python3 benchmarks/shorafs_maintenance.py --csv --batches 16 "$dir"/*-smoke.csv | cmp - "$dir"/summary.csv
for compiler in gcc clang; do
    awk -F, 'NR > 1 {k=$1; n[k]++; nodes[k]+=$3; old[k]+=$4; fresh[k]+=$5}
      END {for (k in n) print k,n[k],nodes[k],old[k],fresh[k],100*(1-fresh[k]/old[k])}' "$dir/$compiler.csv"
done
```
