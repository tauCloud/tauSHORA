"""Offline validation of a complete S1.5-C/S2 batch. Takes no device names."""
import argparse
from collections import Counter
import csv
import importlib.util
import json
import math
from pathlib import Path
import re
from statistics import median
import sys

import acceptance
import checkpointreport as cp
import raw
import stallwindows
import longrun
from media import require
import steady
import steadyreport

spec = importlib.util.spec_from_file_location("batch_cmr", Path(__file__).resolve().parents[1]/"cmr/cmr-bench.py")
cmr = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = cmr
spec.loader.exec_module(cmr)


def files(path, source="direct"):
    with path.open() as stream:
        rows = list(csv.DictReader(stream))
    result = []
    for work in ("scan", "hot", "selected", "mixed"):
        for mode in ("off", "auto", "pin", "tier"):
            group = [r for r in rows if r["workload"] == work and r["mode"] == mode]
            require(sorted(r["round"] for r in group) == ["1","2","3"], "incomplete file workload")
            for r in group:
                ram, external, backing, requests, puts, resident, pinned = (
                    int(r[k]) for k in ("ram_hits","tier_hits","backing_bytes","requests","tier_puts",
                                       "resident_bytes","pinned_bytes"))
                require(r["source"] == source and requests == (512 if work == "scan" else 1024)
                        and 4096 * (requests-ram-external) == backing and 0 <= pinned <= resident <= 64*4096
                        and min(ram, external, backing, puts) >= 0 and 0 < float(r["p99_us"]) < math.inf,
                        "invalid file trace")
                require((mode == "tier" or external == puts == 0) and (work != "scan" or puts == 0)
                        and (mode != "off" or ram == resident == 0), "wrong file admission policy")
            result.append(dict(workload=work, mode=mode, **{
                k:median(float(r[k]) for r in group) for k in ("ram_hits","tier_hits","tier_puts",
                "backing_bytes","warm_bytes","evictions","resident_bytes","pinned_bytes","p99_us","warm_us")}))
    require(len(rows) == 48, "unexpected file trace")
    return result


def cmr_round(path, decision):
    info = steadyreport.read(path, "run")
    args = info["args"]
    wce = steadyreport.read(path, "wce")
    roles = {f"hdd{i}" for i in range(4 if decision else 1)}
    require(info["fake"] is False and args["wce"] == [1,0] and set(wce["original"]) == roles
            and set(wce["restored"]) == roles, "invalid CMR run")
    for role in roles:
        initial = wce["original"][role]
        after = wce["restored"][role]
        changes = [x for x in wce["transitions"] if x["role"] == role]
        require([x["value"] for x in changes] == [1,0] and all(
            x["value"] == x["read_back"] and x["kernel"] == cmr.kernel_cache_name(x["value"]) for x in changes),
            "unverified WCE transition")
        require(after["value"] == after["read_back"] == initial and after["status"] == 0
                and after["kernel"] == cmr.kernel_cache_name(initial), "WCE restoration failed")
    expected = {f"hdd{i}" for i in range(4)}
    rescans = wce["rescans"]
    require(Counter(x["role"] for x in rescans) == {k: 3 for k in roles}, "missing rescan")
    prior = None
    for rescan in rescans:
        before = rescan["before"]
        require(set(before) == expected and (prior is None or prior == before),
                "counter change outside rescan")
        prior = {k:[n + int(k == rescan["role"]), t] for k,(n,t) in before.items()}
        require(rescan["after"] == prior, "unexpected rescan counter change")
    runs = cmr.load_runs(path)
    for r in runs:
        require(set(r.meta["scsi_before"]) == expected and r.meta["scsi_before"] == r.meta["scsi_after"],
                "SCSI data error")
        if r.commit:
            require(r.commit["commits"] == r.commit["commit_lat_ns"]["N"] > 0, "missing commits")
        for job in (r.data or {}).get("jobs", []):
            require(job["error"] == 0 and job["read"]["total_ios"] + job["write"]["total_ios"] > 0,
                    "invalid fio result")
    require(all(r.ok and (not r.commit or not r.commit.get("truncated")) for r in runs), "failed or truncated run")
    expected = {"C2":20, "C4":18, "C5":6} if decision else {"C1":72, "C3":12, "C6":34}
    require(Counter(r.experiment for r in runs) == expected, "incomplete CMR batch")
    if not decision:
        require(args["optane_offset"] == 1088*steady.MIB and args["optane_length"] == 8192*steady.MIB
                and args["optane_spans"] == [1024*steady.MIB,8192*steady.MIB], "wrong C6 extent")
        return dict(runs=len(runs))
    require(args["protected_mix"] and args["c5_ways"] == [2,3,4] and
            args["c4_mixes"] == [[70,30],[50,50]], "wrong protected matrix")
    verdict, rows = cmr.evaluate(runs, 65536, "fsync", 20, 15, 5)
    for row in rows:
        row["protected"] = cmr.protected_complete(runs, row["wce"], 65536, "fsync", [2,3,4],
                                                  args["c4_mixes"], 20)
    return dict(runs=len(runs), states=rows,
                candidates=[r["wce"] for r in rows if r["holds"] and r["protected"]],
                gates=verdict if verdict != "ENABLE" else "preliminary pass")


