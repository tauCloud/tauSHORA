# Writable namespace costs on native v9

The [baseline](../benchmarks/results/shorafs-scale-base.csv) uses
`e9269fc`. With one million empty files directly under root, both
formats retained 230 MiB for nine-byte names and about 490 MiB for
255-byte names. The slopes are about 241 and 514 bytes per file on
this build. The larger numbers in the [earlier study](shorafs-namespace.md)
precede packed name pages and several inode reductions. At ten million
files short names retained 2.24 GiB. The long-name slope projects to
4.79 GiB at that count.

## Short names, 64 cached index pages, no history points

Mount columns cover the filesystem constructor only. Times are wall
times except CPU, which measures the mounting thread. Readdir includes
opening, scanning and closing **all** directories in ms. Other operations
are means in µs per call. Dirs excludes root.

| Format | Files | Dirs | Mount ms | CPU ms | Heap MiB | Read MiB | Lookup | Stat | Readdir ms | Create | Rename | Unlink |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 3 | 100,000 | 0 | 119 | 116 | 23.2 | 24.6 | 1.09 | 1.94 | 7.11 | 7.52 | 7.05 | 6.63 |
| 3 | 100,000 | 100 | 117 | 111 | 23.3 | 24.6 | 0.66 | 0.98 | 4.36 | 7.22 | 6.66 | 6.90 |
| 3 | 1,000,000 | 0 | 1531 | 1241 | 230.1 | 247.8 | 2.36 | 2.18 | 50.20 | 2.15 | 2.34 | 2.25 |
| 3 | 1,000,000 | 1,000 | 1152 | 1122 | 230.3 | 248.0 | 2.96 | 2.62 | 44.20 | 12.60 | 16.20 | 11.95 |
| 3 | 2,000,000 | 0 | 2642 | 2642 | 460.0 | 495.8 | 3.44 | 3.42 | 116.01 | 2.25 | 3.31 | 2.27 |
| 3 | 2,000,000 | 2,000 | 2732 | 2491 | 460.4 | 496.3 | 5.08 | 3.07 | 83.21 | 13.32 | 15.41 | 13.19 |
| 3 | 10,000,000 | 0 | 15313 | 14018 | 2298.6 | 2479.9 | 6.07 | 4.19 | 552.68 | 4.55 | 5.58 | 4.39 |
| 3 | 10,000,000 | 10,000 | 19892 | 18924 | 2301.0 | 2482.4 | 15.06 | 9.80 | 1136.54 | 49.00 | 32.77 | 31.43 |
| 4 | 100,000 | 0 | 166 | 165 | 23.2 | 24.6 | 0.53 | 0.65 | 5.16 | 2.44 | 2.54 | 2.51 |
| 4 | 100,000 | 100 | 154 | 151 | 23.3 | 24.6 | 0.85 | 0.84 | 3.01 | 3.97 | 4.75 | 7.93 |
| 4 | 1,000,000 | 0 | 4159 | 1961 | 230.1 | 247.8 | 7.41 | 5.78 | 114.36 | 6.63 | 2.88 | 2.52 |
| 4 | 1,000,000 | 1,000 | 1963 | 1895 | 230.3 | 248.0 | 3.57 | 2.82 | 40.74 | 9.95 | 11.96 | 7.94 |
| 4 | 2,000,000 | 0 | 5474 | 4642 | 460.0 | 495.8 | 4.36 | 3.79 | 121.18 | 4.72 | 3.98 | 2.58 |
| 4 | 2,000,000 | 2,000 | 4883 | 4578 | 460.4 | 496.3 | 4.79 | 3.27 | 99.44 | 13.75 | 15.39 | 13.83 |
| 4 | 10,000,000 | 0 | 22375 | 22329 | 2298.6 | 2479.9 | 5.37 | 3.83 | 516.86 | 3.42 | 3.25 | 3.42 |
| 4 | 10,000,000 | 10,000 | 16972 | 16925 | 2301.0 | 2482.4 | 4.14 | 2.76 | 355.79 | 25.17 | 18.86 | 15.14 |

* Both native assembly and filesystem mount read roughly in proportion
  to the file count. At one million flat short names they read 264,368,128
  and 259,825,664 member bytes respectively. Assembly rebuilds the radix
  allocation bitmap. Mount follows every inode link, checks its slots
  and builds two live indexes. At ten million they read 2,613,850,112
  and 2,600,402,944 bytes. Long names need seven slots instead of two.
* Heap and a complete listing grow with the namespace. Opening one
  directory walks its children. A spread directory has just 1,000.
  Lookup and stat search ordered resident indexes. Larger trees and cold
  CPU caches can cost more per probe. None of the three empty-file edits
  scans every file. Spread edits also read and update non-root parents.
  Runs span a host reboot and varying load. The ten-million-file runs
  used lower CPU scheduling priority. These samples establish no latency bound.
