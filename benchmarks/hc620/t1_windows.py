"""Join a separate three-round 32 GiB T1 comparison to measured callback and member windows."""

import argparse
import csv
from pathlib import Path
import sys
import tempfile
import zlib

import s6archive as archive
import s6dispatch as dispatch
from s6guest import MIB, require
import s6matrix as matrix
import s6member as member
from s6sequence_report import TIMES, digest
import s6windows as callbacks
from stripe_windows import read_rows

LAYOUTS = ("raid10", "raid6")
T1 = "shorafs-t1"
NAMES = ("warm", "reclaim", *matrix.WORKLOADS, "sample")
STAGE = 512 * MIB
SIZE = 32768 * MIB
SLOTS = 786431
SAMPLE_PAGES = 256
PAGES = 8192
SCHEMA = set("layout stack rep builds options checksum_dirty_pages volume_zones sample_sha256 evidence reads".split())


def options(layout):
    """Relative names below are placeholders for the private socket and the three cache files."""
    require(layout in LAYOUTS, "unexpected comparison layout")
    flags = ["--linux", "--member-stats", "--workers", "4", "--admin", "stats.sock", "--request-stats",
             "--pipeline-writes", "--pace-resets", "--cache-bytes", str(16 * MIB), "--index-cache-pages",
             "65536", "--split-cache-bytes", str(64 * MIB), "--fair-requests", "--parallel-reads"]
    if layout == "raid10":
        flags.append("--nearby-mirror-reads")
    return flags + ["--defer-band-close", "--append-window-mib", "8", "--tier-direct", "--tier", "clean",
                    "--tier-random", "--stage", "stage", str(STAGE), "--stripe-stage", "stripe", str(STAGE),
                    "--tier-recent-writes", "--stage-tree-cache"]


def intervals(evidence):
    devices = member.audit(evidence, NAMES)
    stats = evidence["stats"].copy()
    inputs = stats.pop("member_io")["inputs"]
    require(not any(v["failures"] for m in inputs for v in m.values()), "failed member command")
    for name in ("warm", "seq-write"):
        written = {d["input"] for d in devices if d["phase"] == name and d["bytes"] and
                   d["operation"] in ("data_fua", "data_write")}
        require(written == set(range(4)), "missing member data writes")
    require(any(d["operation"] == "data_read" and d["phase"] == "seq-read" and d["bytes"]
                for d in devices), "no member data reads")
    return callbacks.audit(evidence["windows"], stats, NAMES), devices, stats