def aligned_gaps(case, phase, gaps, stages):
    """Choose the checkpoint with most overlap, retaining unattributed gaps."""
    fields = ["checkpoint", "runs", "total_ms", *(s + "_ms" for s in cp.STAGES), "other_ms"]
    for a, b in gaps:
        matches = []
        for stage in stages:
            span = min(stage["end_ms"], b) - max(stage["start_ms"], a)
            if span > 0:
                matches.append((span, stage))
        overlap, best = max(matches, key=lambda item: item[0], default=(0, {}))
        yield dict(case=case, phase=phase, start_ms=a, end_ms=b, gap_ms=b-a, matches=len(matches),
                   overlap_ms=overlap, **{k: best.get(k, "") for k in fields})


def capacity(root, rows):
    index = {(r["case"], r["phase"], r["op"]): r for r in rows}
    windows, gaps = [], []
    for case, _, _, mib, jobs in steady.acceptance_cases():
        window = stallwindows.window(jobs)
        windows.append(stallwindows.measure(root, root/"hist", case, window, index))
        if mib == 512:
            continue
        for job in jobs:
            if job.rw != "randwrite":
                continue
            name = case + "-" + job.phase
            row = index[case, job.phase, "write"]
            require(not any(row[k] for k in ("steps", "copies", "reclaimed")), "unexpected GC")
            stat = steadyreport.read(root, name+".stats")
            info, = steadyreport.read(root, "results/"+name)["jobs"]
            times = cp.write_gaps(root, name, job)
            stages = list(cp.stages(stat, info["job_start"], times))
            require(len(stages) == row["checkpoints"], "incomplete checkpoint sampling")
            gaps.extend(aligned_gaps(case, job.phase, times, stages))
    return windows, gaps


def check_rebuild(root, case):
    name = case+"-rebuild"
    job = steadyreport.read(root, name)
    timing = longrun.foreground(steadyreport.read(root, name+".latencies"), job["elapsed_ns"])
    verify = job["verify"]
    info = steadyreport.read(root, name+".open")
    require(info["sha256"] == steadyreport.read(root, case+".open")["sha256"]
            and info["mode"] == "off" and info["slots"] == 0 and info["mib"] == 512
            and job["memory"]["VmHWM"] > 0 and all(job[k] == v for k, v in timing.items())
            and verify["ok"] is True and (verify["blocks"], verify["sha256"]) ==
            steadyreport.fingerprint(512, list(steady.small())), "unverified online rebuild")
    return job


def long_pair(root, layout, stack, rep, baseline):
    prefix = f"{layout}-{stack}-{rep}"
    size = longrun.profile(layout, stack)
    metrics = steadyreport.read(root, prefix+".metrics")
    native = metrics["native_metrics"]
    raw.check_queue(layout, steadyreport.read(root, prefix+".queue"))
    placement = steadyreport.read(root, prefix+".placement")
    require(len(placement) == 4 and all(zones and len({i for i, _, _ in zones}) == len(zones)
            and all(524 <= i < 52156 and 0 <= wp <= 256*steady.MIB for i, _, wp in zones)
            for zones in placement), "invalid member placement")
    require(metrics["peak_rss_kib"] > 0 and metrics["open_ns"] > 0
            and native["uring_queues"] > 0 and not (native["inline_queues"] or native["thread_queues"]), "no memory or queue data")
    if stack == "btrfs":
        evidence = steadyreport.read(root, prefix+".verified")
        require(evidence["ok"] is True, "filesystem verification")
        verify = prefix+"-verify"
        raw.check_queue(layout, steadyreport.read(root, verify+".queue"))
    else:
        evidence = steadyreport.read(root, prefix+".edges")
        verify = f"{layout}-raw-{rep+1}" if rep < max(acceptance.ROUNDS) else layout+"-verify"
    reopen = steadyreport.read(root, verify+".metrics")["open_ns"]
    require(re.fullmatch("[a-f0-9]{64}", evidence["sha256"]) and reopen > 0, "missing reassembly data")
    for op in ("write", "read"):
        name = prefix+"-"+op
        sample = steadyreport.read(root, "results/"+name)
        stats = steadyreport.read(root, name+".stats")
        memory = steadyreport.read(root, name+".memory")
        opts, targets = acceptance.job(layout, stack, op, size=size)
        rate, p99 = acceptance.sample(sample, name, layout, stack, op, size=size)
        delta = stats["diskstats_delta"]
        require(sample["fio version"] == "fio-3.39" and (root/(name+".fio.in")).read_text() ==
                acceptance.template(name, opts, targets) and stats["errors_before"] == stats["errors_after"]
                == baseline and len(delta) == 4 and all(len(x) == 17 and min(x[2], x[6]) >= 0 for x in delta)
                and 0 < memory["VmRSS"] <= memory["VmHWM"]
                <= metrics["peak_rss_kib"] and stats["elapsed_ns"] > 0, "invalid long pair")
        io = sample["jobs"][0][op]
        yield dict(name=name, GiB=size >> 30, MiB_s=rate, p99_ms=p99,
                   p999_ms=io["lat_ns"]["percentile"]["99.900000"]/1e6, max_ms=io["lat_ns"]["max"]/1e6,
                   app_ms=stats["elapsed_ns"]/1e6, hdd_read_512=sum(x[2] for x in delta),
                   hdd_write_512=sum(x[6] for x in delta), rss_kib=memory["VmRSS"],
                   export_flushes=native["flush_waits"], export_flush_ms=native["flush_wait_ns"]/1e6,
                   peak_kib=metrics["peak_rss_kib"], open_ms=metrics["open_ns"]/1e6, reopen_ms=reopen/1e6)


