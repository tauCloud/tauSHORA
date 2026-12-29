"""Collect non-overlapping shoraFS callback windows and reconcile them at unmount.

Use one controller on an otherwise idle mount. Finish all submissions, waits
and durability checks inside the named phases. A zero in_flight count covers
registered callbacks only. The caller still checks the expected workload
and, where relevant, the actual ring coverage of each operation.
"""

from contextlib import contextmanager
import json
import math
import re
import subprocess
import time

from s6archive import unique
from s6candidate_report import timing
from s6guest import require

OPS = ("read", "write", "sync")
PREFIXES = tuple(f"request_{op}_" for op in OPS)
HEADER = {"window", "started_ns", "sampled_ns", "in_flight", "crossed"}
QUEUE = {"fair_requests", "adaptive_requests", "request_queue_peak", "request_grace_ms", "request_grace_passes"}


def _name(name):
    require(isinstance(name, str) and re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9_.-]{0,95}", name),
            "invalid phase name")


def _counters(data):
    require(isinstance(data, dict) and all(isinstance(k, str) and type(v) is int and 0 <= v < 2**64
                                          for k, v in data.items()), "invalid callback report")
    if "fuse_uring_depth" in data:
        require(1 <= data["fuse_uring_depth"] <= 32, "invalid transport depth")


def _operations(data, queued=True, parallel=True):
    result = {}
    ring = "fuse_uring_depth" in data
    profiled = "request_read_intervening" in data
    for op, prefix in zip(OPS, PREFIXES):
        count = data.get(prefix + "count")
        hints = prefix + "hints" in data
        require(count is not None and (not hints or (op == "read" and parallel and count)),
                "missing callback count or unexpected hints")
        t = timing(data, op, count, queued, hints, ring)
        require(("intervening" in t) == profiled, "partial path profile")
        for phase in ("wait", "hold", "hint"):
            # A smaller component of the worst callback and a larger
            # component peak must have been recorded on separate calls.
            peak, paired = t[phase + "_max_ns"], t["worst_" + phase + "_ns"]
            require(paired == peak or paired + peak <= t[phase + "_ns"], "inconsistent callback components")
        if ring:
            n, worst = t["uring"], t["worst_uring"]
            require(n <= count and worst in (0, 1) and (n > 0 if worst else n < count or not count),
                    "impossible callback transport")
        result[op] = t
    return result


def _mount(stats):
    _counters(stats)
    require(not HEADER.intersection(stats) and all(k in QUEUE or k.startswith(PREFIXES)
            for k in stats if k.startswith("request_")), "unexpected lifetime fields")
    workers = stats.get("workers", 0)
    require(1 <= workers <= 32, "invalid worker count")
    adaptive = "adaptive_requests" in stats
    queued = adaptive or "fair_requests" in stats
    parallel = "parallel_reads" in stats
    expected = set()
    if queued:
        mode = "adaptive_requests" if adaptive else "fair_requests"
        expected = QUEUE - {"fair_requests"} if adaptive else {"fair_requests", "request_queue_peak"}
        # Ring threads can supplement the classic pool, with at most
        # 512 entries on a mount. No configured CPU count is reported.
        limit = workers + (512 if "fuse_uring_depth" in stats else 0)
        require(stats[mode] == 1 and workers > 1 and stats.get("request_queue_peak", 0) <= limit,
                "invalid request queue")
        require(not adaptive or stats.get("request_grace_ms") == 20, "invalid grace policy")
    require(QUEUE.intersection(stats) == expected, "inconsistent admission fields")
    require(not parallel or (stats["parallel_reads"] == 1 and workers > 1 and not stats.get("read_ahead_bytes")),
            "invalid parallel read mode")
    operations = _operations(stats, queued, parallel)
    if queued:
        peak = stats["request_queue_peak"]
        require(peak or not any(t["count"] for t in operations.values()), "callbacks without queue admission")
        require(peak >= 2 or not stats.get("request_grace_passes"), "grace passes without contenders")
    return operations


def snapshot(data, index):
    """Check a snapshot in isolation. A controller can still have work in flight."""
    _counters(data)
    fields = {k for k in data if not k.startswith(PREFIXES)}
    require(fields == HEADER | ({"fuse_uring_depth"} if "fuse_uring_depth" in data else set()),
            "unexpected snapshot fields")
    require(data["window"] == index and not data["crossed"] and 0 < data["started_ns"] <= data["sampled_ns"],
            "invalid window boundary")
    counts = _operations(data)
    for t in counts.values():
        if t["count"]:
            entered = t["worst_entered_ns"]
            require(data["started_ns"] <= entered and entered + t["total_max_ns"] <= data["sampled_ns"],
                    "callback outside window")
    return counts


