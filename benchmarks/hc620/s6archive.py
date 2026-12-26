"""Offline S6 HC620 archive. Read two JSONL streams, validate and publish sanitized evidence."""

import argparse
import csv
import gzip
import json
import math
import re
from pathlib import Path
from statistics import median

import s6matrix as s

JOBS = {job["name"]: job for job in s.matrix()}
GROUPS = [(layout, stack, rep) for layout in s.LAYOUTS for stack in s.STACKS for rep in s.ROUNDS]
FIELDS = ("read_ios", "read_sectors", "write_ios", "write_sectors")
COUNTERS = tuple(f"{medium}_{field}" for medium in ("hdd", "optane") for field in FIELDS)
RATIOS = ("hdd_interval_write_ratio", "optane_interval_write_ratio")
FUSE = """workers read_ahead_bytes read_ahead_hits read_ahead_fills read_ahead_served read_ahead_peak
read_ahead_fallbacks gc_reads gc_extents gc_dense_turns gc_paced_turns gc_stream_turns
gc_spare_writes dirty peak staged replaced bypass dirty_hits drained runs proactive pressure
failures filled bypass_overwrites packed_runs packed_ranges stripe_staged_bytes
stripe_bypass_bytes stripe_stage_errors stripe_stage_busy stripe_stage_corrupt
stripe_pressure_drains stripe_timed_drains stripe_stage_reads stripe_stage_writes
stripe_stage_used_bytes stripe_stage_peak_bytes pipelined budget_waits checkpoints
checkpoint_max_ns slot_reads slot_writes proactive_bytes threshold cost_ns_per_mib paced
fast_replacements gc_early_slices gc_partial_slices gc_loans gc_partial_loans gc_borrowed_bytes
gc_sync_blocking gc_blocking_request gc_blocking_free gc_blocking_tail gc_blocking_moved gc_slices
gc_assists gc_yields gc_slice_max_us gc_blocking gc_blocking_max_us gc_read_us gc_publish_us
capacity resets relocated overwrite_calls overwrite_batches overwrite_bytes gc_move_us
gc_barrier_us gc_reset_us gc_publications append_calls append_batches append_bytes syncs drain_ns
barrier_ns max_drain_ns max_barrier_ns tier_hits tier_writes tier_errors tier_corrupt stripe_capacity
split_cache_bytes split_cache_hits split_cache_misses split_cache_rejects
tier_qd1_eligible tier_qd1_hits tier_qd32_eligible tier_qd32_hits""".split()
EXTRAS = "tier_misses tier_payload_bytes open_ms peak_rss_kib verify_ms warm_bytes warm_ms".split()


def require(ok, reason):
    if not ok:
        raise ValueError(reason)


def number(value, *, positive=False):
    require(type(value) in (int, float) and math.isfinite(value)
            and (value > 0 if positive else value >= 0), "invalid metric")
    return value


def unique(pairs):
    out = dict(pairs)
    require(len(out) == len(pairs), "duplicate JSON field")
    return out


def records(path):
    with (gzip.open if path.suffix == ".gz" else open)(path, "rt", encoding="utf8") as stream:
        for line in stream:
            obj = json.loads(line, object_pairs_hook=unique)
            require(isinstance(obj, dict), "expected JSON object")
            yield obj


def group(record):
    key = record["layout"], record["stack"], record["rep"]
    require(type(key[2]) is int and key in GROUPS, "invalid group")
    return key


def clean_session(key):
    return "-".join(map(str, key))


def phase_stat(stat):
    """Whitelist one latency phase. fio can omit one or both percentile maps."""
    count, mean, maximum = stat["N"], stat["mean"], stat["max"]
    require(type(count) is int and count > 0 and type(maximum) is int and maximum >= 0
            and number(mean) <= maximum, "invalid phase statistics")
    kept = dict(N=count, mean=mean, max=maximum)
    percentiles = stat.get("percentile", {})
    require(isinstance(percentiles, dict), "invalid phase percentiles")
    if "99.000000" in percentiles:
        p99 = percentiles["99.000000"]
        require(number(p99) <= maximum * 1.01 + 1, "invalid phase percentile")
        kept["percentile"] = {"99.000000": p99}
    return kept


