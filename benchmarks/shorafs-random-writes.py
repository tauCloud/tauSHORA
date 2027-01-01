#!/usr/bin/env python3
"""Budget full RAID10 turns from shora_fs_log_stalls trace (one member, decimal MB)."""
import argparse
import csv
from pathlib import Path
from statistics import mean

PAGE = 4096
# log_member(false) in log-timing.hpp, in ms.
STREAM = 250 * (1 << 20) / 1000
SEEK = 10
COMMAND = .1
PHASES = ("lookup", "append", "write", "compare", "certify", "verify")
INDEX = ("inode", "extent", "proof", "inner", "moved", "sum")


def budget(rows, pages, mib_s):
    def avg(key):
        return mean(int(row[key]) for row in rows)

    def serial(key, skip):
        # The virtual clock overlaps ascending member calls. Before the
        # fix the caller waited for each seek and read in these two phases.
        return 3 * mean(SEEK + COMMAND + n * PAGE / STREAM if n > 0 else 0
                        for n in (int(row[key]) - skip for row in rows))

    for row in rows:
        if sum(int(row[k + "_ns"]) for k in PHASES) != int(row["model_ns"]):
            raise ValueError("incomplete phase accounting")
        if sum(int(row[k]) for k in (*INDEX, "map", "tail", "root")) * PAGE != int(row["meta_bytes"]):
            raise ValueError("incomplete metadata accounting")
    written = avg("meta_bytes") + avg("data_bytes")
    read = avg("read_bytes")
    writes = avg("data_writes") + avg("meta_writes")
    reads = avg("reads")
    raw = avg("model_ns") / 1e6
    transfer = (written + read) / STREAM
    # The supplied run averaged 33 MB/s each way, 63 writes and 66
    # reads/s. Estimate splitting separately from service rate.
    split_w = written * 63 / 33e6
    split_r = read * 66 / 33e6
    extra = COMMAND * (max(0, split_w - writes) + max(0, split_r - reads))
    adjusted = raw + transfer * (250 / mib_s - 1) + extra
    prep = serial("root", 2)  # exclude invalidation and certificate
    tail = serial("tail", 0)
    print(f"{len(rows)} turns of {pages} pages, index/page {sum(map(avg, INDEX)) / pages:.4f}")
    print(" ".join(f"{k}={avg(k):.2f}" for k in (*INDEX, "map", "tail", "root", "seeks", "flushes")))
    print(f"write/read MB {written/1e6:.3f}/{read/1e6:.3f}, calls {writes:.1f}/{reads:.1f}, "
          f"estimated completions {split_w:.1f}/{split_r:.1f}")
    print("ms", " ".join(f"{p}={avg(p + '_ns') / 1e6:.3f}" for p in PHASES))
    if "verification_probes" in rows[0]:
        print(f"verification probes {avg('verification_probes'):.0f}")
    longest = max(int(row["model_ns"]) for row in rows)
    if pages >= 512 and all(int(row["records"]) == pages for row in rows):
        # At 85% pressure a full turn resets spacing to its cost per
        # frame. Exclude wake latency, startup and actual refusals.
        spacing = min(max(10_000, longest // pages), 10_000_000)
        print(f"max turn {longest/1e6:.3f} ms, 32 paced admissions {32*spacing/1e6:.3f} ms")
    print(f"old extra ms preparation {prep:.2f}, tail {tail:.2f}")
    for name, ms in (("transfer", transfer), ("model", raw), ("adjusted", adjusted),
                     ("old model", raw + prep + tail), ("old adjusted", adjusted + prep + tail)):
        print(f"{name} {ms:.2f} ms, {1000 * pages / ms:.0f} pages/s")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace", type=Path)
    parser.add_argument("pages", type=int)
    parser.add_argument("after", type=int)
    parser.add_argument("through", type=int)
    parser.add_argument("--mib-s", type=int, default=200, help="stream rate for sensitivity estimate")
    args = parser.parse_args()
    with args.trace.open(newline="") as trace:
        turns = [r for r in csv.DictReader(trace) if r["pages"] == str(args.pages)
                 and args.after < int(r["through"]) <= args.through]
    if not turns or args.mib_s <= 0:
        parser.error("need full turns and a positive stream rate")
    budget(turns, args.pages, args.mib_s)