def _sample(data, index, opening=None):
    counts = snapshot(data, index)
    if opening is None:
        require(data["sampled_ns"] == data["started_ns"] and not data["in_flight"]
                and not any(t["count"] for t in counts.values()), "nonempty opening snapshot")
    else:
        require(opening["started_ns"] == data["started_ns"]
                and ("request_read_intervening" in opening) == ("request_read_intervening" in data)
                and opening.get("fuse_uring_depth") == data.get("fuse_uring_depth"), "window changed")
    return counts


class Windows:
    """One controller per mount. A failed phase cannot publish or be retried."""

    def __init__(self, cli, socket, timeout=30):
        require(type(timeout) in (int, float) and math.isfinite(timeout) and timeout > 0, "invalid window timeout")
        self._command = [cli, "fs", "admin", socket, "requests"]
        self._timeout = timeout
        self._ready = True
        self.rows = []

    def _request(self, begin, timeout):
        try:
            raw = subprocess.check_output(self._command + (["begin"] if begin else []),
                                          stderr=subprocess.DEVNULL, timeout=timeout)
            return json.loads(raw, object_pairs_hook=unique)
        except (OSError, ValueError, subprocess.SubprocessError):
            # Neither CLI stderr nor command lines belong in public data.
            raise RuntimeError("request snapshot failed") from None

    @contextmanager
    def phase(self, name):
        _name(name)
        require(self._ready and not any(row["name"] == name for row in self.rows), "invalid phase sequence")
        self._ready = False
        index = len(self.rows) + 1
        begin = self._request(True, self._timeout)
        _sample(begin, index)
        if self.rows:
            previous = self.rows[-1]["end"]
            require(previous["sampled_ns"] <= begin["started_ns"]
                    and previous.get("fuse_uring_depth") == begin.get("fuse_uring_depth"),
                    "discontinuous windows")
        yield
        deadline = time.monotonic() + self._timeout
        sampled = begin["sampled_ns"]
        while True:
            left = deadline - time.monotonic()
            require(left > 0, "unfinished callbacks")
            end = self._request(False, left)
            _sample(end, index, begin)
            require(end["sampled_ns"] >= sampled, "snapshot clock regressed")
            if not end["in_flight"]:
                break
            sampled = end["sampled_ns"]
            time.sleep(min(0.01, left))
        self.rows.append(dict(name=name, begin=begin, end=end))
        self._ready = True


def audit(rows, stats, names, *, trailing_reads=0):
    """Return normalized counters by phase then operation, after full reconciliation."""
    require(isinstance(rows, list) and rows and isinstance(names, (list, tuple))
            and len(rows) == len(names), "incomplete window selection")
    lifetime = _mount(stats)
    result = {}
    last = 0
    for index, (row, name) in enumerate(zip(rows, names), 1):
        _name(name)
        require(isinstance(row, dict) and row.keys() == {"name", "begin", "end"}
                and name == row["name"] and name not in result, "unexpected window sequence")
        begin, end = row["begin"], row["end"]
        _sample(begin, index)
        require(last <= begin["started_ns"] and begin.get("fuse_uring_depth") == stats.get("fuse_uring_depth")
                and ("request_read_intervening" in begin) == ("request_read_intervening" in stats),
                "overlapping windows or changed transport or path profile")
        result[name] = _sample(end, index, begin)
        require(not end["in_flight"], "unfinished callbacks")
        last = end["sampled_ns"]

    reconcile(lifetime, list(result.values()), last, trailing_reads=trailing_reads)
    return result


def reconcile(lifetime, windows, last, *, trailing_reads=0):
    """Match validated quiescent snapshots, in order, to the unmount report."""
    require(windows and type(trailing_reads) is int and trailing_reads >= 0, "invalid sample count")
    for op, total in lifetime.items():
        parts = [part[op] for part in windows]
        # request_stats replaces the worst only on a strictly larger
        # duration. Each window is quiescent before the next begins.
        worst = max(parts, key=lambda t: t["total_max_ns"])
        # Some site profiles take a fixed number of independent 4 KiB
        # samples after the last timed window. They are absent from the
        # timed counters, but included in the unmount report.
        sample = trailing_reads if op == "read" else 0
        new_peak = sample and total["total_max_ns"] > worst["total_max_ns"]
        if new_peak:
            require(total["worst_entered_ns"] >= last, "sample peak precedes readback")
        for key, value in total.items():
            if key.startswith("worst_"):
                if new_peak:
                    continue
                expected = worst[key]
            elif key.endswith("_max_ns"):
                expected = max(t[key] for t in parts)
                if sample:
                    require(expected <= value, "missing measured peak")
                    continue
            else:
                expected = sum(t[key] for t in parts)
                if key == "count":
                    expected += sample
                elif sample:
                    require(value >= expected and (not key.endswith("_1s") or value - expected <= sample),
                            "invalid sample totals")
                    continue
            require(expected == value, "lifetime mismatch: " + op + " " + key)
