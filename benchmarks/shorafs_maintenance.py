"""Verify fs_maintenance CSV and stderr log pairs, loose or in a flat ZIP."""

import argparse
import csv
import io
import math
import re
import statistics
import sys
import zipfile
from pathlib import Path

MIB = 1 << 20
CALLS = 4096
ACTORS = ("worker", "writer", "sync")
FIELDS = """smoke hot writers batch calls total_ms MiB_s wait_p99_us wait_max_us wait_ge_s
hold_p99_us hold_max_us hold_ge_s write_p99_us write_max_us write_ge_s request_p99_us
request_max_us request_ge_s writer_streak max_peers busy_streak gap_gc gap_drain write_gc
wait_gc_max_us wait_drain_max_us wait_other_max_us write_gc_max_us write_other_max_us
sync_wait_us sync_hold_us sync_us sync_gap_gc sync_gap_drain sync_gc""".split()
FIELDS += [actor + "_" + k for actor in ACTORS
           for k in ("slices", "resets", "blocking", "moved", "drained", "proactive", "gc_us")]
FIELDS += """capacity live written staged replaced stage_peak stage_paced raid_staged gc_plan_us
gc_audit_us drain_ns barrier_ns checkpoint_ns member_data_bytes member_meta_bytes peak_kib""".split()
QUEUE = """fair adaptive grace_ms pending_peak passes sync_gate_us peers_p99 peers_ge_writers
gate_p99_us gate_max_us guard_p99_us guard_max_us""".split()
SYNC = """stage_tree_cache edit_hits edit_misses sync_drain_ns sync_barrier_ns sync_checkpoint_ns
sync_gc_plan_us sync_gc_audit_us sync_cpu_ns""".split()
REQUEST = ["worst_request_" + x for x in """index writer peers gate_us guard_us wait_us
hold_us write_us gap_gc gap_drain own_gc""".split()]
STAGE = """sync_dirty_before sync_threshold_before sync_threshold_after sync_cost_ns_per_mib_before
sync_cost_ns_per_mib_after sync_runs sync_packed_runs sync_packed_ranges""".split()
KINDS = ("peer", "gc_gap", "drain_gap", "other_gap")
OVERLAP = ["worst_request_" + field for k in KINDS
           for field in (f"gate_{k}_ns", f"guard_{k}_ns", f"{k}_count", f"{k}_max_ns")]
PLANS = ["gc_full_plans", "gc_fragment_plans", "gc_fragment_fallbacks"]
PREDICTIONS = ["gc_predictions", "gc_prediction_matches", "gc_prediction_misses"]
AUDIT = ["gc_audit_nodes", "gc_audit_yields", "gc_audit_resumes", "gc_audit_invalidations"]


def check(ok, reason):
    if not ok:
        raise ValueError(reason)


def number(key, value):
    floating = key in ("total_ms", "MiB_s") or (key.endswith("_us") and key not in SYNC)
    if not floating:
        check(re.fullmatch("[0-9]+", value), "expected integer " + key)
    x = float(value) if floating else int(value)
    check(x >= 0 and math.isfinite(x), "invalid " + key)
    return x


