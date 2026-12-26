"""Summarize the archived six-round pairs or rebuild both probes in a temporary directory."""

import argparse
import csv
import io
import math
from pathlib import Path
from statistics import median
import subprocess
import sys
from tempfile import TemporaryDirectory

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
ARCHIVE = HERE / "results/s6-parallel-reads.csv"
KEY = "t1 workload depth build hint".split()
METRICS = "iops p99_ms max_ms hold_p99_ms peak members plans prefetched hits tier_eligible tier_hits ram_hits".split()
MEMBERS = ["r0", "r1", "r2", "r3"]
PROBE = ["rep", "t1", "workload", "depth", "hint", *METRICS, *MEMBERS]
FIELDS = ["run", "build", *PROBE]
# Drop only the follower case. If the policy changes, review it before rerunning.
FOLLOWER = """                    else if (slot.k == key)
                    {
                        lock.unlock();
                        test_point("read.join", key.zone);
                        slot.sequence.wait(token);
                        return;
                    }
"""


def compile_probes(directory, library):
    source = (ROOT / "src/array/stripe_read.cpp").read_text()
    if source.count(FOLLOWER) != 1:
        raise ValueError("unexpected read.join policy")
    control = directory / "separate.cpp"
    control.write_text(source.replace(FOLLOWER, ""))
    common = ["g++", "-std=c++20", "-Werror", "-Wall", "-Wextra", "-Iinclude"]
    flags = ["-m64", "-fvisibility=hidden", "-fvisibility-inlines-hidden", "-O3", "-DNDEBUG", "-Isrc/array"]
    policy = directory / "separate.o"
    probe = directory / "probe.o"
    subprocess.run([*common, *flags, "-c", control, "-o", policy], cwd=ROOT, check=True)
    subprocess.run([*common, "-O2", "-pthread", "-c", HERE / "shorafs-parallel-reads.cpp", "-o", probe],
                   cwd=ROOT, check=True)
    # Link before the archive so the control TU replaces the original one.
    for build, extra in (("joined", []), ("separate", [policy])):
        subprocess.run(["g++", "-pthread", probe, *extra, library, "-o", directory / build], check=True)


def parse(stream, fields):
    reader = csv.DictReader(stream)
    if reader.fieldnames != fields:
        raise ValueError("unexpected CSV header")
    for row in reader:
        if None in row or None in row.values():
            raise ValueError(f"bad CSV width on line {reader.line_num}")
        yield row


def measure(library):
    with TemporaryDirectory() as temp:
        directory = Path(temp)
        compile_probes(directory, library.resolve(strict=True))
        for rep in range(1, 7):
            order = ("separate", "joined") if rep % 2 else ("joined", "separate")
            for build in order:
                result = subprocess.run([directory / build, str(rep)], check=True,
                                        stdout=subprocess.PIPE, text=True, timeout=180)
                for row in parse(io.StringIO(result.stdout), PROBE):
                    if row["rep"] != str(rep):
                        raise ValueError("wrong repetition")
                    yield dict(run="fresh", build=build, **row)


def validate(row):
    t1, workload, depth, build, hint = (row[k] for k in KEY)
    if (t1 not in ("0", "1") or depth not in ("1", "32") or build not in ("joined", "separate")
            or hint not in ("0", "1") or workload not in ("cold", "packed", "replay", "pinned")
            or (workload == "replay" and t1 != "1") or row["rep"] not in ("1", "2", "3", "4", "5", "6")):
        raise ValueError("unknown experimental condition")
    iops, p99, maximum, hold = (float(row[k]) for k in METRICS[:4])
    if not (0 < iops < math.inf and 0 <= hold <= p99 <= maximum < math.inf):
        raise ValueError("invalid timing")
    n = {k: int(row[k]) for k in METRICS[4:] + MEMBERS}
    if min(n.values()) < 0 or max(n.values()) > 256 or sum(n[k] for k in MEMBERS) != n["members"]:
        raise ValueError("inconsistent read counts")
    if not (bool(n["peak"]) == bool(n["members"]) and n["peak"] <= min(4, int(depth))):
        raise ValueError("invalid concurrency")
    if (n["prefetched"] > min(n["plans"], n["members"]) or n["plans"] > 256 * int(hint)
            or n["tier_eligible"] != 256 * int(t1) * (workload != "pinned")
            or n["tier_hits"] != 256 * (workload == "replay") or n["ram_hits"] != 256 * (workload == "pinned")):
        raise ValueError("inconsistent cache or hint counters")
    if workload in ("pinned", "replay") and (n["members"] or n["plans"]):
        raise ValueError("bypassed cache")
    if workload == "cold" and (n["members"] != 256 or n["prefetched"] != 256 * int(hint)):
        raise ValueError("unexpected cold path")
    if workload == "packed" and n["members"] < 16:
        raise ValueError("missing packed reads")


def summarize(rows):
    groups = {}
    for row in rows:
        validate(row)
        key = tuple(row[k] for k in KEY)
        samples = groups.setdefault(key, {})
        if row["rep"] in samples:
            raise ValueError(f"duplicate trial {key}")
        samples[row["rep"]] = row
    if len(groups) != 56 or any(len(group) != 6 for group in groups.values()):
        raise ValueError("incomplete matrix")
    result = []
    for key, samples in sorted(groups.items()):
        values = samples.values()
        metrics = [round(median(float(row[k]) for row in values), 4) for k in METRICS]
        reads = [int(row["members"]) for row in values]
        result.append([*key, *metrics, min(reads), max(reads)])
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--csv", type=Path, help="raw input, or new raw output file with --measure")
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--run", choices=["first", "rerun", "fresh"], help="default: rerun")
    group.add_argument("--measure", type=Path, help="path to a matching release libtau_shora.a")
    args = parser.parse_args()
    if args.measure:
        if not args.csv or args.csv.exists():
            parser.error("--measure needs --csv pointing to a new file")
        rows = list(measure(args.measure))
        summary = summarize(rows)
        with args.csv.open("x", newline="") as stream:
            writer = csv.DictWriter(stream, FIELDS, lineterminator="\n")
            writer.writeheader()
            writer.writerows(rows)
    else:
        with (args.csv or ARCHIVE).open(newline="") as stream:
            rows = list(parse(stream, FIELDS))
        runs = {r["run"] for r in rows}
        if runs not in ({"first", "rerun"}, {"fresh"}):
            parser.error("expected both archive runs or one fresh run")
        summaries = {name: summarize(r for r in rows if r["run"] == name) for name in runs}
        selected = args.run or ("fresh" if "fresh" in runs else "rerun")
        if selected not in runs:
            parser.error("run not present")
        summary = summaries[selected]
    writer = csv.writer(sys.stdout, lineterminator="\n")
    writer.writerow(KEY + METRICS + ["min_reads", "max_reads"])
    writer.writerows(summary)


if __name__ == "__main__":
    main()