def retain_phases(rec, stat, item, kept, job):
    if "slat_ns" not in stat and "latency_ms" not in rec and "mean" not in stat["clat_ns"]:
        return  # Old public evidence contains only clat_ns.N.
    require("slat_ns" in stat and ">=2000" in rec.get("latency_ms", {}), "incomplete phase data")
    slat, clat = (phase_stat(stat[k]) for k in ("slat_ns", "clat_ns"))
    lat = kept["lat_ns"]
    n, m = lat["N"], slat["N"]
    window = job["qd"] if job["op"].startswith("rand") else 0
    require(clat["N"] == n and stat["total_ios"] <= m <= stat["total_ios"] + window,
            "inconsistent phase counts")
    require(max(slat["max"], clat["max"]) <= lat["max"] and clat["mean"] <= lat["mean"],
            "phase latency exceeds total")
    total_p99 = lat["percentile"]["99.000000"]
    for phase in (slat, clat):
        if phase["N"] == n and "percentile" in phase:
            require(phase["percentile"]["99.000000"] <= total_p99, "phase percentile exceeds total")
    # Counts can straddle the ramp boundary. Only equal populations can be
    # compared by adding means. Scale the rounding tolerance in nanoseconds.
    if m == n:
        require(lat["max"] <= slat["max"] + clat["max"]
                and math.isclose(slat["mean"] + clat["mean"], lat["mean"], abs_tol=.001),
                "inconsistent component latency")
    else:
        gap = (lat["mean"] - clat["mean"]) * n - slat["mean"] * m
        require(-window * slat["max"] - .001 * n <= gap <= window * lat["max"] + .001 * n,
                "phase totals exceed ramp allowance")
    pct = number(rec["latency_ms"][">=2000"])
    require(pct <= 100 and (pct == 0 or lat["max"] >= 2_000_000_000)
            and (pct > 0 or clat["max"] <= 2_001_000_000), "invalid latency bucket")
    item["latency_ms"] = {">=2000": pct}
    kept.update(slat_ns=slat, clat_ns=clat)
    if "iops_min" in stat or "iops_max" in stat:
        low, high = stat["iops_min"], stat["iops_max"]
        require(type(low) is type(high) is int and 0 <= low <= high, "invalid sampled IOPS")
        kept.update(iops_min=low, iops_max=high)


def retain_space(source, evidence):
    job = evidence["job"]
    fs = job["stack"].startswith("shorafs-")
    if "space" in source:
        page = source["space"]
        live, written = page["live"], page["written"]
        capacity = 130 * s.LAYOUTS[job["layout"]] * s.ZONE
        require(fs and type(live) is type(written) is int and live == (32 << 30) <= written <= capacity
                and written % 4096 == 0, "invalid space usage")
        evidence["space"] = dict(live=live, written=written)
    if "tier_writes" in source:
        writes = source["tier_writes"]
        require(fs and job["op"] == "randread" and type(writes) is int and writes >= 0
                and (job["stack"] == "shorafs-t1" or writes == 0), "invalid tier writes")
        evidence["tier_writes"] = writes


