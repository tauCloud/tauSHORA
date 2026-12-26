"""Plan S6 workloads and validate fio JSON offline. Never opens the test target."""

import argparse
import csv
import json
import math
import os
import re
import sys
import tarfile
from itertools import product
from pathlib import Path
from statistics import median

MIB = 1 << 20
LAYOUTS = {"raid0": 4, "raid10": 2, "raid5": 3, "raid6": 2}
STACKS = ("shorafs-t1", "shorafs-hdd", "xfs", "btrfs", "raw")
ROUNDS = (1, 2, 3)
WORKLOADS = {
    "seq-write": ("write", 16),
    "seq-read": ("read", 16),
    "randread-qd1": ("randread", 1),
    "randwrite-qd1": ("randwrite", 1),
    "randread-qd32": ("randread", 32),
    "randwrite-qd32": ("randwrite", 32),
}
TARGETS = {"raid0": (800, 800), "raid10": (700, 400),
           "raid5": (650, 550), "raid6": (450, 400)}
FILESYSTEMS = ("ext4", "xfs")
ZONE = 256 * MIB


def _require(ok, message):
    if not ok:
        raise ValueError(message)


def jobs(layout, stack, rep, *, smoke=False, raw_zone_bytes=ZONE):
    """One ordered run on a single file or a freshly prepared raw export."""
    _require(layout in LAYOUTS and stack in STACKS, "unknown layout or stack")
    _require(type(rep) is int and rep in ROUNDS and type(smoke) is bool, "bad round or profile")
    _require(type(raw_zone_bytes) is int and raw_zone_bytes >= MIB
             and not raw_zone_bytes & (raw_zone_bytes - 1)
             and (smoke or raw_zone_bytes == ZONE), "invalid member zone length")
    out = []
    for workload, (op, qd) in WORKLOADS.items():
        if stack == "raw" and op == "randwrite":
            continue
        name = f"{layout}-{stack}-{rep}-{workload}"
        if smoke:
            name = "smoke-" + name
        random = op.startswith("rand")
        options = dict(rw=op, bs="4k" if random else "1M", ioengine="libaio",
                       direct="1", iodepth=str(qd), numjobs="1", size="32M" if smoke else "32G",
                       randrepeat="1", randseed="47011", lat_percentiles="1",
                       percentile_list="50:95:99:99.9")
        if op == "write":
            options.update(end_fsync="1", fallocate="none")
        if op != "write" or stack == "raw":
            options.update(allow_file_create="0")
        if random:
            options.update(time_based="1", runtime="2" if smoke else "60",
                           ramp_time="1" if smoke else "10")
        if stack == "raw":
            # fio's range covers whole logical zones. Only written sectors are readable.
            width = LAYOUTS[layout]
            data_mib = width * raw_zone_bytes // MIB
            span_mib = (1 << (width - 1).bit_length()) * raw_zone_bytes // MIB
            zones = math.ceil((32 if smoke else 32768) / data_mib)
            if not random:
                options.update(io_size=options["size"])
            options.update(size=f"{zones * span_mib}M", offset="0", zonemode="zbd",
                           max_open_zones="8", read_beyond_wp="0")
        out.append(dict(name=name, layout=layout, stack=stack, rep=rep, workload=workload,
                        op=op, qd=qd, smoke=smoke, raw_zone_bytes=raw_zone_bytes, options=options))
    return out


def matrix(*, smoke=False, stacks=STACKS, layouts=LAYOUTS, raw_zone_bytes=ZONE):
    stacks, layouts = tuple(stacks), tuple(layouts)
    _require(stacks and layouts and len(set(stacks)) == len(stacks)
             and len(set(layouts)) == len(layouts), "empty or repeated selection")
    return [job for layout, stack, rep in product(layouts, stacks, ROUNDS)
            for job in jobs(layout, stack, rep, smoke=smoke, raw_zone_bytes=raw_zone_bytes)]


def _validate_job(job):
    _require(job in jobs(job["layout"], job["stack"], job["rep"], smoke=job["smoke"],
                         raw_zone_bytes=job["raw_zone_bytes"]), "invalid or modified job")


def fio_args(job, filename, output):
    """Generate an argv for an external runner. Bind exactly one target."""
    _validate_job(job)
    filename, output = os.fspath(filename), os.fspath(output)
    _require(filename and output and filename != output and ":" not in filename
             and not any(c in filename + output for c in "\n\r\0"), "invalid fio path")
    return ["fio", "--eta=never", "--output-format=json", f"--output={output}",
            *(["--readonly"] if job["op"].endswith("read") else []),
            f'--name={job["name"]}', f"--filename={filename}",
            *(f"--{key}={val}" for key, val in job["options"].items())]


