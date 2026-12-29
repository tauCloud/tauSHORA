"""Publish S6 hardware evidence from local text or gzip logs, with no device access.

Pass complete logs in chronological order. Only an unfinished suffix in each input
is allowed. A completed retry can replace that suffix, never a successful group.
The archive includes cold.csv (one verified group per row) and progress.csv
(excluded suffixes). The F3 tree is computed during the cold read. Only the
256-page sample has an independently recorded digest from before unmount.
"""

import argparse
import ast
import csv
import gzip
import json
import re
import tempfile
import zlib
from pathlib import Path

import s6archive as archive
import s6matrix as matrix

ROOT = Path(__file__).resolve().parents[2]
SIZE = 32 << 30
STAGE = 512 << 20
SLOTS = 786431
METADATA_PAGES = 393216
# These flags are easy to lose when normalizing the private daemon report.
# The baseline used the standard read stream and ordinary four-worker queue.
NON_BASELINE = ("join_raid6_reads", "nearby_mirror_reads", "parallel_reads", "read_ahead_bytes",
                "stage_tree_cache", "tier_recent_writes", "append_window_bytes", "align_append_window",
                "retain_read_hints", "bounded", "defer_band_close",
                "fuse_uring_depth", "fair_requests", "adaptive_requests", "gc_audit_nodes",
                "checkpoint_page_target")
COLD_FIELDS = """bytes transaction extents segments plan_bytes windows live_bytes read_bytes
logical_jumps ordered_jumps index_cache_pages index_used_pages index_recovery_reads index_check_reads
assembly_ms metadata_ms payload_ms elapsed_ms""".split()
COLD_COLUMNS = ["algorithm", "sha256_tree", *COLD_FIELDS]
EVENTS = set("""GROUP FORMAT CREATING READY INSPECT START RESULT RECLAIM TIER WARM
SPACE SAMPLE FUSE REMOVED COLD VERIFIED COMPLETE""".split())
STAMP = re.compile(rb"^\d{4}-\d\d-\d\dT\d\d:\d\d:\d\dZ ([A-Z]+) (.*)$")


class CaptureError(ValueError):
    """Messages contain only input ordinals, line numbers and fixed labels."""


class Tail(Exception):
    pass


def require(ok):
    if not ok:
        raise ValueError("invalid record")


def literal(text):
    # The runner prints Python tuples, lists and dictionaries alongside JSON.
    require(len(text) < 65536)
    node = ast.parse(text, mode="eval")
    for item in ast.walk(node):
        if isinstance(item, ast.Dict):
            require(len(item.keys) == len({ast.literal_eval(k) for k in item.keys}))
    return ast.literal_eval(node)


def events(stream):
    awaiting_fuse = False
    for n, line in enumerate(stream, 1):
        if not line.endswith(b"\n"):
            # A live log may end in an in-flight write. Never publish that line.
            return
        line = line.rstrip(b"\r\n")
        if line.startswith((b"S6J ", b"S6V ", b"S6T ")):
            yield n, line[:3].decode(), line[4:].decode()
        elif (match := STAMP.fullmatch(line)) and (kind := match[1].decode()) in EVENTS:
            if kind == "FUSE" and not match[2].startswith(b"{"):
                # The daemon may print a warning line before its metrics JSON.
                awaiting_fuse = True
                continue
            awaiting_fuse = False
            yield n, kind, match[2].decode()
        elif awaiting_fuse and line.startswith(b"{"):
            awaiting_fuse = False
            yield n, "FUSE", line.decode()


class Reader:
    def __init__(self, stream):
        self.events = events(stream)
        self.line = self.count = 0
        self.session = None
        self.stage = "GROUP"

    def take(self, stage):
        self.stage = stage
        event = next(self.events, None)
        if event is None:
            raise Tail
        self.line, kind, text = event
        require(kind == stage)
        return text

    def session_field(self, stage):
        session, data = self.take(stage).split(" ", 1)
        require(session == self.session)
        return data

    def document(self, stage):
        record = json.loads(self.take(stage), object_pairs_hook=archive.unique)
        require(record["session"] == self.session)
        return record