def tail_rows(raw, verified, completed):
    """Only verified groups enter the public phase table. Legacy replays stay byte-identical."""
    rows = []
    for key in GROUPS:
        if key not in completed:
            continue
        layout, stack, rep = key
        fs = stack.startswith("shorafs-")
        metrics = verified[key]["metrics"]
        writes = 0
        extended = False
        for job in s.jobs(*key):
            evidence = raw[job["name"]]
            rec, = evidence["raw"]["jobs"]
            if "latency_ms" not in rec:
                require("space" not in evidence and "tier_writes" not in evidence, "missing phase data")
                continue
            extended = True
            stat = rec[job["op"].removeprefix("rand")]
            randread = fs and job["op"] == "randread"
            require(fs == ("space" in evidence) and randread == ("tier_writes" in evidence),
                    "missing or misplaced phase counters")
            writes += evidence.get("tier_writes", 0)
            row = dict(name=job["name"], layout=layout, stack=stack, rep=rep, workload=job["workload"],
                       qd=job["qd"], ios=stat["total_ios"])
            for phase in ("slat", "clat", "lat"):
                data = stat[phase + "_ns"]
                p99 = data.get("percentile", {}).get("99.000000")
                row[phase + "_n"] = data["N"]
                row[phase + "_mean_ms"] = data["mean"] / 1e6
                row[phase + "_p99_ms"] = p99 / 1e6 if p99 is not None else None
                row[phase + "_max_ms"] = data["max"] / 1e6
            prefix = f"tier_qd{job['qd']}_"
            space = evidence.get("space", {})
            row.update(latency_ge_2000_ms_pct=rec["latency_ms"][">=2000"],
                       iops_min=stat.get("iops_min"), iops_max=stat.get("iops_max"),
                       live_bytes=space.get("live"), written_bytes=space.get("written"),
                       tier_eligible=metrics.get(prefix + "eligible") if randread else None,
                       tier_hits=metrics.get(prefix + "hits") if randread else None,
                       tier_writes=evidence.get("tier_writes"))
            rows.append(row)
        if extended and fs:
            require("tier_writes" in metrics and writes <= metrics["tier_writes"],
                    "phase writes exceed mount total")
    require(not rows or len(rows) == sum(len(s.jobs(*k)) for k in completed), "mixed phase coverage")
    return rows


def retain(raw, job):
    """Rebuild a minimum replayable fio document. Never copy arbitrary paths or disk_util."""
    rec, = raw["jobs"]
    require(re.fullmatch(r"fio-3\.\d+", raw["fio version"]), "unexpected fio version")
    item = {"jobname": job["name"], "error": 0, "job options": job["options"],
            "iodepth_level": rec["iodepth_level"], "sync": {"total_ios": rec["sync"]["total_ios"]}}
    for direction in ("read", "write", "trim"):
        stat = rec[direction]
        kept = {k: stat[k] for k in ("total_ios", "io_bytes", "drop_ios", "short_ios")}
        if direction == job["op"].removeprefix("rand"):
            kept.update({k: stat[k] for k in ("runtime", "iops", "bw_bytes")})
            lat = stat["lat_ns"]
            pct = {f"{p:.6f}": lat["percentile"][f"{p:.6f}"] for p in s.PERCENTILES.values()}
            kept["lat_ns"] = dict(N=lat["N"], mean=lat["mean"], max=lat["max"], percentile=pct)
            kept["clat_ns"] = {"N": stat["clat_ns"]["N"]}
            retain_phases(rec, stat, item, kept, job)
        item[direction] = kept
    return {"fio version": raw["fio version"], "jobs": [item]}


def snapshot(value):
    require(isinstance(value, list) and len(value) == 5, "expected five disk snapshots")
    for row in value:
        require(isinstance(row, list) and len(row) == 4
                and all(type(c) is int and 0 <= c < 1 << 64 for c in row), "invalid disk counters")
    return value


def delta(before, after):
    increments = [[b - a for a, b in zip(x, y)] for x, y in zip(before, after)]
    require(all(c >= 0 for row in increments for c in row), "disk counter decreased")
    return [sum(col) for col in zip(*increments[:4])] + increments[-1]


