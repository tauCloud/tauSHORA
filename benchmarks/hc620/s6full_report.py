"""Offline checks for the full-geometry HC620 v9 workload.

Input is a redacted JSONL stream, never the machine log. The first completed
interval is the origin for wall time and device sectors. Its own latency is
measured, but disk traffic before that observation is deliberately excluded.
"""

import argparse
from array import array
import csv
from hashlib import sha256
from itertools import groupby
from pathlib import Path
import random
import struct
import sys

import s6archive as archive
from s6candidate_report import PATH
from s6full import CAPACITY, CHUNK, GIB, INTERVAL, MIB, PAGE, SEED, target_bytes
from s6guest import require
import s6member as member
import s6windows as windows

TARGET = target_bytes(CAPACITY)
TURNS, BATCHES, PAGES, SAMPLES = 32, 128, 4096, 256
SECOND = 10**9
WORKERS = 4


def reference(*, size=TARGET, span=GIB, turns=TURNS, batches=BATCHES, pages=PAGES, samples=SAMPLES):
    """Regenerate the cold digest independently of the writer, without any file I/O."""
    require(size % CHUNK == span % CHUNK == 0 and 0 < span <= size // 8 and 1 < samples <= size // CHUNK
            and min(turns, batches, pages) > 0, "invalid reference geometry")
    # Zero means untouched. Store the last operation number per 4 KiB page.
    latest = array("I", [0]) * (span // PAGE)
    for batch in range(batches):
        rng = random.Random(SEED + batch)
        for i in range(pages):
            latest[rng.randrange(len(latest))] = batch * pages + i + 1
    groups = set(range(8 * span // CHUNK))
    groups.update(i * (size // CHUNK - 1) // (samples - 1) for i in range(samples))
    digest = sha256()
    base = sha256(b"tauSHORA-full-v9").digest() * (MIB // 32)
    for group in sorted(groups):
        start = group * CHUNK
        # For each of the eight spans, derive the last turn that could
        # have reached it, including an incomplete rotation in the VM.
        first = start // span + 1
        generation = first + 8 * ((turns - first) // 8) if first <= min(8, turns) else 0
        digest.update(start.to_bytes(8, "little"))
        for offset in range(start, start + CHUNK, MIB):
            data = bytearray(base)
            for pos in (0, MIB - 16):
                data[pos:pos + 16] = struct.pack("<QQ", offset + pos, generation)
            if offset < span:
                for pos in range(0, MIB, PAGE):
                    n = latest[(offset + pos) // PAGE]
                    if n:
                        batch, ordinal = divmod(n - 1, pages)
                        page = struct.pack("<4Q", offset + pos, batch, ordinal, SEED)
                        data[pos:pos + PAGE] = page * (PAGE // len(page))
            digest.update(data)
    return dict(size=size, checked_bytes=len(groups) * CHUNK, modified_pages=sum(bool(n) for n in latest),
                sample_sha256=digest.hexdigest())


# Fixed before cold verification. Use --reference to reproduce without an array.
COLD = dict(size=26331697905664, checked_bytes=10729029632, modified_pages=226642,
            sample_sha256="1b46fca6dc739b2939d8e38357f7b3ecf2b479e044fafe2c44571e9248a5b70c")
TIMES = {"elapsed_ns", "sync_ns", "p99_ns", "max_ns", "seconds"}
FIELDS = TIMES | {"rss_kib", "since_ns", "space", "sectors"}
SPACE = {"capacity", "resident", "pinned", "hits", "misses", "promotions", "volume", "live", "written",
         "reserve", "resets", "relocated", "reclaimed"}
MOUNT = {"workers", "capacity", "stripe_capacity", "dirty", "failures", "tier_errors", "tier_corrupt",
         "stripe_stage_errors", "stripe_stage_corrupt", "stripe_stage_used_bytes", "staged", "drained",
         "replaced", "bypass", "member_io", "stage_tree_cache", "pipelined", "slot_writes",
         "bypass_overwrites", "stripe_stage_peak_bytes", "stripe_staged_bytes", "stripe_bypass_bytes",
         "stripe_stage_reads", "stripe_stage_writes", "tier_hits", "tier_misses", "tier_writes"}
PROFILE = {"fair_requests", "request_queue_peak", "append_window_bytes", "align_append_window", "defer_band_close",
           "gc_audit_nodes", "gc_audit_yields", "gc_audit_resumes", "gc_audit_invalidations", "gc_audit_us",
           "append_calls", "append_batches", "append_bytes", "overwrite_calls", "overwrite_batches",
           "overwrite_bytes", "relocated", "checkpoints", "checkpoint_max_ns"}


def plan():
    """Order matters. The first snapshot covers one interval, the next eight."""
    for start in range(0, TARGET, INTERVAL):
        end = min(start + INTERVAL, TARGET)
        yield dict(phase="fill", start=start, end=end, calls=(end - start) // CHUNK, generation=0)
        if start % (8 * INTERVAL) == 0 or end == TARGET:
            yield dict(phase="window", end=end)
    for i in range(TURNS):
        start = i % 8 * GIB
        yield dict(phase="overwrite", start=start, end=start + GIB, calls=GIB // CHUNK, generation=i + 1)
    for batch in range(BATCHES):
        yield dict(phase="random", batch=batch, calls=PAGES)
    yield dict(phase="churn")
    yield dict(phase="unmount")
    yield dict(phase="cold", **COLD)
    yield dict(phase="verify")
    yield dict(phase="complete", exit=0, new_errors=0)


def counters(values):
    require(all(type(n) is int and 0 <= n < 2**64 for n in values), "expected unsigned counters")


def interval(row, previous):
    space, sectors = row["space"], row["sectors"]
    require(isinstance(space, dict) and space.keys() == SPACE and isinstance(sectors, list)
            and len(sectors) == 5, "unexpected space or sector fields")
    counters([*(row[k] for k in FIELDS - {"space", "sectors"}), *space.values(), *sectors])
    elapsed, sync, peak, p99, slow, n = (row[k] for k in ("elapsed_ns", "sync_ns", "max_ns", "p99_ns",
                                                         "seconds", "calls"))
    tail = n // 100 + 1
    require(0 < p99 <= peak and slow <= n and (peak >= SECOND) == bool(slow)
            and (p99 >= SECOND) == (slow >= tail), "inconsistent latency distribution")
    # At least tail calls reached the reported P99, one of them the maximum.
    lower = peak + (tail - 1) * p99
    if 0 < slow < tail:
        lower += (slow - 1) * (SECOND - p99)
    elif slow > tail:
        lower += (slow - tail) * SECOND
    require(0 < sync and sync + lower <= elapsed, "impossible write and sync duration")
    live = row["end"] if row["phase"] == "fill" else TARGET
    require(live == space["live"] <= space["written"] <= space["volume"] == CAPACITY
            and space["reserve"] == 2 * GIB and space["capacity"] == 16 * MIB
            and space["pinned"] <= space["resident"] <= space["capacity"] and row["rss_kib"] > 0,
            "unexpected capacity, occupancy or memory")
    if previous is None:
        require(not row["since_ns"] and not any(sectors), "nonzero origin")
    else:
        # /proc/PID/status VmHWM is an approximate observation. Unlike
        # the cumulative I/O counters it can fall between two samples.
        require(previous["since_ns"] < row["since_ns"]
                and all(a <= b for a, b in zip(previous["sectors"], sectors))
                and all(previous["space"][k] <= space[k] for k in
                        ("resets", "relocated", "reclaimed", "hits", "misses", "promotions")),
                "observation counter regressed")
    size = n * (PAGE if row["phase"] == "random" else CHUNK)
    number = row["batch"] if row["phase"] == "random" else row["generation"] or row["start"] // INTERVAL
    return dict(phase=row["phase"], number=number,
                bytes=size, calls=n, MiB_s=round(size * SECOND / (elapsed * MIB), 6),
                elapsed_ns=elapsed, sync_ns=sync, p99_ns=p99, max_ns=peak, seconds=slow, rss_kib=row["rss_kib"],
                since_ns=row["since_ns"], hdd_sectors=sum(sectors[:4]), optane_sectors=sectors[-1],
                **{k: space[k] for k in ("live", "written", "resets", "relocated", "reclaimed")})


def path_window(stats, index, last, rows):
    timed = windows.snapshot(stats, index)
    require("intervening" in timed["read"] and "fuse_uring_depth" not in stats and not stats["in_flight"]
            and stats["started_ns"] >= last, "missing profile, unfinished or overlapping windows")
    writes = sum(r["calls"] if r["phase"] == "random" else r["bytes"] // MIB for r in rows)
    require(timed["read"]["count"] == 0 and timed["write"]["count"] == writes
            and timed["sync"]["count"] == len(rows), "different callback counts")
    duration = sum(r["elapsed_ns"] for r in rows)
    sync = sum(r["sync_ns"] for r in rows)
    width = stats["sampled_ns"] - stats["started_ns"]
    require(duration <= width, "work beyond window")
    # The daemon holds one guard through fuse_reply_* and stops the timer
    # afterwards. The caller can already have returned by then. Bound full
    # service by the quiescent window, including its worker concurrency.
    held = sum(t["hold_ns"] for t in timed.values())
    waiting = sum(t["wait_ns"] for t in timed.values())
    require(held <= width and held + waiting <= WORKERS * width, "callback time exceeds window capacity")
    # Admission and the instrumented I/O paths precede the reply. Serialized
    # fdatasync calls have one callback each. An 8 MiB pwrite can split into
    # multiple callbacks, whose waits need not be disjoint.
    for op, budget, limit, workers in (("write", duration - sync, "max_ns", WORKERS),
                                       ("sync", sync, "sync_ns", 1)):
        t = timed[op]
        paths = sum(t[k] for k in PATH)
        worst = t["worst_wait_ns"] + sum(t["worst_" + k] for k in PATH)
        require(paths <= budget and t["wait_ns"] + paths <= workers * budget
                and max(t["wait_max_ns"], worst) <= max(r[limit] for r in rows),
                "pre-reply work exceeds caller duration")
    return timed


def mount(stats, filling):
    fields = {k for k in stats if not k.startswith(windows.PREFIXES)}
    require(fields == (MOUNT | PROFILE if filling else MOUNT), "unreviewed unmount fields")
    plain = stats.copy()
    devices = plain.pop("member_io")
    member.check(devices)
    ops = windows._mount(plain)
    require(stats["workers"] == WORKERS and "intervening" in ops["read"]
            and not any(op["failures"] for disk in devices["inputs"] for op in disk.values())
            and not any(stats[k] for k in ("dirty", "failures", "tier_errors", "tier_corrupt",
                                           "stripe_stage_errors", "stripe_stage_corrupt", "stripe_stage_used_bytes"))
            and stats["staged"] == stats["drained"] + stats["replaced"], "I/O or staging failure")
    if filling:
        require(stats["fair_requests"] == stats["defer_band_close"] == stats["align_append_window"] == 1
                and stats["append_window_bytes"] == CHUNK and stats["stage_tree_cache"] == 1
                and stats["capacity"] == stats["stripe_capacity"] == 512 * MIB
                and stats["gc_audit_nodes"] == 8192
                and stats["gc_audit_resumes"] + stats["gc_audit_invalidations"] <= stats["gc_audit_yields"]
                and stats["checkpoints"] and stats["checkpoint_max_ns"], "unexpected write policy")
        for kind, size in (("append", TARGET), ("overwrite", TURNS * GIB)):
            require(stats[kind + "_bytes"] == size and stats[kind + "_calls"] == size // MIB
                    and size // CHUNK <= stats[kind + "_batches"] <= stats[kind + "_calls"],
                    "unexpected large-write totals")
        require(stats["bypass"] == TARGET + TURNS * GIB and stats["bypass_overwrites"] == TURNS * GIB
                and stats["slot_writes"] == PAGES * BATCHES and stats["staged"] == PAGES * BATCHES * PAGE
                and stats["replaced"] % PAGE == 0, "unexpected file-stage totals")
        # Only pages actually drained reach RAID. An overwritten dirty page
        # can be replaced before drain. Relocations also consume native space.
        native = stats["bypass"] + stats["drained"] + stats["relocated"]
        require(stats["stripe_staged_bytes"] + stats["stripe_bypass_bytes"] == native
                and stats["stripe_stage_peak_bytes"] <= stats["stripe_capacity"],
                "unexpected RAID-stage totals")
        # pipelined counts native writes admitted behind an outstanding
        # write to the same zone. Each ticket carries at least one sector.
        require(stats["pipelined"] <= native // PAGE, "impossible overlapping write count")
        require(all(d["data_write"]["bytes"] + d["data_fua"]["bytes"] >= TARGET // 2
                    for d in devices["inputs"]), "missing RAID10 data writes")
    else:
        require(not any(stats[k] for k in ("capacity", "stripe_capacity", "staged", "bypass", "bypass_overwrites",
                                           "stage_tree_cache", "pipelined", "slot_writes", "stripe_stage_peak_bytes",
                                           "stripe_staged_bytes", "stripe_bypass_bytes", "stripe_stage_reads",
                                           "stripe_stage_writes", "tier_hits", "tier_misses", "tier_writes"))
                and not ops["write"]["count"] and not ops["sync"]["count"]
                and ops["read"]["count"] >= COLD["checked_bytes"] // MIB
                and sum(d["data_read"]["bytes"] for d in devices["inputs"]) >= COLD["checked_bytes"],
                "unexpected cache-free verification")
    return ops


def audit(records, *, partial=False):
    expected = plan()
    calls, snapshots, pending = [], [], []
    last = 0
    previous = None
    for row in records:
        want = next(expected, None)
        require(want and isinstance(row, dict) and all(type(row.get(k)) is type(v) and row[k] == v
                                                     for k, v in want.items()), "wrong record order or value")
        phase = want["phase"]
        if "calls" in want:
            require(row.keys() == want.keys() | FIELDS, "unexpected interval fields")
            entry = interval(row, previous)
            calls.append(entry)
            pending.append(entry)
            previous = row
        elif phase in ("window", "churn", "unmount", "verify"):
            require(row.keys() == want.keys() | {"stats"} and isinstance(row["stats"], dict), "missing statistics")
            stats = row["stats"]
            if phase in ("window", "churn"):
                snapshots.append(path_window(stats, len(snapshots) + 1, last, pending))
                last = stats["sampled_ns"]
                pending.clear()
            elif phase == "unmount":
                windows.reconcile(mount(stats, True), snapshots, last)
            else:
                mount(stats, False)
        else:
            require(row.keys() == want.keys(), "extra verification fields")
    complete = next(expected, None) is None
    require(calls and (complete or partial), "incomplete run")
    return calls, complete


def profiles(records):
    """One row per closed window in an already audited stream."""
    size = elapsed = sync = 0
    for row in records:
        if "calls" in row:
            size += row["calls"] * (PAGE if row["phase"] == "random" else CHUNK)
            elapsed += row["elapsed_ns"]
            sync += row["sync_ns"]
        elif row["phase"] in ("window", "churn"):
            stats = row["stats"]
            out = dict(window=stats["window"], phase="fill" if "end" in row else "churn",
                       bytes=size, elapsed_ns=elapsed, MiB_s=round(size * SECOND / (elapsed * MIB), 6))
            for op in ("write", "sync"):
                for key in ("count", "total_1s", "total_max_ns", "worst_wait_ns", "worst_hold_ns",
                            "worst_queue_ns", "worst_lock_ns", "worst_enroll_ns", "worst_intervening",
                            "wait_ns", "hold_ns", *PATH, *("worst_" + k for k in PATH)):
                    field = op + "_" + key
                    out[field] = stats["request_" + field]
            out["fdatasync_ns"] = sync
            out["sync_callback_delta_ns"] = out["sync_wait_ns"] + out["sync_hold_ns"] - sync
            yield out
            size = elapsed = sync = 0


def summary(calls, *, occupancy=False):
    """Pool elapsed time and counts. Only syncs have a complete latency sample."""
    def bucket(row):
        if occupancy:
            # Attribute the entire interval to its starting occupancy.
            # The final rounded-up group can finish just above 95%.
            return (row["live"] - row["bytes"]) * 20 // CAPACITY * 5
        return row["phase"]

    if occupancy:
        calls = (row for row in calls if row["phase"] == "fill")
    previous = None
    rss_high = 0
    for key, group in groupby(calls, key=bucket):
        rows = list(group)
        elapsed = sum(r["elapsed_ns"] for r in rows)
        size = sum(r["bytes"] for r in rows)
        count = sum(r["calls"] for r in rows)
        sync = sorted(r["sync_ns"] for r in rows)
        # All deltas start at the preceding sync. The first observation
        # includes cleanup of the diagnostic files and has no prior sample.
        origin = previous or rows[0]
        last = rows[-1]
        rss = [origin["rss_kib"], *(r["rss_kib"] for r in rows)]
        rss_high = max(rss_high, max(rss))
        label = (dict(start_percent=key, from_bytes=last["live"] - size, to_bytes=last["live"])
                 if occupancy else dict(phase=key))
        yield dict(**label, intervals=len(rows), calls=count, bytes=size, elapsed_ns=elapsed,
                   MiB_s=round(size * SECOND / (elapsed * MIB), 6), iops=round(count * SECOND / elapsed, 6),
                   interval_p99_min_ns=min(r["p99_ns"] for r in rows),
                   interval_p99_max_ns=max(r["p99_ns"] for r in rows),
                   write_max_ns=max(r["max_ns"] for r in rows), write_1s=sum(r["seconds"] for r in rows),
                   sync_p50_ns=sync[(len(rows) - 1) // 2], sync_p99_ns=sync[(99 * len(rows) - 1) // 100],
                   sync_max_ns=sync[-1], sync_1s=sum(t >= SECOND for t in sync),
                   rss_hwm_kib=rss_high, rss_last_kib=rss[-1],
                   rss_decreases=sum(new < old for old, new in zip(rss, rss[1:])),
                   last_nonlive_bytes=last["written"] - last["live"],
                   max_nonlive_bytes=max(r["written"] - r["live"] for r in rows),
                   zone_resets=last["resets"] - origin["resets"],
                   relocated_bytes=last["relocated"] - origin["relocated"],
                   reclaimed_bytes=last["reclaimed"] - origin["reclaimed"],
                   traffic_input_bytes=size if previous else size - origin["bytes"],
                   hdd_write_bytes=(last["hdd_sectors"] - origin["hdd_sectors"]) * 512,
                   optane_write_bytes=(last["optane_sectors"] - origin["optane_sectors"]) * 512)
        previous = last


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("evidence", type=Path, nargs="?")
    parser.add_argument("--partial", action="store_true", help="allow a checked prefix, including an open window")
    output = parser.add_mutually_exclusive_group()
    output.add_argument("--csv", action="store_true", help="emit each synced interval")
    output.add_argument("--windows", action="store_true", help="emit each closed request window")
    output.add_argument("--summary", action="store_true", help="aggregate measured intervals by workload phase")
    output.add_argument("--occupancy", action="store_true", help="group fill intervals by starting occupancy in 5%% steps")
    parser.add_argument("--reference", action="store_true", help="recompute the expected cold digest")
    args = parser.parse_args()
    if args.reference:
        require(reference() == COLD, "reference disagrees with fixed cold digest")
        print(COLD, file=sys.stderr)
    if args.evidence:
        records = list(archive.records(args.evidence))
        calls, complete = audit(records, partial=args.partial)
        print("complete" if complete else "partial", len(calls), "synced intervals", file=sys.stderr)
        if args.csv or args.windows or args.summary or args.occupancy:
            rows = calls
            if args.windows:
                rows = list(profiles(records))
            elif args.summary or args.occupancy:
                rows = list(summary(calls, occupancy=args.occupancy))
            require(rows, "no closed request window yet")
            out = csv.DictWriter(sys.stdout, rows[0].keys(), lineterminator="\n")
            out.writeheader()
            out.writerows(rows)
    elif not args.reference:
        parser.error("provide evidence or --reference")


if __name__ == "__main__":
    main()