DEPTHS = {"1": 1, "2": 2, "4": 4, "8": 8, "16": 16, "32": 32, ">=64": 64}
PERCENTILES = {"p50_ms": 50, "p95_ms": 95, "p99_ms": 99, "p999_ms": 99.9}
METRICS = ("runtime_ms", "ios", "io_bytes", "MiB_s", "iops", "mean_ms", *PERCENTILES,
           "max_ms", "qd_pct", "effective_qd", "latency_ios", "sync_ios")
TIMINGS = ("wall_ms", "post_sync_ms")
IDENTITY = ("name", "layout", "stack", "rep", "workload", "op", "qd", "smoke", "raw_zone_bytes")


def _number(value, field, *, positive=True):
    _require(type(value) in (int, float) and math.isfinite(value)
             and (value > 0 if positive else value >= 0), f"invalid {field}")
    return value


def _count(value, field):
    _require(type(value) is int and value >= 0, f"invalid {field}")
    return value


def _validate_row(row, job):
    for key in IDENTITY:
        _require(type(row[key]) is type(job[key]) and row[key] == job[key], f"wrong {key}")
    _require(re.fullmatch(r"fio-3\.\d+(?:[.-][A-Za-z0-9.-]+)?", row["fio_version"]),
             "unsupported fio version")
    _require(row["end_fsync"] is (job["op"] == "write"), "wrong end_fsync")
    for key in METRICS:
        _number(row[key], key, positive=key not in ("qd_pct", "sync_ios"))
    for key in TIMINGS:
        if row[key] is not None:
            _number(row[key], key, positive=key == "wall_ms")
    _require(row["qd_pct"] <= 100 and row["effective_qd"] <= job["qd"] + 1e-6,
             "invalid observed depth")
    pct = [row[key] for key in PERCENTILES]
    # fio percentiles are histogram bin midpoints, max is an exact observation.
    _require(pct == sorted(pct) and pct[-1] <= row["max_ms"] * 1.01 + 1e-6
             and row["mean_ms"] <= row["max_ms"], "inconsistent latency")
    _count(row["sync_ios"], "sync_ios")
    runtime = _count(row["runtime_ms"], "runtime")
    ios = _count(row["ios"], "ios")
    size = _count(row["io_bytes"], "io_bytes")
    latency_ios = _count(row["latency_ios"], "latency count")
    if job["op"].startswith("rand"):
        # Up to one queue was submitted before the ramp ended.
        _require(runtime >= int(job["options"]["runtime"]) * 1000, "short timed sample")
        _require(size % 4096 == 0 and ios <= latency_ios <= size // 4096 <= ios + job["qd"],
                 "invalid random byte count")
    else:
        _require(size == (32 * MIB if job["smoke"] else 32 << 30) and latency_ios == ios and ios * MIB == size,
                 "short or extra sequential payload")
    _require(math.isclose(row["iops"], ios * 1000 / runtime, abs_tol=1e-5)
             and math.isclose(row["MiB_s"], size * 1000 / runtime / MIB, abs_tol=1e-6),
             "inconsistent fio rate")


def parse(job, raw, *, wall_ms=None, post_sync_ms=None):
    """Validate a single JSON document and discard host, path and disk identities."""
    _validate_job(job)
    return _parse_payload(job, raw, wall_ms, post_sync_ms)


