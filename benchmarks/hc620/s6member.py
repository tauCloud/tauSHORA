"""Reconcile four Linux member snapshots around each FUSE request window."""

import argparse
from contextlib import contextmanager
import csv
import json
from pathlib import Path
import subprocess
import sys

import s6archive as archive
from s6guest import require
import s6windows as requests

TRANSFERS = ("data_read", "data_write", "data_fua", "metadata_read", "metadata_write", "metadata_fua")
OPS = (*TRANSFERS, "flush", "zone_report", "zone_open", "zone_close", "zone_finish", "zone_reset")
TOTALS = ("calls", "failures", "bytes", "failed_bytes", "total_ns")
COUNTERS = {*TOTALS, "max_ns"}


def _counts(op, row):
    calls, failures, size, failed = (row[k] for k in TOTALS[:4])
    require(failures <= calls, "member failures exceed attempts")
    if op in TRANSFERS:
        for count, n in ((calls - failures, size), (failures, failed)):
            require(n % 512 == 0 and n >= count * 512 and bool(n) == bool(count),
                    "invalid aligned member bytes")
    else:
        require(size == failed == 0, "non-transfer operation with bytes")


def check(sample):
    require(isinstance(sample, dict) and set(sample) == {"begin_ns", "end_ns", "inputs"}
            and all(type(sample[k]) is int for k in ("begin_ns", "end_ns"))
            and 0 < sample["begin_ns"] <= sample["end_ns"] < 2**64, "invalid member snapshot")
    require(isinstance(sample["inputs"], list) and len(sample["inputs"]) == 4, "expected four member inputs")
    for member in sample["inputs"]:
        require(isinstance(member, dict) and set(member) == set(OPS), "unexpected member operations")
        for op, row in member.items():
            require(isinstance(row, dict) and set(row) == COUNTERS and
                    all(type(v) is int and 0 <= v < 2**64 for v in row.values()), "invalid member counters")
            _counts(op, row)
            require(row["max_ns"] <= row["total_ns"] <= row["calls"] * row["max_ns"],
                    "impossible member peak")


def difference(start, end):
    """Both snapshots were checked. All times refer to completed attempts."""
    require(start["end_ns"] <= end["begin_ns"], "overlapping or reversed member samples")
    rows = []
    for index, (a, b) in enumerate(zip(start["inputs"], end["inputs"], strict=True)):
        for op in OPS:
            before, after = a[op], b[op]
            require(all(before[k] <= after[k] for k in COUNTERS), "member counter regressed")
            delta = {k: after[k] - before[k] for k in TOTALS}
            _counts(op, delta)
            count, elapsed, peak = delta["calls"], delta["total_ns"], after["max_ns"]
            require(elapsed <= count * peak, "time without enough attempts")
            # A new peak had to occur in this interval. If the lifetime
            # peak did not move, bound the largest duration by the mean,
            # the interval sum and the lifetime peak.
            if peak > before["max_ns"]:
                require(count and peak <= elapsed, "new peak outside measured work")
                low = high = peak
            else:
                low = (elapsed + count - 1) // count if count else 0
                high = min(elapsed, peak)
            rows.append(dict(input=index, operation=op, **delta, peak_min_ns=low, peak_max_ns=high))
    return rows


class MemberWindows:
    """Bracket each request window with independent, cumulative device samples."""

    def __init__(self, cli, socket, timeout=30):
        self.requests = requests.Windows(cli, socket, timeout)
        self._command = [cli, "fs", "admin", socket, "member-io"]
        self._timeout = timeout
        self.members = []
        self._ready = True

    def _sample(self):
        try:
            data = subprocess.check_output(self._command, stderr=subprocess.DEVNULL, timeout=self._timeout)
            sample = json.loads(data, object_pairs_hook=archive.unique)
        except (OSError, ValueError, subprocess.SubprocessError):
            raise RuntimeError("member snapshot failed") from None
        check(sample)
        return sample

    @contextmanager
    def phase(self, name):
        require(self._ready, "unfinished member window")
        self._ready = False
        begin = self._sample()
        with self.requests.phase(name):
            yield
        end = self._sample()
        self.members.append(dict(name=name, begin=begin, end=end))
        self._ready = True

    def record(self, stats, names):
        require(self._ready, "unfinished member window")
        data = dict(windows=self.requests.rows, members=self.members, stats=stats)
        audit(data, names)
        return data


def audit(record, names, *, trailing_reads=0):
    require(isinstance(record, dict) and set(record) == {"windows", "members", "stats"},
            "unexpected member trial")
    names = tuple(names)
    stats = record["stats"].copy()
    final = stats.pop("member_io")
    check(final)
    windows = record["windows"]
    requests.audit(windows, stats, names, trailing_reads=trailing_reads)
    members = record["members"]
    require(isinstance(members, list) and len(members) == len(names), "wrong member window count")
    previous = None
    rows = []
    for name, req, interval in zip(names, windows, members, strict=True):
        require(isinstance(interval, dict) and set(interval) == {"name", "begin", "end"}
                and interval["name"] == name, "wrong member phase")
        a, b = interval["begin"], interval["end"]
        check(a)
        check(b)
        require(a["end_ns"] <= req["begin"]["started_ns"] <= req["end"]["sampled_ns"] <= b["begin_ns"],
                "member samples do not enclose callbacks")
        if previous is not None:
            difference(previous, a)
        rows.extend(dict(phase=name, **r) for r in difference(a, b))
        previous = b
    difference(previous, final)
    return rows


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path, help="one JSON object per mount, optional gzip")
    parser.add_argument("phases", nargs="+", help="expected phase names in order")
    args = parser.parse_args()
    try:
        rows = []
        for i, record in enumerate(archive.records(args.archive), 1):
            rows.extend(dict(mount=i, **r) for r in audit(record, args.phases))
        require(rows, "empty member archive")
    except (OSError, KeyError, IndexError, TypeError, ValueError, RuntimeError, OverflowError, AttributeError) as exc:
        parser.error(f"invalid member evidence ({type(exc).__name__})")
    writer = csv.DictWriter(sys.stdout, fieldnames=list(rows[0]), lineterminator="\n")
    writer.writeheader()
    writer.writerows(rows)


if __name__ == "__main__":
    main()
