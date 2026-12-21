"""Unbound fio jobs for the S1.5-C RAID10 conventional export experiment."""
from dataclasses import dataclass
import math

from media import require

MIB = 1 << 20
MODES = ("off", "cache", "early")
SLOTS = 16384
LARGE_SLOTS = 960 * 1024


@dataclass(frozen=True)
class Job:
    phase: str
    rw: str
    offset: int  # MiB
    length: int  # MiB, one permutation
    depth: int = 32
    kib: int = 4
    pattern: int = 0

    def options(self):
        opts = dict(ioengine="libaio", direct="1", numjobs="1", iodepth=str(self.depth),
                    bs=f"{self.kib}k", rw=self.rw, offset=f"{self.offset}M",
                    size=f"{self.length}M", io_size=f"{self.length}M", allow_file_create="0",
                    lat_percentiles="1", percentile_list="50:95:99:99.9",
                    randrepeat="1", randseed="47011", end_fsync="0")
        if self.rw.startswith("rand"):
            opts["random_generator"] = "lfsr"
        if self.pattern:
            opts["buffer_pattern"] = f"0x{self.pattern:02x}"
        if self.rw == "randrw":
            opts["rwmixread"] = "70"
        return opts

    def template(self, name):
        lines = ["[global]", *(f"{k}={v}" for k, v in self.options().items()),
                 "", f"[{name}]", "filename=@EXPORT@"]
        return "\n".join(lines) + "\n"


def probes(label, offset):
    for depth in (1, 32):
        for state in ("first", "repeat"):
            yield Job(f"{label}-{state}-{depth}", "randread", offset, 4, depth)
        offset += 8


def small():
    yield Job("half-fill", "write", 0, 256, 16, 1024, 17)
    yield Job("bulk-read", "read", 0, 128, 16, 1024)
    yield from probes("half", 16)
    yield Job("half-write", "randwrite", 64, 8, 1, pattern=34)
    yield Job("high-fill", "write", 256, 224, 16, 1024, 51)
    yield from probes("high", 304)
    yield Job("high-write", "randwrite", 336, 8, 1, pattern=68)
    yield Job("high-queue", "randwrite", 352, 16, pattern=85)
    # One full 512 MiB physical segment of appends. Overwrite all but the
    # last 16 MiB of live data before filling the second segment.
    yield Job("pressure", "randwrite", 0, 256, pattern=102)
    yield Job("saturated", "randwrite", 256, 208, pattern=119)
    yield from probes("hot", 80)
    yield Job("hot-write", "randwrite", 0, 8, 1, pattern=136)
    yield Job("pre-gc", "randwrite", 8, 40, pattern=153)
    # The first foreground request must make room. Use the GC counters
    # to locate cursor progress and actual reclamation in later jobs.
    yield Job("gc-live", "randwrite", 0, 256, pattern=170)
    yield Job("after-gc", "randwrite", 256, 208, pattern=187)
    yield Job("refill", "randwrite", 0, 32, pattern=204)
    yield Job("gc-stale", "randwrite", 0, 128, pattern=221)
    yield Job("mixed", "randrw", 0, 16, pattern=221)


def large():
    # 15 GiB of random 64 KiB requests populate a 16 GiB logical volume.
    # The cache still accounts for each 4 KiB record individually.
    for i in range(4):
        yield Job(f"fill-{i+1}", "randwrite", i * 3840, 3840, 32, 64, 17 * (i+1))
        yield from probes(f"pass-{i+1}", 64 + i * 128)
    yield Job("hot-write", "randwrite", 0, 8, 1, pattern=85)
    yield Job("hot-queue", "randwrite", 8, 256, pattern=102)
    yield Job("mixed", "randrw", 8, 16, pattern=102)


def cases():
    for rep in range(3):
        for mode in MODES[rep:] + MODES[:rep]:
            yield f"{mode}-{rep+1}", mode, SLOTS if mode != "off" else 0, 512, list(small())
    yield "large-1", "early", LARGE_SLOTS, 16384, list(large())


def directions(work):
    return ("read", "write") if work.rw == "randrw" else (work.rw.removeprefix("rand"),)


def validate(result, name, work):
    job, = result["jobs"]
    require(job["jobname"] == name and job["error"] == 0, "failed job or wrong name")
    actual = {**result.get("global options", {}), **job["job options"]}
    for key in ("filename", "write_lat_log"):
        actual.pop(key, None)
    require(actual == work.options(), "changed fio options")
    size = 0
    for op in directions(work):
        s = job[op]
        require(s["io_bytes"] == s["total_ios"] * work.kib * 1024 > 0, "wrong I/O length")
        size += s["io_bytes"]
        p = [s["lat_ns"]["percentile"][f"{n:.6f}"] for n in (50, 95, 99, 99.9)]
        require(p == sorted(p) and p[0] > 0 and math.isfinite(p[-1]), "invalid latency")
        require(s["runtime"] > 0 and math.isclose(s["iops"], 1000 * s["total_ios"] / s["runtime"],
                                                   abs_tol=0.00001), "invalid rate")
    require(size == work.length * MIB, "short job")


def acceptance_cases():
    """Three matched rounds per mode at both sizes. Keep historical IDs separate."""
    for rep in range(3):
        for large_volume in (False, True):
            for mode in MODES[rep:] + MODES[:rep]:
                scale = "large" if large_volume else "small"
                slots = LARGE_SLOTS if large_volume else SLOTS
                yield (f"{scale}-{mode}-{rep+1}", mode, slots if mode != "off" else 0,
                       16384 if large_volume else 512, list(large() if large_volume else small()))