def _parse_payload(job, raw, wall_ms=None, post_sync_ms=None):
    try:
        sample, = raw["jobs"]
        _require(sample["jobname"] == job["name"] and _count(sample["error"], "error") == 0,
                 "wrong job or fio error")
        options = {**raw.get("global options", {}), **sample["job options"]}
        options.pop("filename", None)
        _require(options.pop("name", job["name"]) == job["name"] and options == job["options"],
                 "unexpected fio options")
        direction = job["op"].removeprefix("rand")
        for key in ("read", "write", "trim"):
            d = sample[key]
            for k in ("short_ios", "drop_ios"):
                _require(_count(d[k], k) == 0, "short or dropped I/O")
            if key != direction:
                for k in ("io_bytes", "total_ios"):
                    _require(_count(d[k], k) == 0, "unexpected direction")
        stat = sample[direction]
        size = _count(stat["io_bytes"], "bytes")
        runtime = _count(stat["runtime"], "runtime")
        _require(runtime and abs(_count(stat["bw_bytes"], "bandwidth") - size * 1000 / runtime) <= 1,
                 "inconsistent bandwidth")
        lat = stat["lat_ns"]
        _require(_count(lat["N"], "latency count") == stat["clat_ns"]["N"],
                 "inconsistent latency sample count")
        depth = sample["iodepth_level"]
        _require(set(depth) == set(DEPTHS), "incomplete depth histogram")
        for k, bucket in DEPTHS.items():
            _require(_number(depth[k], "depth", positive=False) <= 100
                     and (bucket <= job["qd"] or depth[k] == 0), "impossible I/O depth")
        # Nonzero low-frequency buckets round up to 0.1% in fio JSON.
        total = sum(depth.values())
        _require(99.99 <= total <= 100.61, "invalid depth histogram total")
        row = {key: job[key] for key in IDENTITY}
        row.update(fio_version=raw["fio version"], runtime_ms=runtime, ios=stat["total_ios"],
                   io_bytes=size, MiB_s=size * 1000 / runtime / MIB, iops=stat["iops"],
                   mean_ms=_number(lat["mean"], "mean") / 1e6,
                   max_ms=_number(lat["max"], "maximum") / 1e6,
                   qd_pct=depth[str(job["qd"])],
                   effective_qd=sum(depth[k] * v for k, v in DEPTHS.items()) / total,
                   end_fsync=job["op"] == "write", sync_ios=sample["sync"]["total_ios"],
                   latency_ios=lat["N"],
                   wall_ms=wall_ms, post_sync_ms=post_sync_ms)
        for key, p in PERCENTILES.items():
            row[key] = _number(lat["percentile"][f"{p:.6f}"], key) / 1e6
        _validate_row(row, job)
        return row
    except (KeyError, TypeError, AttributeError, OverflowError) as exc:
        raise ValueError("missing or malformed fio metric") from exc


def _aggregate(runs):
    stats = {"rounds": len(runs)}
    for field in METRICS + TIMINGS:
        values = [run[field] for run in runs if run[field] is not None]
        _require(not values or len(values) == len(runs), f"incomplete {field}")
        for label, fn in (("min", min), ("median", median), ("max", max)):
            stats[f"{label}_{field}"] = fn(values) if values else None
    return stats


def summarize(rows, *, smoke=False, stacks=STACKS, layouts=LAYOUTS, raw_zone_bytes=ZONE):
    """Reject duplicates, mixed versions, partial and unrelated runs even on subsets."""
    expected = {job["name"]: job for job in matrix(smoke=smoke, stacks=stacks, layouts=layouts,
                                                   raw_zone_bytes=raw_zone_bytes)}
    grouped = {}
    versions = set()
    try:
        for row in rows:
            job = expected.pop(row["name"])
            _validate_row(row, job)
            versions.add(row["fio_version"])
            key = tuple(job[k] for k in ("layout", "stack", "workload"))
            grouped.setdefault(key, []).append(row)
    except (TypeError, KeyError, OverflowError) as exc:
        raise ValueError("duplicate, unexpected or malformed result") from exc
    if expected:
        raise ValueError(f"missing {len(expected)} jobs including {next(iter(expected))}")
    _require(len(versions) == 1, "mixed fio versions")
    out = []
    for (layout, stack, workload), runs in grouped.items():
        first = runs[0]
        out.append(dict(layout=layout, stack=stack, workload=workload, op=first["op"],
                        qd=first["qd"], smoke=smoke, raw_zone_bytes=raw_zone_bytes,
                        fio_version=first["fio_version"], end_fsync=first["end_fsync"],
                        **_aggregate(runs)))
    return out


def _historical_jobs(s15):
    for layout, fs, rep in product(LAYOUTS, FILESYSTEMS, ROUNDS if s15 else [1]):
        for job in jobs(layout, "xfs", rep):
            workload = job["workload"]
            if s15:
                suffix = workload.removeprefix("seq-")
                name = f"{layout}-dm-{fs}-{rep}-{suffix}"
                member = f"controls/cache/results/{name}.json"
                job["name"] = name + "-FILE"
                if workload.startswith("seq-"):
                    job["options"].update(io_size="32G", allow_file_create="0", fallocate="none")
            else:
                member = f"{layout}-{fs}/{workload}.json"
                job["name"] = workload
            job["stack"] = "dm-" + fs
            yield member, (layout, fs, workload, rep), job