def status_events(lines):
    events = []
    for line in lines:
        if not line.strip():
            continue
        stamp, _, event = line.partition(" ")
        require(re.fullmatch(r"[0-2]\d:[0-5]\d:[0-5]\d", stamp) and event.strip(),
                "malformed progress log")
        events.append(event.strip())
    require(events[-2:] == ["WCE restored and final identities verified", "COMPLETE"],
            "missing terminal marker")
    return events


def report(root):
    probe = steadyreport.read(root, "rescan")
    require([r["slot"] for r in probe] == list(range(4)), "idle rescan coverage")
    for r in probe:
        require(len(r["before"]) == 4 and r["after"] == [
            dict(ioerr_cnt=x["ioerr_cnt"] + int(i == r["slot"]), iotmo_cnt=x["iotmo_cnt"])
            for i,x in enumerate(r["before"])], "unexpected idle rescan")
    decisions = [cmr_round(root / f"cmr-0-{rep}-summary", True) for rep in acceptance.ROUNDS]
    controls = [cmr_round(root / f"cmr-1-{rep}-summary", False) for rep in acceptance.ROUNDS]
    candidates = set.intersection(*(set(r["candidates"]) for r in decisions))
    rows = list(steadyreport.rows(root, acceptance=True))
    windows, gaps = capacity(root, rows)
    baseline = steadyreport.read(root, "before")
    status = status_events((root/"status.log").read_text().splitlines())
    prefixes = [case for case, *_ in steady.acceptance_cases()]
    rebuild, pairs = [], []
    resumed = steadyreport.read(root, "resumed")["verified"]
    require(resumed["ok"] is True and (resumed["blocks"], resumed["sha256"]) ==
            steadyreport.fingerprint(512, list(steady.small())), "missing initial verification")
    for rep in acceptance.ROUNDS:
        case = f"small-off-{rep}"
        job = check_rebuild(root, case)
        require(sum(line.startswith(f"VERIFIED rebuild {case} {job['reads']} p99 ms ")
                    for line in status) == 1, "missing rebuild completion")
        rebuild.append(job)
        for layout, stack in [*((k, "raw") for k in acceptance.LAYOUTS), ("raid10", "btrfs")]:
            prefix = f"{layout}-{stack}-{rep}"
            prefixes.append(prefix)
            marker = prefix if stack == "btrfs" else layout
            require(status.count("VERIFIED "+marker) == 1, "missing reassembly marker")
            pairs.extend(long_pair(root, layout, stack, rep, baseline))
    hist = {}
    for prefix in prefixes:
        records = list(longrun.members((root/(prefix+".log")).read_text().splitlines()))
        require({r["slot"] for r in records if r["op"] == "write"} == set(range(4)), "missing member writes")
        hist[prefix] = records
    return dict(cmr=decisions, controls=controls, staging_candidates=sorted(candidates), files=files(root/"files.csv"),
                summary=list(steadyreport.summary(rows, acceptance=True)), rebuild=rebuild, long=pairs, members=hist,
                windows=windows, gaps=gaps)


def table(data, view):
    if view == "members":
        return [dict(case=case, **r) for case, records in data[view].items() for r in records]
    return data[view]


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--table", choices=("summary", "windows", "gaps", "long", "members"))
    args = parser.parse_args()
    result = report(args.directory)
    if args.table:
        records = table(result, args.table)
        if records:
            writer = csv.DictWriter(sys.stdout, fieldnames=list(records[0]), lineterminator="\n")
            writer.writeheader()
            for row in records:
                writer.writerow({k: round(v, 6) if isinstance(v, float) else v for k, v in row.items()})
    else:
        print(json.dumps(result, indent=2, allow_nan=False))