def configuration(reader, key, *, instrumented=False):
    layout, stack, rep = key
    require(reader.take("FORMAT").split() == [layout, stack, str(rep)])
    args = literal(reader.take("CREATING"))
    pool = args[2]
    extra = ("--checksum-dirty-pages", "8192") if instrumented else ()
    if instrumented:
        require(layout in ("raid10", "raid6") and stack == "shorafs-t1")
    require(type(pool) is str and pool and args == (
        "native-array-create", layout, pool, "152" if stack == "xfs" else "130",
        "--format", "9", "--stripe-unit-kib", "64", *extra))
    require(reader.take("READY") == "native-array-create")
    commands = [("native-volume-create", "data", "130")]
    if stack == "xfs":
        commands += [("native-volume-create", "meta", "22"), ("block-create", "meta", "131072")]
    if stack.startswith("shorafs-"):
        commands += [("mkfs", "data", "--linux", "--format", "3", "--metadata-pages", str(METADATA_PAGES))]
    for cmd in commands:
        require(literal(reader.take("CREATING")) == cmd and reader.take("READY") == cmd[0])
    return pool


def inspect(reader, layout, stack):
    name, seq, metadata, _, _, volumes = reader.take("INSPECT").split(" ", 5)
    require(name.lower() == layout and int(seq) > 0 and 0 < int(metadata) <= (16 << 30) - 8192)
    expected = {"data": 130, **({"meta": 22} if stack == "xfs" else {})}
    vols = literal(volumes)
    require(len(vols) == len(expected) and {v["id"]: v["zones"] for v in vols} == expected)
    cap = matrix.LAYOUTS[layout] * 65536
    require(all(v["capacity_blocks"] == cap and v["zone_blocks"] == 1 << (cap - 1).bit_length() for v in vols))
    return int(seq)


def tier(reader, stack, phase, evidence=None):
    name, payload = reader.session_field("TIER").split(" ", 1)
    require(name == phase)
    snapshots = literal("[" + payload.replace("} {", "}, {") + "]")
    require(len(snapshots) == (1 if phase == "open" else 2))
    enabled = stack == "shorafs-t1"
    for t in snapshots:
        require(t["enabled"] is enabled and t["slots"] == (SLOTS if enabled else 0))
        for k in ("errors", "corrupt", "eligible", "eligible_hits", "hits", "misses", "writes"):
            require(type(t[k]) is int and t[k] >= 0)
        require(t["errors"] == t["corrupt"] == 0 and t["eligible_hits"] <= t["eligible"])
    if phase == "open":
        return {}
    before, after = snapshots
    eligible = after["eligible"] - before["eligible"]
    hits = after["eligible_hits"] - before["eligible_hits"]
    require(0 <= hits <= eligible and hits <= after["hits"] - before["hits"])
    if evidence is not None:
        archive.retain_space({"tier_writes": after["writes"] - before["writes"]}, evidence)
    return {phase + "_eligible": eligible, phase + "_hits": hits}


def result(reader, name, parsed=None):
    tokens = reader.session_field("RESULT").split()
    require(tokens[0] == name and tokens[1::2] == ["MiB/s", "IOPS", "P99_ms", "max_ms", "post_ms", "time_ms"])
    values = [None if v == "None" else archive.number(float(v)) for v in tokens[2::2]]
    rate, iops, p99, maximum, sync, wall = values
    if parsed is not None:
        require(values[:4] == [round(parsed[k], 3) for k in ("MiB_s", "iops", "p99_ms", "max_ms")]
                and sync == parsed["post_sync_ms"] and wall == parsed["wall_ms"])
    else:
        require(rate == iops and rate > 0 and p99 > 0 and maximum > 0 and sync is None and wall > 0)
    return dict(warm_MiB_s=rate, warm_p99_ms=p99, warm_max_ms=maximum, warm_ms=wall)


def cold_tree(reader, sample):
    tokens = reader.session_field("COLD").split()
    audit = archive.unique([field.split("=", 1) for field in tokens])
    require(audit["algorithm"] == "shoraFS-4K-v1" and audit["result"] == "computed"
            and audit["sample_sha256"] == sample and re.fullmatch("[0-9a-f]{64}", audit["sha256_tree"]))
    data = {k: int(audit[k]) for k in COLD_FIELDS}
    require(all(n >= 0 for n in data.values()) and data["index_cache_pages"] == 65536
            # Allocation is independent of the resident cache limit.
            and 0 < data["index_used_pages"] <= METADATA_PAGES
            and data["bytes"] == data["live_bytes"] == SIZE <= data["read_bytes"]
            and data["segments"] and data["windows"] and data["payload_ms"] > 0
            and data["assembly_ms"] + data["metadata_ms"] + data["payload_ms"] <= data["elapsed_ms"])
    return dict(algorithm=audit["algorithm"], sha256_tree=audit["sha256_tree"], **data)


