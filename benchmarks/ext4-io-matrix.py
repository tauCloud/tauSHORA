"""fio workload for an existing, dedicated 8 MiB scratch range.

The first reads use data seeded before attaching the cache. The final random read
follows a complete overwrite of the working set. Latency covers submission through
completion. The fsync case also records fio's separate sync latency distribution.
"""
import json
import subprocess

MIB = 1024 * 1024
SIZE = 8 * MIB


def run_matrix(fio, target, label, emit, offset=0, seconds=8):
    scenarios = [
        ("clean-random-read", "randread", "4k", 1),
        ("clean-random-read", "randread", "4k", 32),
        ("sequential-read", "read", "128k", 1),
        ("random-write", "randwrite", "4k", 1),
        ("random-write", "randwrite", "4k", 32),
        ("random-write-fsync", "randwrite", "4k", 1),
        ("mixed-70r30w", "randrw", "4k", 32),
        ("sequential-write", "write", "128k", 1),
        ("seed-written-set", "write", "128k", 1),
        ("read-after-write", "randread", "4k", 32),
    ]
    for name, rw, bs, qd in scenarios:
        args = [*fio, "--name=" + name, "--filename=" + str(target),
                "--offset=" + str(offset), "--size=" + str(SIZE), "--allow_file_create=0",
                "--ioengine=libaio", "--direct=1", "--thread=1", "--numjobs=1",
                "--bs=" + bs, "--rw=" + rw, "--iodepth=" + str(qd),
                "--randseed=87131", "--lat_percentiles=1", "--percentile_list=50:99",
                "--eta=never", "--output-format=json"]
        if name != "seed-written-set":
            args.extend(["--time_based=1", "--runtime=" + str(seconds), "--ramp_time=1"])
        if rw in ("write", "randwrite", "randrw"):
            args.append("--end_fsync=1")
        if name == "mixed-70r30w":
            args.append("--rwmixread=70")
        if name == "random-write-fsync":
            args.append("--fsync=1")
        result = subprocess.run(args, capture_output=True, text=True, timeout=180, check=False)
        if result.returncode:
            raise RuntimeError(f"{label} {name}: {result.stderr} {result.stdout[-1500:]}")
        report = json.loads(result.stdout)
        job, = report["jobs"]
        if job["error"]:
            raise RuntimeError(f"{label} {name}: fio error {job['error']}")
        stats = {}
        for direction in ("read", "write", "sync"):
            part = job.get(direction, {})
            if not part.get("total_ios"):
                continue
            pct = part["lat_ns"].get("percentile", {})
            stats[direction] = dict(ios=part["total_ios"], iops=part.get("iops"),
                                    kib_s=part.get("bw"), p50_us=pct.get("50.000000", 0) / 1000,
                                    p99_us=pct.get("99.000000", 0) / 1000)
        emit("fio", mode=label, scenario=name, rw=rw, bs=bs, qd=qd, bytes=SIZE,
             version=report["fio version"], elapsed_s=job["job_runtime"]/1000,
             depth=job.get("iodepth_level"), stats=stats)