def measurement(record, job):
    require(record["job"] == job and type(record["job"]["smoke"]) is bool
            and type(record["job"]["qd"]) is int, "unexpected job specification")
    wall = number(record["wall_ms"], positive=True)
    sync = record["post_sync_ms"]
    require((sync is not None) == (job["op"] == "randwrite"), "unexpected post-sync coverage")
    if sync is not None:
        number(sync)
    before = snapshot(record["io_before"])
    after = snapshot(record["io_after"])
    result = s.parse(job, record["raw"], wall_ms=wall, post_sync_ms=sync)
    # The process interval covers the ramp and the measured interval. fio
    # reports directional runtime rounded to whole milliseconds.
    ramp_ms = 1000 * int(job["options"].get("ramp_time", 0))
    require(wall + 1 >= result["runtime_ms"] + ramp_ms, "fio time exceeds process interval")
    # A completion can include time before the ramp ended. Bound it by
    # the whole process, with the same 1 ms slack as the duration check.
    # The matrix uses one fio job. At most QD request lifetimes overlap.
    total_ms = result["mean_ms"] * result["latency_ios"]
    require(result["max_ms"] <= wall + 1 and result["max_ms"] <= total_ms + 1
            and total_ms <= (wall + 1) * job["qd"], "impossible fio latency for process interval")
    kept = retain(record["raw"], job)
    require(s.parse(job, kept, wall_ms=wall, post_sync_ms=sync) == result, "redaction changed result")
    result.update(zip(COUNTERS, delta(before, after)))
    for medium, field in zip(("hdd", "optane"), RATIOS):
        written = result[medium + "_write_sectors"] * 512
        result[field] = written / result["io_bytes"] if job["op"].endswith("write") else None
    evidence = dict(job=job, raw=kept, session=clean_session(group(job)), wall_ms=wall,
                    post_sync_ms=sync, io_before=before, io_after=after)
    retain_space(record, evidence)
    return result, evidence


def verification(record, key):
    layout, stack, rep = key
    require(record["verified"] is True and re.fullmatch("[a-fA-F0-9]{64}", record["sha256"]),
            "missing remount verification")
    metrics = record["metrics"]
    require(isinstance(metrics, dict), "missing metrics")
    known = {}
    for field in FUSE + EXTRAS:
        if field not in metrics:
            continue
        if field in FUSE:
            require(stack.startswith("shorafs-") and type(metrics[field]) is int, "unexpected FUSE metric")
        known[field] = number(metrics[field])
    if stack.startswith("shorafs-"):
        for k in ("dirty", "failures", "stripe_stage_errors", "stripe_stage_corrupt",
                  "stripe_stage_used_bytes", "tier_errors", "tier_corrupt"):
            require(known.get(k) == 0, f"missing or nonzero {k}")
        for qd in (1, 32):
            eligible = known.get(f"tier_qd{qd}_eligible")
            hits = known.get(f"tier_qd{qd}_hits")
            require((eligible is None and hits is None) or
                    (eligible is not None and hits is not None and hits <= eligible),
                    "inconsistent phase counters")
        if "tier_hits" in known:
            require(sum(known.get(f"tier_qd{qd}_hits", 0) for qd in (1, 32)) <= known["tier_hits"],
                    "random-read hits exceed mount total")
        if stack == "shorafs-t1":
            # A fully aligned workload can bypass an enabled stripe stage throughout.
            # Older daemons attest to actual traffic without reporting the configured limit.
            stripe = known.get("stripe_staged_bytes")
            active = stripe is not None and (stripe > 0 or (known.get("stripe_capacity", 0) > 0
                                                             and known.get("stripe_bypass_bytes", 0) > 0))
            require(known.get("capacity", 0) > 0 and known.get("staged", 0) > 0
                    and active and known.get("stripe_capacity", 1) > 0 and known.get("tier_payload_bytes", 0) > 0,
                    "inactive T1 configuration")
        else:
            for k in ("staged", "capacity", "stripe_staged_bytes", "tier_hits", "tier_writes"):
                require(known.get(k) == 0, "cache activity in HDD-only run")
            for k in ("stripe_capacity", "tier_payload_bytes", "tier_misses", "tier_qd1_eligible", "tier_qd32_eligible"):
                require(known.get(k, 0) == 0, "external cache in HDD-only run")
    return dict(session=clean_session(key), layout=layout, stack=stack, rep=rep,
                sha256=record["sha256"].lower(), verified=True, metrics=known,
                elapsed_s=number(record["elapsed_s"], positive=True))


