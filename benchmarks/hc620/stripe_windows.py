"""Bracket device and FUSE windows with native RAID read counters."""

from contextlib import contextmanager
import json
import subprocess

import s6archive as archive
from s6guest import require
import s6member as member

STRIPE_TOTALS = ("member_reads", "cache_hits", "prefetched", "prefetch_dropped", "degraded", "retries")
STRIPE_SAMPLE = set(STRIPE_TOTALS) | {"begin_ns", "end_ns", "cached_bytes"}


def check_reads(sample):
    require(isinstance(sample, dict) and sample.keys() == STRIPE_SAMPLE and
            all(type(v) is int and 0 <= v < 2**64 for v in sample.values()) and
            0 < sample["begin_ns"] <= sample["end_ns"], "bad stripe sample")
    require(not sample["degraded"], "unexpected recovery read")


def read_rows(intervals, evidence, devices, names):
    """The stripe sample encloses the member sample, which encloses FUSE timing."""
    require(isinstance(intervals, list) and len(intervals) == len(names), "wrong stripe window count")
    previous = None
    rows = []
    for name, interval, m, req in zip(names, intervals, evidence["members"], evidence["windows"], strict=True):
        require(isinstance(interval, dict) and set(interval) == {"name", "before", "after"}
                and interval["name"] == m["name"] == name, "wrong stripe phase")
        before, after = interval["before"], interval["after"]
        check_reads(before)
        check_reads(after)
        require(before["end_ns"] <= m["begin"]["begin_ns"] <= m["end"]["end_ns"] <= after["begin_ns"],
                "stripe window does not enclose devices")
        if previous is not None:
            require(previous["end_ns"] <= before["begin_ns"] and all(
                    previous[k] <= before[k] for k in STRIPE_TOTALS), "regressed stripe counters")
        delta = {k: after[k] - before[k] for k in STRIPE_TOTALS}
        require(all(v >= 0 for v in delta.values()), "stripe counters decreased")
        data = [d for d in devices if d["phase"] == name and d["operation"] == "data_read"]
        rows.append(dict(phase=name, read_callbacks=req["end"]["request_read_count"],
                         read_hints=req["end"].get("request_read_hints", 0),
                         **delta, cache_before_bytes=before["cached_bytes"],
                         cache_after_bytes=after["cached_bytes"], data_read_calls=sum(d["calls"] for d in data),
                         data_read_bytes=sum(d["bytes"] for d in data)))
        previous = after
    return rows


class StripeWindows:
    """One live mount. The caller supplies the absolute admin socket path."""

    def __init__(self, cli, socket, names, timeout=60):
        self._names = tuple(names)
        self._args = [cli, "fs", "admin", socket, "stripe-reads"]
        self._timeout = timeout
        self._devices = member.MemberWindows(cli, socket, timeout)
        self._intervals = []

    def _read(self):
        raw = subprocess.check_output(self._args, stderr=subprocess.DEVNULL, timeout=self._timeout)
        sample = json.loads(raw, object_pairs_hook=archive.unique)
        check_reads(sample)
        return sample

    @contextmanager
    def phase(self, name):
        n = len(self._intervals)
        require(n < len(self._names) and name == self._names[n], "unexpected stripe phase")
        before = self._read()
        with self._devices.phase(name):
            yield
        self._intervals.append(dict(name=name, before=before, after=self._read()))

    def record(self, stats):
        evidence = self._devices.record(stats, self._names)
        read_rows(self._intervals, evidence, member.audit(evidence, self._names), self._names)
        return dict(evidence=evidence, reads=self._intervals)