def collect(reader, key, *, instrumented=False):
    layout, stack, rep = key
    fs = stack.startswith("shorafs-")
    t1 = stack == "shorafs-t1"
    pool = configuration(reader, key, instrumented=instrumented)
    initial = inspect(reader, layout, stack)
    require(reader.session_field("START") == "warm")
    warm = result(reader, "warm")
    if fs:
        state = literal(reader.take("RECLAIM"))
        require(state["written"] == state["live"] == 0)
        tier(reader, stack, "open")
    stats, snapshot = reader.session_field("WARM").split("} ", 1)
    stats = literal(stats + "}")
    previous = archive.snapshot(literal(snapshot))
    require(stats["warm_bytes"] == SIZE and stats["warm_ms"] == warm["warm_ms"])
    counters = {k: stats[k] for k in ("warm_bytes", "warm_ms", "open_ms")}
    if t1:
        require(stats["tier_payload_bytes"] == SLOTS * 4096)
        counters["tier_payload_bytes"] = stats["tier_payload_bytes"]

    retained = []
    for job in matrix.jobs(*key):
        require(reader.session_field("START") == job["name"])
        record = reader.document("S6J")
        parsed, evidence = archive.measurement(record, job)
        require(parsed["fio_version"] == "fio-3.39")
        archive.delta(previous, evidence["io_before"])
        previous = evidence["io_after"]
        result(reader, job["name"], parsed)
        extended = "latency_ms" in evidence["raw"]["jobs"][0]
        if fs and job["op"] == "randread":
            counters.update(tier(reader, stack, f"tier_qd{job['qd']}", evidence if extended else None))
        if fs and extended:
            workload, payload = reader.take("SPACE").split(" ", 1)
            require(workload == job["workload"])
            archive.retain_space({"space": json.loads(payload, object_pairs_hook=archive.unique)}, evidence)
        retained.append(evidence)
        reader.count += 1

    sample = reader.session_field("SAMPLE")
    require(re.fullmatch("[0-9a-f]{64}", sample))
    if fs:
        fuse = json.loads(reader.take("FUSE"), object_pairs_hook=archive.unique)
        require(isinstance(fuse, dict) and "workers" in fuse and "stripe_capacity" in fuse)
        if not instrumented:
            require(all(fuse.get(k, 0) == 0 for k in NON_BASELINE))
            # Even zero-valued timing fields indicate an instrumented
            # mount. After normalization the extra work would be invisible.
            require("member_io" not in fuse and not any(k.startswith("request_") for k in fuse))
    if t1:
        require(reader.take("REMOVED") == "all three Optane scratch files")
    tree = cold_tree(reader, sample) if fs else dict.fromkeys(COLD_COLUMNS)
    seq = inspect(reader, layout, stack)
    require(seq >= initial)
    check = reader.document("S6V")
    require(archive.group(check) == key and check["sha256"] == sample)
    clean = archive.verification(check, key)
    metrics = clean["metrics"]
    require(all(metrics[k] == v for k, v in counters.items())
            and metrics["verify_ms"] > 0 and metrics["peak_rss_kib"] > 0)
    if fs:
        require(tree["elapsed_ms"] <= metrics["verify_ms"])
        require(all(metrics[k] == v for k, v in fuse.items() if k in archive.FUSE or k == "tier_misses"))
        require(metrics["workers"] == 4 and 0 < metrics["split_cache_bytes"] <= 64 << 20
                and metrics["split_cache_rejects"] == 0
                and metrics["staged"] == metrics["drained"] + metrics["replaced"]
                and metrics["capacity"] == metrics["stripe_capacity"] == (STAGE if t1 else 0))
    if instrumented:
        trial = reader.document("S6T")
        del trial["session"]
        require(archive.group(trial) == key and trial["sample_sha256"] == sample
                and trial["evidence"]["stats"] == fuse)
    end = reader.session_field("VERIFIED").split(" ", 5)
    require(end[::2] == ["elapsed_s", "verify_ms", "state"]
            and float(end[1]) == clean["elapsed_s"] and float(end[3]) == metrics["verify_ms"])
    state, counts = end[5].rsplit(") ", 1)
    require(literal(state + ")") == (pool, seq))
    counts = literal(counts)
    require(isinstance(counts, list) and len(counts) == 4
            and all(type(v) is int and v >= previous[i][3] for i, v in enumerate(counts)))
    details = dict(layout=layout, stack=stack, rep=rep, **warm, warm_bytes=SIZE,
                   sample_pages=256, sample_page_bytes=4096, sample_sha256=sample,
                   cold_method="tree+sample" if fs else "sample", verify_ms=metrics["verify_ms"], **tree)
    if instrumented:
        return retained, clean, details, trial
    return retained, clean, details