def timings(r):
    ms = r["total_ms"]
    check(ms > 0 and math.isclose(r["MiB_s"], 16000 / ms, rel_tol=1e-8), "invalid throughput")
    for k in ("wait", "hold", "write", "request"):
        peak, tail, slow = r[k + "_max_us"], r[k + "_p99_us"], r[k + "_ge_s"]
        check(0 <= tail <= peak <= 1000 * ms + 0.01 and slow <= CALLS, "invalid timing " + k)
        check((slow > 0) == (peak >= 1e6) and (slow > CALLS // 100) == (tail >= 1e6),
              "invalid slow count " + k)
    for suffix in ("_max_us", "_p99_us", "_ge_s"):
        check(r["write" + suffix] <= r["hold" + suffix] <= r["request" + suffix]
              and r["wait" + suffix] <= r["request" + suffix], "invalid lock accounting")
    check(r["write_p99_us"] > 0 and r["write_max_us"] > 0, "missing write time")
    check(r["request_max_us"] <= r["wait_max_us"] + r["hold_max_us"] + 0.01, "invalid request peak")
    check(r["wait_max_us"] == max(r["wait_" + k + "_max_us"] for k in ("gc", "drain", "other"))
          and r["write_max_us"] == max(r["write_gc_max_us"], r["write_other_max_us"]), "invalid classes")
    check(0 < r["sync_us"] <= r["sync_hold_us"]
          and r["sync_wait_us"] + r["sync_hold_us"] <= 1000 * ms + 0.01, "invalid sync time")


def queue(r, previous_peak):
    enabled = r["fair"] + r["adaptive"]
    writers = r["writers"]
    check(enabled <= 1 and (not enabled or writers >= 2), "invalid gate")
    check(r["grace_ms"] == 20 * r["adaptive"] and r["passes"] <= CALLS * r["adaptive"],
          "invalid grace policy")
    check(max(previous_peak, enabled) <= r["pending_peak"] <= writers * enabled,
          "invalid queue high water")
    check(r["peers_p99"] <= r["max_peers"] and r["peers_ge_writers"] <= CALLS
          and (r["peers_ge_writers"] > 0) == (r["max_peers"] >= writers)
          and (r["peers_ge_writers"] > CALLS // 100) == (r["peers_p99"] >= writers), "peer distribution")
    for kind in ("gate", "guard"):
        check(r[kind + "_p99_us"] <= r[kind + "_max_us"] <= r["wait_max_us"]
              and r[kind + "_p99_us"] <= r["wait_p99_us"], "invalid " + kind)
    check(r["gate_max_us"] + r["guard_max_us"] + 0.01 >= r["wait_max_us"]
          and r["sync_gate_us"] <= r["sync_wait_us"], "invalid delay split")
    if not enabled:
        check(r["sync_gate_us"] == r["gate_max_us"] == 0
              and r["guard_p99_us"] == r["wait_p99_us"], "delay without gate")


def work(r, written, zone):
    def total(metric):
        return sum(r[a + "_" + metric] for a in ACTORS)

    check(r["sync_gc"] <= 1 and r["sync_gap_gc"] <= 1 and r["sync_gap_drain"] <= 1
          and r["gap_gc"] + r["gap_drain"] <= CALLS and r["write_gc"] <= CALLS, "invalid work counts")
    gc_counts = (r["gap_gc"] + r["sync_gap_gc"], r["write_gc"], r["sync_gc"])
    for a, count in zip(ACTORS, gc_counts):
        turns = r[a + "_slices"] + r[a + "_blocking"]
        check(bool(count) == bool(turns) and count <= turns and r[a + "_resets"] <= turns,
              "invalid GC attribution " + a)
        check(turns or not (r[a + "_moved"] or r[a + "_gc_us"]), "unattributed move")
        check(not (r[a + "_drained"] % 4096 or r[a + "_moved"] % 4096), "unaligned bytes")
    check(total("proactive") == r["worker_proactive"]
          and bool(r["worker_proactive"]) == bool(r["worker_drained"])
          and r["gap_drain"] + r["sync_gap_drain"] <= r["worker_proactive"] <= r["worker_drained"] // 4096
          and r["stage_paced"] <= r["writer_drained"] // 4096, "invalid drain attribution")
    check(r["gc_plan_us"] + r["gc_audit_us"] <= total("gc_us"), "invalid GC time")
    check(r["staged"] == 16 * MIB == r["replaced"] + total("drained"), "unbalanced staging")
    # These traces relocate sealed sources and publish page-aligned updates.
    check(r["live"] == 38 * zone and r["capacity"] == 40 * zone
          and r["live"] <= r["written"] <= r["capacity"], "invalid capacity")
    check(written + total("drained") + total("moved") - total("resets") * zone == r["written"],
          "incorrect space accounting")


def sync_detail(r):
    check(r["stage_tree_cache"] <= 1 and (r["stage_tree_cache"] or not (r["edit_hits"] or r["edit_misses"])),
          "edit counts without cache")
    # Only drain + barrier are disjoint. Checkpoints and GC can overlap
    # either phase, and concurrent helpers add to process CPU time.
    for k in ("drain_ns", "barrier_ns", "checkpoint_ns", "gc_plan_us", "gc_audit_us"):
        check(r["sync_" + k] <= r[k], "sync exceeds batch " + k)
    check(0 < r["sync_drain_ns"] + r["sync_barrier_ns"] <= 1000 * r["sync_us"] + 10,
          "invalid sync wall time")
    check(r["sync_cpu_ns"] > 0, "missing process CPU time")
    check(r["sync_gc_plan_us"] + r["sync_gc_audit_us"] <= r["sync_gc_us"] <= r["sync_us"] + 0.01,
          "invalid sync GC time")
    check(not r["sync_gc_audit_us"] or r["sync_resets"], "sync audit without reset")


def worst_request(r):
    def get(name):
        return r["worst_request_" + name]

    def same(a, b):
        return math.isclose(a, b, rel_tol=2e-9, abs_tol=0.01)

    check(get("index") < CALLS and get("writer") < r["writers"]
          and get("peers") <= min(get("index"), r["max_peers"]), "invalid slowest writer")
    check(same(get("gate_us") + get("guard_us"), get("wait_us"))
          and same(get("wait_us") + get("hold_us"), r["request_max_us"])
          and 0 < get("write_us") <= get("hold_us"), "mixed request timing")
    for part in ("gate", "guard", "wait", "hold", "write"):
        check(get(part + "_us") <= r[part + "_max_us"], "invalid slow request " + part)
    gap, drain, own = get("gap_gc"), get("gap_drain"), get("own_gc")
    check(gap <= min(1, r["gap_gc"]) and own <= min(1, r["write_gc"])
          and drain <= 1 and (gap or drain <= r["gap_drain"]), "invalid slow request attribution")
    # A mixed gap uses the GC class in the aggregate distribution.
    kind = "gc" if gap else "drain" if drain else "other"
    check(get("wait_us") <= r["wait_" + kind + "_max_us"]
          and get("write_us") <= r["write_gc_max_us" if own else "write_other_max_us"],
          "invalid slow request class")


def overlap(r):
    def get(key):
        return r["worst_request_" + key]

    def reported_us(ns):
        # The benchmark writes the original microsecond times with
        # std::setprecision(10). Round only after summing integer ns.
        return float(f"{ns / 1000:.10g}")

    peers = get("peers")
    limits = (peers, r["gap_gc"], r["gap_drain"], CALLS - r["gap_gc"] - r["gap_drain"])
    gate = guard = gaps = split = 0
    for k, limit in zip(KINDS, limits):
        a, b = get("gate_" + k + "_ns"), get("guard_" + k + "_ns")
        count, peak = get(k + "_count"), get(k + "_max_ns")
        check(count <= limit and bool(a + b) == bool(count) == bool(peak), "invalid coverage count " + k)
        if not count:
            continue
        # Each positive intersection contributes at least 1 ns. A piece
        # spanning admission counts once, with its complete clipped length.
        check(peak + count - 1 <= a + b <= count * peak, "invalid coverage peak " + k)
        split += peak > max(a, b) or (a + peak - 1) // peak + (b + peak - 1) // peak > count
        if k == "peer":
            check(reported_us(peak) <= r["hold_max_us"], "peer coverage exceeds hold")
        else:
            gaps += count
        gate += a
        guard += b
    check(split <= 1 and gaps <= peers + 1, "impossible wait partition")
    if gaps > peers:
        last = "gc" if get("gap_gc") else "drain" if get("gap_drain") else "other"
        check(get(last + "_gap_count"), "missing final gap")
    for phase, ns in (("gate", gate), ("guard", guard), ("wait", gate + guard)):
        check(reported_us(ns) == get(phase + "_us"), "unbalanced coverage " + phase)


def sync_stage(r, previous):
    # Both observations are inside the guard. Only the final sync sees
    # the dirty bytes left after any worker and writer publications.
    dirty = r["sync_dirty_before"]
    # Above 8 MiB plus 2 MiB of pressure, each 4 KiB update must
    # drain at least a page or record a productive GC yield. Only
    # these yields can raise the historical peak by up to 1 MiB.
    previous_limit = max(10 * MIB, previous["stage_peak"] if previous else 0)
    limit = min(11 * MIB, previous_limit + 4096 * r.get("gc_pressure_yields", 0))
    check(dirty == r["sync_drained"] and dirty <= r["stage_peak"] <= limit
          and r["stage_peak"] >= (previous["stage_peak"] if previous else 4096)
          and not r["stage_peak"] % 4096, "invalid sync backlog")
    runs, packed, ranges = r["sync_runs"], r["sync_packed_runs"], r["sync_packed_ranges"]
    # A short zone tail can truncate a packed publication to one range.
    # A publication is not necessarily a new cost observation.
    check(bool(dirty) == bool(runs) and packed <= runs and packed <= ranges <= 64 * packed
          and runs - packed + ranges <= dirty // 4096
          and dirty <= (4 * packed + 8 * (runs - packed)) * MIB, "invalid sync publication counts")
    prior = previous["sync_cost_ns_per_mib_after"] if previous else 0
    for side, drained in (("before", r["worker_drained"] + r["writer_drained"]), ("after", dirty)):
        cost = r["sync_cost_ns_per_mib_" + side]
        check(cost == 0 or 1_000_000 <= cost <= 100_000_000, "invalid staging cost")
        check((not prior or cost) and (drained or prior == cost), "unexplained staging cost change")
        # Match staging::observe integer rounding. Cost zero is the initial
        # state even when scattered draining never supplied a large sample.
        target = 100_000_000 * MIB // cost // 4096 * 4096 if cost else 8 * MIB
        check(r["sync_threshold_" + side] == min(8 * MIB, max(4 * MIB, target)),
              "threshold disagrees with staging cost")
        prior = cost


def parse(reader, batches=None):
    fields = next(reader, [])
    full = FIELDS + QUEUE + SYNC + REQUEST
    coverage = full + STAGE + OVERLAP
    plans = coverage + PLANS
    pressure = plans + PREDICTIONS + ["gc_pressure_yields"]
    check(fields in (FIELDS, FIELDS + QUEUE, FIELDS + QUEUE + SYNC, full, full + STAGE, coverage, plans,
                     plans + PREDICTIONS, pressure, pressure + AUDIT),
          "unexpected trace columns")
    rows = []
    pending = 0
    suspended = 0
    for i, data in enumerate(reader, 1):
        check(i <= 256, "too many rows")
        r = {k: number(k, v) for k, v in zip(fields, data, strict=True)}
        check(r["smoke"] <= 1 and r["hot"] <= 1 and r["writers"] in (1, 2, 4, 8), "invalid workload")
        check(r["batch"] == i and r["calls"] == CALLS, "unexpected batch")
        if rows:
            check(all(r.get(k) == rows[0].get(k) for k in
                      ("smoke", "hot", "writers", "fair", "adaptive", "stage_tree_cache", "gc_audit_nodes")),
                  "mixed workloads")
        quota = CALLS // r["writers"]
        check(r["max_peers"] <= CALLS - quota and 1 <= r["writer_streak"] <= quota
              and r["busy_streak"] <= CALLS, "writer accounting")
        timings(r)
        if "fair" in r:
            queue(r, rows[-1]["pending_peak"] if rows else 0)
        work(r, rows[-1]["written"] if rows else r["live"], (64 if r["smoke"] else 512) * MIB)
        if "stage_tree_cache" in r:
            sync_detail(r)
        if "worst_request_index" in r:
            worst_request(r)
        if "sync_dirty_before" in r:
            sync_stage(r, rows[-1] if rows else None)
        if OVERLAP[0] in r:
            overlap(r)
        if PLANS[0] in r:
            check(r["gc_fragment_fallbacks"] <= r["gc_full_plans"], "missing full GC discovery")
        if PREDICTIONS[0] in r:
            check(r["gc_predictions"] <= sum(r[a + "_resets"] for a in ACTORS), "prediction without reset")
            pending += r["gc_predictions"] - r["gc_prediction_matches"] - r["gc_prediction_misses"]
            check(pending in (0, 1), "inconsistent outstanding prediction")
        if "gc_pressure_yields" in r:
            check(r["gc_pressure_yields"] <= min(r["writer_slices"], r["write_gc"]),
                  "pressure yield without foreground slice")
        if "gc_audit_nodes" in r:
            nodes, yields, resumes, invalidations = (r[k] for k in AUDIT)
            check(256 <= nodes <= 65536 or not any(r[k] for k in AUDIT), "invalid GC audit budget")
            check(yields <= sum(r[a + "_slices"] for a in ACTORS), "audit yield without slice")
            # At most one saved walk can cross a batch boundary. A resume
            # consumes that walk even if the same turn yields again.
            suspended += yields - resumes - invalidations
            check(suspended in (0, 1), "unbalanced GC audit")
        rows.append(r)
    check(rows and (batches is None or len(rows) == batches), "wrong batch count")
    check(6 <= len(rows) <= 16 if rows[0]["smoke"] else 34 <= len(rows) <= 256, "invalid trace length")
    return rows


def verify(path, batches=None):
    return verify_pair(path.read_bytes(), path.with_suffix(".log").read_bytes(), batches)


def verify_pair(data, log, batches=None):
    check(data.endswith(b"\n"), "incomplete final row")
    rows = parse(csv.reader(io.StringIO(data.decode("utf8"), newline=""), strict=True), batches)
    proof = log.decode("utf8")
    lines = proof.splitlines()
    check(proof.endswith("\n") and len(lines) >= 2, "incomplete recovery log")
    resets, moved, blocked = (sum(r[a + "_" + k] for r in rows for a in ACTORS)
                              for k in ("resets", "moved", "blocking"))
    drains = sum(r["worker_proactive"] for r in rows)
    check(resets and moved and lines[0] ==
          f"GC resets={resets} moved={moved} blocked={blocked} worker drains={drains}", "bad GC proof")
    check(lines[1] == f"PASS {CALLS * len(rows)} updates, all {rows[0]['live']} bytes after cache loss",
          "bad recovery proof")
    if len(lines) == 3 and lines[2].strip() != "Exit status: 0":
        check(re.fullmatch(r"Elapsed [0-9]+(?:\.[0-9]+)?s peak [1-9][0-9]*KiB", lines[2]), "bad time line")
    elif len(lines) > 3:
        check(lines[2].lstrip().startswith("Command being timed:") and lines[-1].strip() == "Exit status: 0"
              and all(x.startswith("\t") for x in lines[2:]), "bad timing report")
    return rows


def traces(path, batches=None):
    if path.suffix != ".zip":
        yield path.as_posix(), verify(path, batches)
        return
    with zipfile.ZipFile(path) as bundle:
        entries = bundle.infolist()
        names = {info.filename for info in entries}
        check(names and len(names) == len(entries), "empty archive or duplicate member")
        check(all(re.fullmatch(r"[a-zA-Z0-9_-]+\.(csv|log)", n) for n in names), "invalid trace name")
        stems = sorted(n[:-4] for n in names if n.endswith(".csv"))
        check(names == {s + ext for s in stems for ext in (".csv", ".log")},
              "unpaired archive member")
        for stem in stems:
            try:
                data, log = (bundle.read(stem + ext) for ext in (".csv", ".log"))
                yield f"{path.as_posix()}/{stem}.csv", verify_pair(data, log, batches)
            except ValueError as exc:
                raise ValueError(f"{stem}: {exc}") from exc


def summarize(rows):
    mode = "adaptive" if rows[0].get("adaptive") else "fair" if rows[0].get("fair") else "raw"
    rate = 16000 * len(rows) / sum(r["total_ms"] for r in rows)
    peaks = " ".join(f"{k}={max(r[k] for r in rows):.3f}"
                     for k in ("max_peers", "wait_max_us", "hold_max_us", "request_max_us", "sync_us"))
    return f"{mode} {len(rows)} batches {rate:.3f} MiB/s {peaks}"


def metrics(rows):
    """One verified run. The available percentiles are per batch."""
    def total(key):
        return sum(row[key] for row in rows)

    def peak(key):
        return max(row[key] for row in rows)

    def ms(value):
        return round(value / 1000, 6)

    first = rows[0]
    mode = "adaptive" if first.get("adaptive") else "fair" if first.get("fair") else "raw"
    sync = [r["sync_wait_us"] + r["sync_hold_us"] for r in rows]
    gc = [r for r in rows if any(r[a + "_slices"] or r[a + "_blocking"] for a in ACTORS)]
    result = dict(
        hot=first["hot"], writers=first["writers"], mode=mode, batches=len(rows),
        updates=total("calls"), live_bytes=first["live"],
        MiB_s=round(16000 * len(rows) / total("total_ms"), 4),
        gc_batches=len(gc),
        gc_median_batch_p99_ms=ms(statistics.median(r["request_p99_us"] for r in gc)) if gc else "",
        worst_batch_p99_ms=ms(peak("request_p99_us")),
        request_max_ms=ms(peak("request_max_us")), request_ge_s=total("request_ge_s"),
        wait_max_ms=ms(peak("wait_max_us")), wait_ge_s=total("wait_ge_s"),
        hold_max_ms=ms(peak("hold_max_us")), hold_ge_s=total("hold_ge_s"),
        sync_max_ms=ms(max(sync)), sync_ge_s=sum(s >= 1e6 for s in sync),
        sync_service_max_ms=ms(peak("sync_us")), sync_service_ge_s=sum(r["sync_us"] >= 1e6 for r in rows),
        max_peers=peak("max_peers"), gc_plan_ms=ms(total("gc_plan_us")), gc_audit_ms=ms(total("gc_audit_us")),
    )
    for actor in ACTORS:
        for metric in ("resets", "blocking", "moved", "drained"):
            key = f"{actor}_{metric}"
            result[key] = total(key)
    # Anchor every stage to the same end-to-end sync. A different batch
    # can have the slowest pure service, drain, checkpoint or CPU time.
    slow = rows[sync.index(max(sync))]
    result.update(stage_tree_cache=first.get("stage_tree_cache", ""),
                  edit_hits=total("edit_hits") if "edit_hits" in first else "",
                  edit_misses=total("edit_misses") if "edit_misses" in first else "",
                  worst_sync_batch=slow["batch"], worst_sync_wait_ms=ms(slow["sync_wait_us"]),
                  worst_sync_hold_ms=ms(slow["sync_hold_us"]), worst_sync_service_ms=ms(slow["sync_us"]))
    for field in SYNC[3:]:
        value = slow.get(field)
        result["worst_" + field[:-2] + "ms"] = (
            "" if value is None else ms(value) if field.endswith("_us") else round(value / 1e6, 6))
    request = max(rows, key=lambda r: r["request_max_us"])
    result["worst_request_batch"] = request["batch"]
    for field in REQUEST:
        if field.endswith("_us"):
            result[field[:-2] + "ms"] = ms(request[field]) if field in request else ""
        else:
            result[field] = request.get(field, "")
    if "sync_dirty_before" in first:
        result.update({"worst_" + k: slow[k] for k in STAGE})
        result["max_sync_dirty_before"] = peak("sync_dirty_before")
        for side in ("before", "after"):
            result["min_sync_threshold_" + side] = min(r["sync_threshold_" + side] for r in rows)
            result[f"sync_nonzero_cost_{side}_batches"] = sum(
                r["sync_cost_ns_per_mib_" + side] > 0 for r in rows)
    if OVERLAP[0] in first:
        for field in OVERLAP:
            if field.endswith("_ns"):
                result[field[:-2] + "ms"] = round(request[field] / 1e6, 6)
            else:
                result[field] = request[field]
    if PLANS[0] in first:
        result.update({k: total(k) for k in PLANS})
    if PREDICTIONS[0] in first:
        result.update({k: total(k) for k in PREDICTIONS})
    if "gc_pressure_yields" in first:
        result["gc_pressure_yields"] = total("gc_pressure_yields")
    if AUDIT[0] in first:
        result["gc_audit_nodes"] = first["gc_audit_nodes"]
        result.update({k: total(k) for k in AUDIT[1:]})
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--batches", type=int)
    parser.add_argument("--csv", action="store_true", help="emit one summary row per verified trace")
    parser.add_argument("traces", type=Path, nargs="+")
    args = parser.parse_args()
    records = []
    for path in args.traces:
        try:
            for name, verified in traces(path, args.batches):
                if args.csv:
                    records.append(dict(trace=name, **metrics(verified)))
                else:
                    print(Path(name).name, summarize(verified))
        except (ValueError, OSError, OverflowError, csv.Error, zipfile.BadZipFile, RuntimeError) as exc:
            parser.error(f"{path.name} {exc}")
    if args.csv:
        # Keep legacy-only CSV byte stable. Mixed runs leave the new
        # measurements blank on older rows even if an old trace came first.
        fields = list(dict.fromkeys(k for record in records for k in record))
        writer = csv.DictWriter(sys.stdout, fieldnames=fields, lineterminator="\n")
        writer.writeheader()
        writer.writerows(records)