def ingest(jobs, checks, *, final=False):
    identities, sessions, previous, raw, rows, verified = {}, {}, {}, {}, {}, {}

    def bind(record, key):
        session = record["session"]
        require(type(session) is str and session.strip(), "empty session")
        require(identities.setdefault(session, key) == key and sessions.setdefault(key, session) == session,
                "session mismatch")

    for phase, path in (("jobs", jobs), ("checks", checks)):
        n = 0
        try:
            for record in records(path):
                n += 1
                if phase == "checks":
                    key = group(record)
                    bind(record, key)
                    require(key not in verified, "duplicate remount check")
                    verified[key] = verification(record, key)
                    continue
                key = group(record["job"])
                bind(record, key)
                name = record["job"]["name"]
                require(name in JOBS and name not in rows, "duplicate or unrecognized measurement")
                job = JOBS[name]
                rows[name], raw[name] = measurement(record, job)
                index = list(s.WORKLOADS).index(job["workload"])
                if key in previous:
                    prev_index, prev_after = previous[key]
                    require(index > prev_index, "out-of-order workload")
                    delta(prev_after, raw[name]["io_before"])
                previous[key] = index, raw[name]["io_after"]
        except (ValueError, KeyError, TypeError, OverflowError, AttributeError) as exc:
            reason = str(exc) if isinstance(exc, ValueError) and not isinstance(exc, json.JSONDecodeError) else "invalid record"
            raise ValueError(f"{phase} near line {n or 1}: {reason}") from exc
    require(len({row["fio_version"] for row in rows.values()}) <= 1, "mixed fio versions")
    completed = {key for key in verified if all(j["name"] in rows for j in s.jobs(*key))}
    for key in completed:
        # Each job finishes, including a separate fdatasync where requested,
        # before the next job or the final readback starts.
        check = verified[key]
        measured = [rows[j["name"]] for j in s.jobs(*key)]
        phases = sum(check["metrics"].get(k, 0) for k in ("open_ms", "warm_ms", "verify_ms"))
        phases += sum(r["wall_ms"] + (r["post_sync_ms"] or 0) for r in measured)
        require(phases <= check["elapsed_s"] * 1000 + 1, "phases exceed elapsed group time")
    if final:
        require(len(rows) == len(JOBS) and len(completed) == len(GROUPS),
                f"incomplete final report ({len(rows)}/336 jobs, {len(completed)}/60 verified groups)")
    return rows, raw, verified, completed


def references(root):
    # The November run had one sample per stack and workload. Store just
    # the fields used to reconstruct its 24 independent rate / p99 targets.
    path = root / "benchmarks/results/s6-dm-november.csv"
    with path.open(encoding="utf-8", newline="") as f:
        original = list(csv.DictReader(f))
    for row in original:
        for k in ("qd", "rounds"):
            row[k] = int(row[k])
        for k in ("median_MiB_s", "median_iops", "median_p99_ms", "median_qd_pct"):
            row[k] = number(float(row[k]))
    s.reference_cells(original)
    return dict(original=original,
                s15=s.baseline(root / "benchmarks/results/s15-hc620-dm-jobs.csv",
                               root / "docs/evidence/s15-hc620-dm-controls.tar.gz", s15=True))


def tier_pct(metrics):
    hits, misses = metrics.get("tier_hits"), metrics.get("tier_misses")
    if hits is None or misses is None or not hits + misses:
        return None
    return 100 * hits / (hits + misses)