def read_log(path, ordinal, groups, progress, *, instrumented=False):
    reader = None
    completed = 0
    try:
        require(path.is_file())
        with (gzip.open if path.suffix == ".gz" else open)(path, "rb") as src:
            reader = Reader(src)
            while True:
                reader.stage = "GROUP"
                event = next(reader.events, None)
                if event is None:
                    break
                reader.line, kind, data = event
                if kind == "COMPLETE":
                    reader.stage = kind
                    require(data.split()[:3] == [str(completed), "verified", "groups"]
                            and next(reader.events, None) is None)
                    break
                require(kind == "GROUP")
                key, = [k for k in archive.GROUPS if data.endswith("-" + archive.clean_session(k))]
                if key in groups:
                    raise CaptureError("repeated a verified group, check log order or duplicate records")
                reader.session = data
                reader.count = 0
                try:
                    result = collect(reader, key, instrumented=instrumented)
                except Tail:
                    progress.append((key, reader.count, reader.stage))
                    break
                groups[key] = result
                completed += 1
            require(reader.session is not None)
    except CaptureError:
        raise
    except (ValueError, TypeError, KeyError, IndexError, SyntaxError, OSError, EOFError, zlib.error,
            AttributeError, RecursionError, OverflowError):
        where = f" at line {reader.line} ({reader.stage})" if reader else ""
        raise CaptureError(f"input {ordinal} failed capture checks{where}") from None


def write_table(path, columns, rows):
    with path.open("x", newline="", encoding="utf8") as f:
        writer = csv.DictWriter(f, fieldnames=columns, lineterminator="\n")
        writer.writeheader()
        writer.writerows(rows)


def capture(paths, output, *, final=False, root=ROOT):
    """Import whole sessions only. A later successful retry may supersede an unfinished tail."""
    groups, progress = {}, []
    for ordinal, path in enumerate(paths, 1):
        read_log(path, ordinal, groups, progress)
    if not groups and not progress:
        raise CaptureError("no capture groups found")
    if final and len(groups) != len(archive.GROUPS):
        raise CaptureError(f"final output needs 60 verified groups, got {len(groups)}")
    order = [k for k in archive.GROUPS if k in groups]
    if output.exists() or output.is_symlink():
        raise CaptureError("output directory must be new")
    try:
        output.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=output.parent) as work:
            jobs, checks = Path(work) / "jobs.gz", Path(work) / "checks.gz"
            archive.save_evidence(jobs, (row for k in order for row in groups[k][0]))
            archive.save_evidence(checks, (groups[k][1] for k in order))
            ready = Path(work) / "public"
            counts = archive.publish(jobs, checks, ready, archive.references(root), final=final)
            write_table(ready / "cold.csv",
                        ["layout", "stack", "rep", "warm_bytes", "warm_MiB_s", "warm_p99_ms",
                         "warm_max_ms", "warm_ms", "sample_pages", "sample_page_bytes", "sample_sha256",
                         "cold_method", "verify_ms", *COLD_COLUMNS],
                        (groups[key][2] for key in order))
            write_table(ready / "progress.csv", ["layout", "stack", "rep", "observed", "awaiting", "status"],
                        (dict(layout=k[0], stack=k[1], rep=k[2], observed=count, awaiting=stage,
                              status="superseded" if k in groups else "pending")
                         for k, count, stage in progress))
            ready.rename(output)
            return counts
    except (OSError, EOFError, ValueError, TypeError, KeyError, csv.Error, zlib.error):
        raise CaptureError("archive or reference validation failed") from None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("logs", nargs="+", type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--final", action="store_true")
    try:
        args = parser.parse_args()
        jobs, groups = capture(args.logs, args.output, final=args.final)
    except CaptureError as exc:
        parser.error(str(exc))
    print(f"{'final' if args.final else 'provisional'} {jobs}/336 jobs, {groups}/60 verified groups")


if __name__ == "__main__":
    main()