def configuration(layout, stats, calls):
    dispatch.clean(stats)
    require(stats["workers"] == 4 and not any(k in stats for k in ("fuse_uring_depth", "adaptive_requests"))
            and not stats.get("read_ahead_bytes"), "unexpected frontend")
    for option in ("fair-requests", "parallel-reads", "nearby-mirror-reads", "join-raid6-reads",
                   "defer-band-close", "align-append-window", "retain-read-hints", "bounded",
                   "tier-recent-writes", "stage-tree-cache"):
        key = option.replace("-", "_")
        require(stats.get(key) == 1 if "--" + option in options(layout) else key not in stats, key)
    require(0 < stats["split_cache_bytes"] <= 64 * MIB and not stats["split_cache_rejects"], "split cache")
    require(stats["capacity"] == stats["stripe_capacity"] == STAGE and
            stats["staged"] == stats["drained"] + stats["replaced"], "staging imbalance")
    random_writes = sum(t["write"]["count"] for name, t in calls.items() if name.startswith("randwrite"))
    require(random_writes and stats["staged"] == random_writes * 4096, "random write routing")
    require(stats["append_window_bytes"] == 8 * MIB and stats["append_bytes"] == 2 * SIZE and
            stats["append_calls"] == 2 * SIZE // MIB and
            2 * (SIZE // (8 * MIB)) <= stats["append_batches"] <= stats["append_calls"],
            "unexpected append routing")


def activity(phase, operations, job, duration_ns):
    """Validate the logged window, including fio ramp traffic and any final sync."""
    active = {k for k, v in operations.items() if v["count"]}
    if phase == "reclaim":
        require(active == {"sync"} and operations["sync"]["count"] == 1, "missing reclaim sync")
    elif phase == "sample":
        require(active == {"read"} and operations["read"]["count"] == SAMPLE_PAGES, "wrong sample read count")
    else:
        op = "write" if phase == "warm" else matrix.WORKLOADS[phase][0].removeprefix("rand")
        require(active == ({"write", "sync"} if op == "write" else {"read"}) and
                operations["sync"]["count"] == int(op == "write"), "wrong callbacks or sync count")
        n = operations[op]["count"]
        if phase.startswith("rand"):
            require(n >= job["io_bytes"] // 4096, "random callbacks below fio count")
        else:
            require(n == SIZE // MIB, "unexpected sequential callback count")
        require((job["wall_ms"] + (job.get("post_sync_ms") or 0)) * 1e6 <= duration_ns, "short callback window")


def trial(record, jobs, verified):
    key = archive.group(record)
    layout, stack, rep = key
    require(set(record) == SCHEMA and stack == T1 and record["options"] == options(layout),
            "unexpected mount configuration")
    require(record["builds"].keys() == {"shora", "shorafs", "shorafs_verify", "fio"} and
            all(map(digest, record["builds"].values())), "missing build identity")
    require(type(record["checksum_dirty_pages"]) is int and record["checksum_dirty_pages"] == PAGES and
            type(record["volume_zones"]) is int and record["volume_zones"] == 130, "unexpected native geometry")
    require(digest(record["sample_sha256"]) and record["sample_sha256"] == verified[key]["sha256"],
            "wrong cold sample")
    checks = verified[key]["metrics"]
    require(checks["warm_bytes"] == SIZE and checks["tier_payload_bytes"] == SLOTS * 4096 and
            checks["warm_ms"] > 0, "missing preconditioning or tier geometry")
    evidence = record["evidence"]
    calls, devices, stats = intervals(evidence)
    configuration(layout, stats, calls)
    shared = {k for k in archive.FUSE if not k.startswith("tier_qd")} | {"tier_misses"}
    require(all(checks.get(k) == stats.get(k) for k in shared), "different unmount figures")
    hits = 0
    for qd in (1, 32):
        eligible = checks[f"tier_qd{qd}_eligible"]
        observed = checks[f"tier_qd{qd}_hits"]
        require(observed <= eligible <= calls[f"randread-qd{qd}"]["read"]["count"], "invalid eligible count")
        hits += observed
    require(hits <= stats["tier_hits"], "invalid tier hits")
    measurements = {job["workload"]: jobs[job["name"]] for job in matrix.jobs(*key)}
    measurements["warm"] = dict(wall_ms=checks["warm_ms"])
    rows = []
    for name, window in zip(NAMES, evidence["windows"], strict=True):
        job = measurements.get(name, {})
        length = window["end"]["sampled_ns"] - window["begin"]["started_ns"]
        activity(name, calls[name], job, length)
        for op, sample in calls[name].items():
            if not sample["count"]:
                continue
            row = dict(layout=layout, stack=stack, rep=rep, phase=name, operation=op, callbacks=sample["count"],
                       hints=sample["hints"], callback_ge_s=sample["total_1s"])
            row.update({k[:-2] + "ms": sample[k] / 1e6 for k in TIMES})
            for field in ("MiB_s", "iops", "p99_ms", "p999_ms", "max_ms", "wall_ms", "post_sync_ms"):
                row[field] = job.get(field) if op != "sync" else None
            rows.append(row)
    identity = dict(layout=layout, stack=stack, rep=rep)
    reads = read_rows(record["reads"], evidence, devices, NAMES)
    return rows, [dict(identity, **d) for d in devices], [dict(identity, **r) for r in reads]


def audit(path, *, layouts=LAYOUTS, rounds=matrix.ROUNDS):
    # Cold verification belongs to the offline replay. Keep the live
    # measurement bundle independent of the historical control tables.
    from s6effects import read_cold
    from s6report import _check_json

    order = [(layout, T1, rep) for layout in layouts for rep in rounds]
    expected = set(order)
    jobs, raw, verified, completed = archive.ingest(path / "evidence.jsonl.gz", path / "checks.jsonl.gz")
    require(completed == verified.keys() == expected and len(jobs) == len(expected) * len(matrix.WORKLOADS),
            "missing or extra groups")
    require({row["fio_version"] for row in jobs.values()} == {"fio-3.39"}, "unexpected fio version")
    _check_json(path / "evidence.jsonl.gz", (raw[j["name"]] for key in order for j in matrix.jobs(*key)))
    _check_json(path / "checks.jsonl.gz", (verified[k] for k in order))
    read_cold(path / "cold.csv", [dict(check, **check["metrics"]) for check in verified.values()])
    seen, applications, members, reads = set(), [], [], []
    builds = None
    for record in archive.records(path / "windows.jsonl.gz"):
        key = archive.group(record)
        require(key in expected and key not in seen, "unexpected or duplicate windows")
        require(record == public_record(record), "unexpected mount fields")
        seen.add(key)
        rows, devices, stripes = trial(record, jobs, verified)
        if builds is None:
            builds = record["builds"]
        require(builds == record["builds"], "different builds")
        applications.extend(rows)
        members.extend(devices)
        reads.extend(stripes)
    require(seen == expected, "missing windows")
    return applications, members, reads


def public_record(row):
    # Keep only numeric counters from the known daemon interfaces. Nothing in
    # the original invocation, socket or cache path is needed for replay.
    data = row["evidence"]
    stats = data["stats"]
    fields = set(archive.FUSE) | callbacks.QUEUE | {"tier_misses", "stage_tree_cache", "parallel_reads",
             "nearby_mirror_reads", "join_raid6_reads", "tier_recent_writes", "defer_band_close", "append_window_bytes",
             "align_append_window", "retain_read_hints", "bounded", "member_io", "fuse_uring_depth"}
    keep = {k: v for k, v in stats.items() if k in fields or k.startswith(callbacks.PREFIXES)}
    return dict(row, evidence=dict(data, stats=keep))


def capture(paths, output, *, layouts=LAYOUTS, rounds=matrix.ROUNDS):
    """Publish only the selected complete candidate groups, atomically after replay."""
    import s6capture as ingest
    from s6effects import COLD
    groups, progress = {}, []
    for ordinal, source in enumerate(paths, 1):
        ingest.read_log(source, ordinal, groups, progress, instrumented=True)
    order = [(layout, T1, rep) for layout in layouts for rep in rounds]
    require(set(order) == groups.keys(), "mismatched comparison selection")
    require(not output.exists() and not output.is_symlink(), "output already exists")
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent) as work:
        ready = Path(work) / "archive"
        ready.mkdir()
        archive.save_evidence(ready / "evidence.jsonl.gz", (job for key in order for job in groups[key][0]))
        archive.save_evidence(ready / "checks.jsonl.gz", (groups[key][1] for key in order))
        archive.save_evidence(ready / "windows.jsonl.gz", (public_record(groups[key][3]) for key in order))
        ingest.write_table(ready / "cold.csv", COLD, (groups[key][2] for key in order))
        ingest.write_table(ready / "progress.csv", ["layout", "stack", "rep", "observed", "awaiting", "status"],
                           (dict(layout=key[0], stack=key[1], rep=key[2], observed=n, awaiting=stage,
                                 status="superseded" if key in groups else "pending") for key, n, stage in progress))
        applications, devices, reads = audit(ready, layouts=layouts, rounds=rounds)
        archive.write_csv(ready / "callbacks.csv", applications)
        archive.write_csv(ready / "members.csv", devices)
        archive.write_csv(ready / "stripe-reads.csv", reads)
        ready.rename(output)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    table = parser.add_mutually_exclusive_group()
    table.add_argument("--devices", action="store_true")
    table.add_argument("--reads", action="store_true")
    parser.add_argument("--capture", type=Path, nargs="+", metavar="PRIVATE_LOG",
                        help="create a new comparison archive from chronological local logs")
    parser.add_argument("--layout", choices=LAYOUTS, help="expect only this layout")
    parser.add_argument("--rounds", type=int, choices=matrix.ROUNDS, default=3,
                        help="expect exactly the first N rounds")
    args = parser.parse_args()
    try:
        layouts = (args.layout,) if args.layout else LAYOUTS
        rounds = matrix.ROUNDS[:args.rounds]
        if args.capture:
            capture(args.capture, args.directory, layouts=layouts, rounds=rounds)
        tables = audit(args.directory, layouts=layouts, rounds=rounds)
    except (AttributeError, KeyError, IndexError, TypeError, ValueError, OverflowError, OSError,
            EOFError, csv.Error, zlib.error, RuntimeError) as exc:
        parser.error(f"invalid T1 windows archive ({type(exc).__name__})")
    data = tables[2 if args.reads else 1 if args.devices else 0]
    writer = csv.DictWriter(sys.stdout, fieldnames=list(data[0]), lineterminator="\n")
    writer.writeheader()
    writer.writerows(data)


if __name__ == "__main__":
    main()