def report_tables(mode, rows, verified, completed, controls):
    """Keep a fixed matrix shape. Do not summarize partially verified triples."""
    samples, checks, cells = [], [], []
    thresholds = {label: {(r["layout"], r["workload"]): r for r in s.reference_cells(ref)}
                  for label, ref in controls.items()}
    for key in GROUPS:
        layout, stack, rep = key
        jobs = s.jobs(*key)
        received = sum(job["name"] in rows for job in jobs)
        status = ("verified" if key in completed else "incomplete" if received < len(jobs)
                  else "pending-remount")
        check = verified.get(key, {})
        fields = check.get("metrics", {})
        checks.append(dict(report=mode, session=clean_session(key), layout=layout, stack=stack,
                           rep=rep, status=status, jobs=received, expected=len(jobs),
                           sha256=check.get("sha256"), verified=check.get("verified"),
                           elapsed_s=check.get("elapsed_s"), tier_lookup_hit_pct=tier_pct(fields),
                           **{k: fields.get(k) for k in FUSE + EXTRAS}))
        for job in jobs:
            result = rows.get(job["name"], {})
            samples.append(dict(report=mode, session=clean_session(key),
                                status=status if result else "missing",
                                **{k: job[k] for k in s.IDENTITY},
                                **{k: result.get(k) for k in ("fio_version", "end_fsync") +
                                   s.METRICS + s.TIMINGS + COUNTERS + RATIOS}))

    for layout in s.LAYOUTS:
        for stack in s.STACKS:
            reps = [rep for rep in s.ROUNDS if (layout, stack, rep) in completed]
            measured = [rows[j["name"]] for rep in reps for j in s.jobs(layout, stack, rep)]
            stats, ratios = {}, {}
            if len(reps) == 3:
                summary = s.summarize(measured, layouts=[layout], stacks=[stack])
                stats = {r["workload"]: r for r in summary}
                for label, ref in controls.items():
                    ratios[label] = {r["workload"]: r for r in s.compare(summary, ref)}
            for job in s.jobs(layout, stack, 1):
                w = job["workload"]
                stat = stats.get(w, {})
                unit = "MiB_s" if w.startswith("seq-") else "iops"
                ids = [j["name"] for rep in s.ROUNDS for j in s.jobs(layout, stack, rep)
                       if j["workload"] == w]
                cell = dict(report=mode, layout=layout, stack=stack, workload=w, qd=job["qd"],
                            received=sum(n in rows for n in ids), verified_rounds=len(reps),
                            missing_reps=" ".join(str(i) for i, name in enumerate(ids, 1) if name not in rows),
                            unverified_reps=" ".join(str(i) for i in s.ROUNDS if i not in reps),
                            metric=unit, min_rate=stat.get("min_" + unit), median_rate=stat.get("median_" + unit),
                            max_rate=stat.get("max_" + unit), fio_version=stat.get("fio_version"))
                for field in ("p50_ms", "p99_ms", "p999_ms", "max_ms", "wall_ms", "post_sync_ms",
                              "qd_pct", "effective_qd", "io_bytes"):
                    for fn in ("min", "median", "max"):
                        column = fn + "_" + field
                        cell[column] = stat.get(column)
                for field in COUNTERS + RATIOS:
                    series = [rows[name][field] for name in ids] if stat else []
                    cell["median_" + field] = median(series) if series and None not in series else None
                cell["rate_rule"] = ">=" if w == "randread-qd1" else ">"
                for label, lookup in thresholds.items():
                    target = lookup[layout, w]
                    result = ratios.get(label, {}).get(w, {})
                    for field in ("rate_fs", "reference_rate", "p99_fs", "reference_p99_ms"):
                        cell[label + "_" + field] = target[field]
                    for field in ("rate_ratio", "rate_ok", "p99_ratio", "p99_ok",
                                  "aspirational_rate", "aspirational_met"):
                        cell[label + "_" + field] = result.get(field)
                cells.append(cell)
    return samples, checks, cells


