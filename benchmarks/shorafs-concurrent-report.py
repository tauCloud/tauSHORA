#!/usr/bin/env python3
"""Audit concurrent client timings, GC counters and the cache-free readback."""
import argparse
from collections import defaultdict, deque
import csv
from functools import lru_cache
import hashlib
import io
from pathlib import Path
import runpy

HERE = Path(__file__).parent
bench = runpy.run_path(str(HERE / "shorafs-concurrent.py"))
common = runpy.run_path(str(HERE / "shorafs-soak-report.py"))
require, plan, lanes = bench["require"], bench["PLAN"], bench["LANES"]


class _Versions(list):
    """Dense page serials with the same missing-page fallback used by blocks()."""

    def get(self, page, default):
        serial = self[page]
        return default if serial is None else serial


# The seeded plan and lane assignment fix the expected bytes for a
# given group count. Retain only the short reference digest. Validate
# every input trace, including every readback comparison, on every call.
@lru_cache(maxsize=8, typed=True)
def digest(groups):
    # This replay touches only the first GiB and eventually overwrites
    # nearly every page in it. Do not retain a dictionary key per page.
    pages = _Versions([None] * (bench["WIDTH"] // bench["PAGE"]))
    for page, serial in bench["work"]["expected"](True)[1].items():
        pages[page] = serial
    for group in range(groups):
        for index, (_, size, _, _) in enumerate(plan):
            jobs = (bench["requests"](group, index, lane) for lane in range(lanes[group % len(lanes)]))
            bench["apply"](pages, jobs, size)
    h = hashlib.sha256()
    for data in bench["blocks"](pages):
        h.update(data)
    return h.hexdigest()


def validate(trace, phases):
    require(trace["policy"] in ("grouped", "paced", "mixed") and trace["volume"] == "j95", "wrong configuration")
    require(trace["remount"] == common["DIGEST"], "restored payload")
    require(len(trace["sequence"]) == 2 and trace["sequence"][1] > trace["sequence"][0], "sequence")
    groups = trace["groups"]
    require(groups > 0 and groups % len(lanes) == 0 and len(phases) == groups * len(plan), "incomplete pair")
    elapsed = staged = calls = singles = syncs = previous = 0
    last = trace["initial"]
    common["occupancy"](last)
    for i, phase in enumerate(phases):
        group, index = divmod(i, len(plan))
        if index == 0 and group % len(lanes) == 0:
            require(elapsed < bench["soak"]["DURATION_NS"], "extra pair")
        name, size, total, batch = plan[index]
        clients = phase["clients"]
        require((phase["group"], phase["name"], phase["size"], len(clients))
                == (group, name, size, lanes[group % len(lanes)]), "wrong phase")
        count = total // len(clients)
        for client in clients:
            writes, barriers = client["calls"], client["syncs"]
            require(len(writes) == count and len(barriers) == count // (batch or count), "missing samples")
            require(min(writes) > 0 and min(barriers) > 0 and
                    sum(writes) + sum(barriers) <= client["end"] - client["start"], "client clock")
            syncs += len(barriers)
        starts = [c["start"] for c in clients]
        ends = [c["end"] for c in clients]
        require(previous <= min(starts) and max(starts) < min(ends), "missing concurrency or overlapping phases")
        require(max(ends) - min(starts) == phase["elapsed"], "wall time")
        previous = max(ends)
        elapsed += phase["elapsed"]
        staged += size * total
        calls += total
        if size == bench["PAGE"]:
            singles += total
        space = phase["space"]
        common["occupancy"](space)
        require(all(space[k] >= last[k] for k in ("relocated", "reclaimed", "resets")), "GC regression")
        last = space
    require(elapsed >= bench["soak"]["DURATION_NS"], "short run")
    require(not any(trace["counters"][k] for k in ("bypass", "overwrite_calls", "append_calls")), "unexpected bypass")
    common["validate_counters"](trace, last, staged, calls, singles, syncs)
    if trace["policy"] in ("paced", "mixed"):
        validate_timings(trace, phases)
    require(trace["readback"] == digest(groups), "concurrent HDD readback")


def events(client, batch):
    """Interleave calls in one client thread in the same order as the replay."""
    syncs = iter(client["syncs"])
    for i, duration in enumerate(client["calls"], 1):
        yield "W", duration
        if i % (batch or len(client["calls"])) == 0:
            yield "S", next(syncs)


def attach_timings(phases, lines):
    """Join successful --trace-requests rows to the issuing client on the same Linux host."""
    by_thread = defaultdict(deque)
    for line in lines:
        if line.startswith("IO "):
            _, tid, op, *numbers = line.split()
            require(len(numbers) == 8, "invalid trace row")
            by_thread[int(tid)].append((op, *map(int, numbers)))
    for i, phase in enumerate(phases):
        for client in phase["clients"]:
            rows = by_thread[client["tid"]]
            client["timings"] = []
            for start, (kind, duration) in zip(client["starts"], events(client, plan[i % len(plan)][3]), strict=True):
                require(rows, "missing callback")
                op, entered, locked, done, *work = rows.popleft()
                require(kind == op and start <= entered <= locked <= done <= start + duration, "callback mismatch")
                client["timings"].append([entered - start, locked - entered, done - locked, *work])
    require(not any(by_thread.values()), "unmatched callback")


def validate_timings(trace, phases):
    blocking = slices = drains = barriers = gc = 0
    for i, phase in enumerate(phases):
        batch = plan[i % len(plan)][3]
        require(len({c["tid"] for c in phase["clients"]}) == len(phase["clients"]), "duplicate client")
        for client in phase["clients"]:
            last = client["start"]
            for start, (kind, duration), row in zip(client["starts"], events(client, batch), client["timings"],
                                                     strict=True):
                require(last <= start and start + duration <= client["end"], "invalid syscall start")
                last = start + duration
                pre, lock, service, move, fallback, turns, drain, barrier = row
                require(min(row) >= 0 and pre + lock + service <= duration, "invalid callback time")
                require(move * 1000 <= service and drain + barrier <= service, "invalid service breakdown")
                require(kind == "S" or drain == barrier == 0, "unexpected sync on ordinary write")
                blocking += fallback
                slices += turns
                drains += drain
                barriers += barrier
                gc += move
    c = trace["counters"]
    require(blocking <= c["gc_blocking"] and slices <= c["gc_slices"], "invalid foreground collection")
    require(drains <= c["drain_ns"] and barriers <= c["barrier_ns"], "invalid foreground sync")
    require(gc <= c["gc_move_us"] + c["gc_barrier_us"] + c["gc_reset_us"], "invalid foreground GC time")


def timings(phases):
    """Durations are in microseconds. GC and sync work are nested under service."""
    out = io.StringIO()
    writer = csv.writer(out, lineterminator="\n")
    fields = ("call", "pre_callback", "lock", "service", "reply", "gc", "drain", "barrier")
    writer.writerow(["writers", "workload", "operation", "count", "fallbacks", "turns",
                     *(f"{name}_{q}_us" for name in fields for q in ("p99", "max"))])
    for n in lanes:
        for name, _, _, batch in plan:
            samples = {"W": [], "S": []}
            for p in phases:
                if len(p["clients"]) != n or p["name"] != name:
                    continue
                for client in p["clients"]:
                    for (op, duration), row in zip(events(client, batch), client["timings"], strict=True):
                        pre, lock, service, gc, fallback, turns, drain, barrier = row
                        samples[op].append((duration, pre, lock, service, duration - pre - lock - service,
                                            gc * 1000, drain, barrier, fallback, turns))
            for op, sample in samples.items():
                values = []
                for index in range(len(fields)):
                    col = sorted(row[index] for row in sample)
                    values += [col[(len(col) * 99 - 1) // 100] / 1000, col[-1] / 1000]
                writer.writerow([n, name, op, len(sample), sum(r[-2] for r in sample), sum(r[-1] for r in sample),
                                 *values])
    return out.getvalue()


def outliers(phases):
    """Keep components from the same call together, including concurrent slow clients."""
    out = io.StringIO()
    writer = csv.writer(out, lineterminator="\n")
    writer.writerow(["group", "writers", "workload", "tid", "op", "start_ns", "call_ns", "pre_callback_ns",
                     "lock_ns", "service_ns", "reply_ns", "gc_us", "fallbacks", "turns", "drain_ns", "barrier_ns"])
    for i, phase in enumerate(phases):
        clients = phase["clients"]
        rows = []
        for c in clients:
            require("timings" in c, "trace lacks callback timings")
            for start, (op, duration), parts in zip(c["starts"], events(c, plan[i % len(plan)][3]),
                                                    c["timings"], strict=True):
                if duration >= 10**9:
                    pre, lock, service, *nested = parts
                    rows.append([phase["group"], len(clients), phase["name"], c["tid"], op, start, duration, pre,
                                 lock, service, duration - pre - lock - service, *nested])
        writer.writerows(sorted(rows, key=lambda row: row[5]))
    return out.getvalue()


def prefix(phases, groups):
    require(groups > 0 and groups % len(lanes) == 0 and groups * len(plan) <= len(phases),
            "prefix must contain complete writer pairs")
    return phases[:groups * len(plan)]


def summary(trace, phases, groups=None):
    validate(trace, phases)
    if groups is not None:
        phases = prefix(phases, groups)
    windows = []
    for n in lanes:
        window = []
        for p in phases:
            clients = p["clients"]
            if len(clients) == n:
                sample = {k: [t for c in clients for t in c[k]] for k in ("calls", "syncs")}
                window.append(dict(name=p["name"], size=p["size"], elapsed=p["elapsed"], **sample))
        windows.append((f"{n}writers", window))
    return common["summarize_windows"](windows)


def simultaneous(clients, batch):
    # We only know the syscall durations and the enclosing client interval.
    # Put all unmeasured time before each call for its latest possible start,
    # and after it for its earliest possible end. Overlap of these inner
    # intervals proves simultaneous waiting even with arbitrary scheduling.
    events = []
    for client in clients:
        calls = client["calls"]
        syncs = iter(client["syncs"])
        slack = client["end"] - client["start"] - sum(calls) - sum(client["syncs"])
        cursor = client["start"]
        for i, write in enumerate(calls, 1):
            sync = next(syncs) if i % (batch or len(calls)) == 0 else 0
            for duration in (write, sync):
                if duration >= 10**9 and duration > slack:
                    events.extend(((cursor + slack, 1), (cursor + duration, -1)))
                cursor += duration
    peak = active = 0
    for _, delta in sorted(events):
        active += delta
        peak = max(peak, active)
    return peak


def stalls(trace, phases):
    """One row per affected phase. Validate the trace with summary first."""
    out = io.StringIO()
    writer = csv.writer(out, lineterminator="\n")
    writer.writerow(["group", "writers", "workload", "writes_1s", "syncs_1s", "max_us",
                     "min_peak_overlap", "moved_bytes", "resets", "free_before_bytes"])
    prev = trace["initial"]
    for i, p in enumerate(phases):
        clients, space = p["clients"], p["space"]
        writes, syncs = ([t for c in clients for t in c[k] if t >= 10**9] for k in ("calls", "syncs"))
        if writes or syncs:
            writer.writerow([p["group"], len(clients), p["name"], len(writes), len(syncs),
                             max(writes + syncs) / 1000, simultaneous(clients, plan[i % len(plan)][3]),
                             space["relocated"] - prev["relocated"], space["resets"] - prev["resets"],
                             prev["volume"] - prev["written"]])
        prev = space
    return out.getvalue()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace", type=Path)
    parser.add_argument("--verify", type=Path)
    output = parser.add_mutually_exclusive_group()
    output.add_argument("--first-groups", type=int, help="summarize only the first N groups after full validation")
    output.add_argument("--outliers", action="store_true", help="print one row per one-second traced syscall")
    output.add_argument("--timings", action="store_true", help="print per-operation latency components")
    output.add_argument("--stalls", action="store_true", help="print phases with one-second calls")
    args = parser.parse_args()
    data = common["read_trace"](args.trace)
    if args.outliers or args.stalls or args.timings:
        validate(*data)
        if args.stalls:
            result = stalls(*data)
        else:
            require("timings" in data[1][0]["clients"][0], "trace lacks callback timings")
            result = outliers(data[1]) if args.outliers else timings(data[1])
    else:
        result = summary(*data, groups=args.first_groups)
    if args.verify:
        require(result == args.verify.read_text(), "report mismatch")
    print(result, end="")
