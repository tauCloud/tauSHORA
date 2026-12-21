"""Unbound long-run profiles and checks. No provisioning or device selection."""
from collections import Counter
import math

import acceptance
from media import require


def profile(layout, stack):
    """64 GiB raw across layouts, with additional Btrfs headroom on RAID10."""
    require(layout in acceptance.LAYOUTS and stack in ("raw", "btrfs"), "unknown long profile")
    require(stack == "raw" or layout == "raid10", "filesystem size only qualified on RAID10")
    return (64 if stack == "raw" else 48) << 30


def members(lines, count=4):
    """Sparse inclusive nanosecond bucket bounds, ordered by member argument."""
    seen = set()
    for line in lines:
        if not line.startswith("member_latency "):
            continue
        _, slot, op, *entries = line.split()
        slot = int(slot.removeprefix("slot="))
        op = op.removeprefix("op=")
        require(0 <= slot < count and op in ("read", "write", "flush") and (slot, op) not in seen,
                "unknown or duplicate ring histogram")
        seen.add((slot, op))
        hist = Counter()
        for pair in entries:
            high, n = map(int, pair.split("="))
            require(0 <= high < 1 << 64 and n > 0 and high not in hist, "invalid ring bin")
            hist[high] = n
        if not hist:
            continue
        def percentile(q):
            remaining = (sum(hist.values()) * q + 999) // 1000
            for high in sorted(hist):
                remaining -= hist[high]
                if remaining <= 0:
                    return high
        yield dict(slot=slot, op=op, n=sum(hist.values()), p50_ns_upper=percentile(500),
                   p99_ns_upper=percentile(990), p999_ns_upper=percentile(999), max_ns_upper=max(hist))
    require(len(seen) == count*3, "incomplete member metrics")


def foreground(latencies, elapsed):
    require(latencies and min(latencies) > 0 and elapsed >= sum(latencies), "invalid foreground samples")
    samples = sorted(latencies)
    return dict(elapsed_ns=elapsed, reads=len(samples), read_4k_p99_ns=samples[math.ceil(.99*len(samples))-1],
                read_4k_max_ns=samples[-1])
