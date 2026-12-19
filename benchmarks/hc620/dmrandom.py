"""4 KiB timed workloads on a populated, cached dm-zoned filesystem."""
import math

import acceptance as a
from media import require

DEPTHS = (1, 32)
DIRECTIONS = ("randread", "randwrite")


def options(depth, rw):
    require(depth in DEPTHS and rw in DIRECTIONS, "unexpected random workload")
    return dict(ioengine="libaio", direct="1", iodepth=str(depth), numjobs="1", bs="4k",
                rw=rw, size="32G", randrepeat="1", randseed="47011", lat_percentiles="1",
                percentile_list="50:95:99:99.9", allow_file_create="0", time_based="1",
                runtime="60", ramp_time="10")


def cases(prefix):
    for depth in DEPTHS:
        for rw in DIRECTIONS:
            yield f"{prefix}-{rw}-qd{depth}", depth, rw


def sample(result, name, depth, rw):
    expected = options(depth, rw)
    job, = result["jobs"]
    require(job["jobname"] == name + "-FILE" and job["error"] == 0, "wrong job or fio error")
    actual = {**result.get("global options", {}), **job["job options"]}
    actual.pop("filename", None)
    require(expected == actual, "unexpected random fio options")
    direction = rw.removeprefix("rand")
    stat = job[direction]
    other = job["write" if direction == "read" else "read"]
    require(other["io_bytes"] == 0 and stat["io_bytes"] > 0 and stat["io_bytes"] % 4096 == 0,
            "wrong direction or incomplete random I/O")
    # At the end of ramp_time, fio can have one queue of submitted I/O in flight.
    require(0 <= stat["io_bytes"] // 4096 - stat["total_ios"] <= depth, "byte count outside queue bound")
    runtime = a.number(stat["runtime"], "runtime")
    require(runtime >= 60000, "short measurement")
    iops = a.number(stat["iops"], "IOPS")
    require(math.isclose(iops, stat["total_ios"] * 1000 / runtime, abs_tol=0.00001),
            "inconsistent IOPS")
    lat = stat["lat_ns"]
    percentiles = [a.number(lat["percentile"][f"{p:.6f}"], "latency") / 1e6 for p in (50, 95, 99, 99.9)]
    require(sorted(percentiles) == percentiles, "unordered latencies")
    return dict(iops=iops, MiB_s=stat["io_bytes"] * 1000 / runtime / a.MIB,
                mean_ms=a.number(lat["mean"], "mean latency") / 1e6,
                **dict(zip(("p50_ms", "p95_ms", "p99_ms", "p999_ms"), percentiles, strict=True)),
                max_ms=a.number(lat["max"], "max latency") / 1e6)