def markdown(mode, samples, checks, cells):
    final = mode == "final"
    total = sum(r["status"] != "missing" for r in samples)
    groups = sum(r["status"] == "verified" for r in checks)
    count = sum(c["verified_rounds"] == 3 for c in cells)
    lines = ["# 四盘 S6 " + ("三轮复测" if final else "临时进度（未完成验收）"), "",
             f"已收到 {total}/336 项任务，{groups}/60 组已完成重挂核验，{count}/112 格具备三轮统计。",
             "下表列三轮中位数。顺序项单位为 MiB/s，随机项为 IOPS。空白表示未集齐三轮，"
             "横杠表示不适用。最后两列列出各栈的达标项数。T1 须同时达到速率与 P99 门槛，"
             "XFS、Btrfs 只考核顺序速率。HDD 和裸卷仅作参考。", "",
             "| 布局 | 栈 | 顺写 | 顺读 | 随读 1 | 随写 1 | 随读 32 | 随写 32 | 11 月 | S1.5 |",
             "|---|---|---:|---:|---:|---:|---:|---:|---:|---:|"]
    for layout in s.LAYOUTS:
        for stack in s.STACKS:
            part = {r["workload"]: r for r in cells if r["layout"] == layout and r["stack"] == stack}
            fields = [layout, stack]
            for workload in s.WORKLOADS:
                if workload not in part:
                    fields.append("—")
                else:
                    rate = part[workload]["median_rate"]
                    fields.append(f"{rate:.2f}" if rate is not None else "")
            for label in ("original", "s15"):
                valid = [r for w, r in part.items() if s.comparison_scope(stack, w) != "context"
                         and r[label + "_rate_ok"] is not None]
                if valid:
                    hit = sum(r[label + "_rate_ok"] and (stack != "shorafs-t1" or r[label + "_p99_ok"])
                              for r in valid)
                    fields.append(f"{hit}/{len(valid)}")
                else:
                    fields.append("—" if stack in ("raw", "shorafs-hdd") else "")
            lines.append("| " + " | ".join(fields) + " |")
    lines += ["", "11 月原始单轮与 S1.5 三轮分别对照。每格取 ext4、XFS 中速率较高者和 P99 "
              "较低者。QD1 随机读速率允许相等，其他速率须更高。T1 的 P99 须不高于对照。", "",
              "[逐格数据](cells.csv)含速率范围、总延迟分位数与最慢请求、实测队深、门槛与命中。"
              "[逐任务数据](jobs.csv)中的区间写入比用机械盘或傲腾写扇区增量乘 512 "
              "除以 fio 计量写入字节，分子覆盖启停、预热和额外同步。读任务不计算该比率。"
              "额外同步与 fio 的 end_fsync 分列。[重挂记录](checks.csv)列出每轮的核验及缓存指标。", ""]
    return "\n".join(lines)


def write_csv(path, rows):
    with path.open("x", newline="", encoding="utf8") as f:
        out = csv.DictWriter(f, fieldnames=rows[0].keys(), lineterminator="\n")
        out.writeheader()
        out.writerows(rows)


def save_evidence(path, rows):
    with path.open("xb") as f, gzip.GzipFile(filename="", mode="wb", fileobj=f, mtime=0) as z:
        for row in rows:
            line = json.dumps(row, sort_keys=True, separators=(",", ":"), allow_nan=False)
            z.write((line + "\n").encode())


def publish(jobs, checks, output, controls, *, final=False):
    mode = "final" if final else "provisional"
    rows, raw, verified, completed = ingest(jobs, checks, final=final)
    tables = report_tables(mode, rows, verified, completed, controls)
    tails = tail_rows(raw, verified, completed)
    report = markdown(mode, *tables)
    output.mkdir(parents=True, exist_ok=False)
    for filename, table in zip(("jobs.csv", "checks.csv", "cells.csv"), tables):
        write_csv(output / filename, table)
    if tails:
        write_csv(output / "tails.csv", tails)
    save_evidence(output / "evidence.jsonl.gz", (raw[n] for n in JOBS if n in raw))
    save_evidence(output / "checks.jsonl.gz", (verified[k] for k in GROUPS if k in verified))
    (output / "report.md").write_text(report, encoding="utf8")
    return len(rows), len(completed)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--jobs", type=Path, required=True)
    parser.add_argument("--checks", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True, help="new directory")
    parser.add_argument("--root", type=Path, default=Path.cwd(), help="repository with historical controls")
    parser.add_argument("--final", action="store_true", help="require all 336 jobs and 60 remount verifications")
    args = parser.parse_args()
    try:
        n, groups = publish(args.jobs, args.checks, args.output, references(args.root), final=args.final)
    except (ValueError, OSError, EOFError) as exc:
        parser.error(str(exc))
    print(f"{'final' if args.final else 'provisional'} {n}/336 jobs, {groups}/60 complete groups")


if __name__ == "__main__":
    main()