def _control_table(path, s15):
    table = {}
    with Path(path).open(newline="", encoding="utf-8") as f:
        reader = csv.DictReader(f)
        fields = reader.fieldnames
        _require(fields and len(fields) == len(set(fields)), "empty or ambiguous control CSV")
        for row in reader:
            _require(None not in row and None not in row.values(), "ragged control CSV")
            if s15:
                _require(row["dm_cache"] in ("on", "off"), "unknown cache state")
                if row["dm_cache"] == "off":
                    continue
                layout, rep = row["layout"], int(row["rep"])
                workload, = [w for w, pair in WORKLOADS.items() if pair == (row["op"], int(row["qd"]))]
            else:
                layout, rep, workload = "raid" + row["raid"], 1, row["workload"]
            key = layout, row["fs"], workload, rep
            _require(key not in table and int(row["qd"]) == WORKLOADS[workload][1],
                     "duplicate or inconsistent control")
            table[key] = row
    return table


def _cross_check(row, record, s15):
    # The two historical CSV writers rounded differently. Validate against the
    # published precision, then calculate every reference from the raw JSON.
    fields = ("MiB_s", "iops", "mean_ms", *PERCENTILES)
    if s15:
        fields += ("max_ms", "runtime_ms", "ios")
    aliases = {} if s15 else {"MiB_s": "mib_s", "mean_ms": "avg_ms"}
    for field in fields:
        digits = 6 if s15 else {"MiB_s": 3, "iops": 2}.get(field, 4)
        tolerance = 0.5 * 10 ** -digits + (1 / MIB if field == "MiB_s" else 1e-10)
        _require(abs(float(record[aliases.get(field, field)]) - row[field]) <= tolerance,
                 f"control CSV disagrees with fio JSON on {field}")


def baseline(path, archive, *, s15=False):
    """Cross-check the single-run November or three-run December cached controls."""
    expected = {member: (key, job) for member, key, job in _historical_jobs(s15)}
    grouped = {}
    try:
        table = _control_table(path, s15)
        _require(set(table) == {key for key, _ in expected.values()}, "incomplete control CSV")
        with tarfile.open(archive, "r|gz") as tar:
            for member in tar:
                if not member.name.endswith(".json") or (
                        s15 and not member.name.startswith("controls/cache/results/")):
                    continue
                _require(member.isfile() and member.size <= 1 << 20, "invalid control file")
                key, job = expected.pop(member.name)
                with tar.extractfile(member) as src:
                    row = _parse_payload(job, json.load(src))
                _require(row["fio_version"] == "fio-3.39", "unexpected historical fio version")
                _cross_check(row, table[key], s15)
                grouped.setdefault(key[:3], []).append(row)
    except (tarfile.TarError, EOFError, KeyError, TypeError) as exc:
        raise ValueError("malformed, duplicate or unexpected control") from exc
    _require(not expected, "missing historical fio jobs")
    return [dict(source="s15-2026-12-19" if s15 else "original-2026-11-27",
                 layout=layout, fs=fs, workload=workload, qd=WORKLOADS[workload][1],
                 fio_version="fio-3.39", **_aggregate(runs))
            for (layout, fs, workload), runs in sorted(grouped.items())]


def reference_cells(controls):
    """Select the strongest rate and the best p99 independently for each pair."""
    cells = {}
    sources = set()
    for row in controls:
        key = row["layout"], row["workload"], row["fs"]
        _require(key not in cells and row["fio_version"] == "fio-3.39"
                 and row["rounds"] == {"s15-2026-12-19": 3, "original-2026-11-27": 1}.get(row["source"])
                 and row["qd"] == WORKLOADS[row["workload"]][1], "invalid control cell")
        cells[key] = row
        sources.add(row["source"])
    _require(len(sources) == 1 and set(cells) == set(product(LAYOUTS, WORKLOADS, FILESYSTEMS)),
             "incomplete or mixed reference")
    result = []
    for layout, workload in product(LAYOUTS, WORKLOADS):
        pair = [cells[layout, workload, fs] for fs in FILESYSTEMS]
        metric = "MiB_s" if workload.startswith("seq-") else "iops"
        fast = max(pair, key=lambda row: _number(row["median_" + metric], metric))
        low = min(pair, key=lambda row: _number(row["median_p99_ms"], "p99"))
        result.append(dict(layout=layout, workload=workload, qd=fast["qd"],
                           source=fast["source"], reference_rounds=fast["rounds"],
                           metric=metric, rate_fs=fast["fs"], reference_rate=fast["median_" + metric],
                           rate_qd_pct=fast["median_qd_pct"], p99_fs=low["fs"],
                           reference_p99_ms=low["median_p99_ms"], p99_qd_pct=low["median_qd_pct"]))
    return result