* Format 4 built temporary maps of live inode types, names and children
  even without points. At one million short names the sampled heap reached
  397 MiB. With just two decoded pages, the four-page radix path evicted
  itself on every slot. Both problems arise before serving requests.

## First stage

The [second capture](../benchmarks/results/shorafs-scale-mount.csv)
repeats the fixtures through two million files and the ten-million-file
Format 4 root. Here are the results for one million nine-byte names in
root. CPU times use unsampled runs.

| Measure | Format | Before | After |
|---|---|---:|---:|
| Sampled peak, 64 pages | 4 | 396.8 MiB | 230.1 MiB |
| Sampled peak, 64 pages, one point | 4 | 394.5 MiB | 230.1 MiB |
| Retained heap, 64 pages | 3 and 4 | 230.1 MiB | 230.1 MiB |
| Member bytes, 64 pages | 3 and 4 | 259,825,664 | 259,825,664 |
| Member bytes, two pages | 3 and 4 | 32,768,000,000 | 1,024,000,000 |
| Mount CPU, 64 pages | 3 | 1,241 ms | 1,220 ms |
| Mount CPU, 64 pages | 4 | 1,961 ms | 1,210 ms |

At ten million flat short names, Format 4 mount took 22.37 s before
and 10.40 s after (22.33 and 10.45 s of CPU). Member bytes and retained
heap were effectively unchanged. Each time is a single observation.

* Format 4 validates the live indexes first. Walking cuts backwards
  needs temporary entries only for historical changes. An unchanged
  file uses the live indexes. As the watermark drops, check children
  of newly excluded parents. A large history can still cost many entries.
* The inode walk keeps one weak reference to the last checked radix
  leaf. Here 32 consecutive slots share one descent. Eviction or a
  change of leaf forces another descent. Fragmentation can erase this
  gain. The descending chain also gives an insertion hint for the inode map.

Both changes preserve the full walk, slot checks and publication rules.
Steady heap and startup still grow linearly. Evicting live inodes would
invalidate borrowed pointers in the name index and directory handles.
[RFC 0050](rfcs/0050-shorafs-namespace.md) replaces both and addresses
the separate native assembly walk.

## Reproduce

Run the [benchmark](../benchmarks/shorafs-scale.cpp) on Linux with glibc.
For the baseline use the same benchmark and build target with the
original library and headers. The captures use GCC 13.3 release and
one allocator arena. Each row uses
a fresh two-member simulated mirror, 4 KiB blocks, 64 KiB stripe units,
eight logical zones and a filesystem arena of 1,024 pages plus one per
24 budgeted slots including edit space. The builder syncs and checkpoints.
Restart drops volatile media adapters. Assembly uses inline I/O and no
stripe cache. Reads sum both members including metadata. There is no
kernel, FUSE or drive timing in this measurement.

```sh
export XMAKE_CONFIGDIR=$PWD/.xc PKG_CONFIG_PATH=$PWD/local/s3 MALLOC_ARENA_MAX=1
xmake f -P . -o bld -m release --tests=y --benchmarks=y --shorafs=y
xmake -P . -j 6 shora_fs_scale
bench=bld/linux/x86_64/release/shora_fs_scale
"$bench"
for f in 3 4; do
    for n in 100000 1000000 2000000 10000000; do
        for group in 0 1000; do
            "$bench" "$f" "$n" "$group" 9 0
        done
    done
done
SHORA_SAMPLE_HEAP=1 "$bench" 4 1000000 0 9 1 64
SHORA_SAMPLE_HEAP=1 "$bench" 3 1000000 0 9 0 2
```

Arguments are format, files, files per directory (zero for root),
name bytes, points taken after population and optional index pages.
The ten-million-file fixture used up to 8.9 GiB RSS including simulated
media. Repeat with 255 bytes through one million files. The CSV includes
individual sample runs. Retained heap subtracts glibc mallinfo2 allocated
and mapped bytes before mount from those just after. A nonzero sampled
column includes the endpoint and polls every 10 ms. It can miss peaks
and the allocator lock can greatly slow those runs. Exclude them from
timing comparisons.

Use 16,384 seeded positive lookups then stat the same IDs. Check names,
parents and IDs on the probes and order, type and count during enumeration.
Create 1,024 fresh names, rename them to unused names under the next
sampled parent and unlink them. Verify the moves before unlink and the
final count after sync. Timed edits exclude that sync. The fixture has
no payload, displaced data or keeps.

## Checks

With the same build configuration, run the [mounted test](../tests/integration/shorafs-scale.py)
on a host with FUSE and user namespaces. It uses disposable files,
two index pages, directory snapshots, replacement, orphan reads,
remount and a Format 4 point.

```sh
for target in shora_tests shora shorafs; do xmake -P . -j 6 "$target"; done
bin=bld/linux/x86_64/release
"$bin/shora_tests" 'shoraFS directory cursors'
"$bin/shora_tests" 'shoraFS history records'
unshare --map-root-user --mount --propagation private python3 tests/integration/shorafs-scale.py "$bin"
```