def comparison_scope(stack, workload):
    if stack == "shorafs-t1":
        return "primary"
    if stack in ("xfs", "btrfs") and workload.startswith("seq-"):
        return "filesystem"
    return "context"


def compare(summary, controls):
    """Report per-cell differences. Hardware and preconditioning need separate evidence."""
    refs = {(r["layout"], r["workload"]): r for r in reference_cells(controls)}
    out = []
    seen = set()
    for item in summary:
        _require(item["smoke"] is False and item["rounds"] == 3, "not a full-size three-run cell")
        layout, workload, stack = item["layout"], item["workload"], item["stack"]
        ref = refs[layout, workload]
        key = layout, stack, workload
        _require(item["qd"] == ref["qd"] and key not in seen, "duplicate or wrong queue depth")
        seen.add(key)
        rate = _number(item["median_" + ref["metric"]], "rate")
        p99 = _number(item["median_p99_ms"], "p99")
        t1 = stack == "shorafs-t1"
        seq = workload.startswith("seq-")
        scope = comparison_scope(stack, workload)
        rate_ok = rate >= ref["reference_rate"] if workload == "randread-qd1" else rate > ref["reference_rate"]
        p99_ok = p99 <= ref["reference_p99_ms"]
        target = None
        if t1 and seq:
            target = TARGETS[layout][0 if workload == "seq-read" else 1]
        if t1 and workload.startswith("randwrite"):
            target = ref["reference_rate"] * 10
        out.append(dict(**ref, stack=stack, scope=scope, fio_version=item["fio_version"],
                        same_fio=item["fio_version"] == "fio-3.39", qd_pct=item["median_qd_pct"],
                        rate=rate, rate_ratio=rate / ref["reference_rate"], rate_ok=rate_ok,
                        p99_ms=p99, p99_ratio=p99 / ref["reference_p99_ms"], p99_ok=p99_ok,
                        aspirational_rate=target, aspirational_met=rate >= target if target else None))
    _require(seen, "empty comparison")
    for layout, stack in {(k[0], k[1]) for k in seen}:
        _require({w for l, s, w in seen if (l, s) == (layout, stack)}
                 == {job["workload"] for job in jobs(layout, stack, 1)}, "incomplete comparison")
    return out


def _input(path, selection):
    if path.is_dir():
        for job in matrix(**selection):
            yield parse(job, json.loads((path / (job["name"] + ".json")).read_text()))
    else:
        with path.open(encoding="utf-8") as src:
            for line in src:
                yield json.loads(line)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=("plan", "summary", "controls", "compare"))
    parser.add_argument("--input", type=Path, help="directory of NAME.json files or parsed JSONL")
    parser.add_argument("--stack", choices=STACKS, action="append")
    parser.add_argument("--layout", choices=LAYOUTS, action="append")
    parser.add_argument("--smoke", action="store_true")
    parser.add_argument("--raw-zone-mib", type=int, default=256)
    parser.add_argument("--csv", type=Path, help="historical dm-zoned control table")
    parser.add_argument("--archive", type=Path, help="matching historical fio .tar.gz")
    parser.add_argument("--s15", action="store_true", help="use the 2026-12-19 three-round controls")
    args = parser.parse_args()
    selection = dict(smoke=args.smoke, stacks=args.stack or STACKS, layouts=args.layout or LAYOUTS,
                     raw_zone_bytes=args.raw_zone_mib * MIB)
    try:
        if args.command == "plan":
            for job in matrix(**selection):
                print(json.dumps(job))
            return
        if args.command in ("controls", "compare"):
            _require(args.csv and args.archive, "supply --csv and --archive")
            controls = baseline(args.csv, args.archive, s15=args.s15)
        if args.command == "controls":
            data = reference_cells(controls)
        else:
            _require(args.input, "supply --input")
            data = summarize(_input(args.input, selection), **selection)
            if args.command == "compare":
                data = compare(data, controls)
    except (OSError, ValueError, KeyError, TypeError, csv.Error) as exc:
        parser.error(str(exc))
    writer = csv.DictWriter(sys.stdout, fieldnames=list(data[0]), lineterminator="\n")
    writer.writeheader()
    writer.writerows(data)


if __name__ == "__main__":
    main()
