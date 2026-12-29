"""Validate complete Linux null_blk sequences and join fio, callback and member intervals."""

import argparse
import csv
from pathlib import Path
import sys

import s6archive as archive
import s6guest as guest
from s6guest import require
import s6matrix as matrix
import s6member as member
import s6sequence as sequence
import s6sequence_report as report
import s6zoned as zoned

RECORD = report.RECORD - {"image"} | {"members"}


def selected(args):
    filters = (args.layout, args.stack, args.mode, args.rep)
    return [case for rep in matrix.ROUNDS for case in zoned.order(rep)
            if all(k is None or k == v for k, v in zip(filters, case, strict=True))]


def audit(cases, expected):
    require(expected and len(cases) == len(expected), "wrong Linux trial count")
    explicit = "profile" in cases[0]
    fields = RECORD | {"profile"} if explicit else RECORD
    phases, devices = [], []
    for rec, key in zip(cases, expected, strict=True):
        layout, stack, mode, rep = key
        require(rec.keys() == fields and type(rec["rep"]) is int
                and (rec["layout"], rec["stack"], rec["mode"], rec["rep"]) == key, "unexpected trial")
        flags = zoned.options(layout, stack, mode)
        stats = rec["stats"].copy()
        if explicit:
            require(rec["profile"] == zoned.PROFILE and stats.get("band_close_auto") == 0,
                    "wrong explicit CLOSE policy")
            require(stats.get("immediate_band_close") == 1 if mode == "base" else "immediate_band_close" not in stats,
                    "wrong immediate CLOSE setting")
        else:
            # The archived base runs predate both the opt-out and automatic selection.
            require("band_close_auto" not in stats and "immediate_band_close" not in stats, "mixed CLOSE profiles")
            if mode == "base":
                flags.remove("--no-defer-band-close")
        require(rec["volume"] == zoned.volume(layout) and rec["options"] == flags, "wrong Linux configuration")
        require(rec["builds"].keys() == {"shora", "shorafs", "fio"} and all(map(report.digest, rec["builds"].values()))
                and rec["kernel"] and all(rec[k] == cases[0][k] for k in ("builds", "kernel", "fio_version")),
                "different binaries or kernel")
        evidence = {key: rec[key] for key in ("windows", "members", "stats")}
        rows = member.audit(evidence, sequence.NAMES)
        final = stats.pop("member_io")["inputs"]
        require(not any(op["failures"] for device in final for op in device.values()), "failed member attempts")
        require(stats["stage_tree_cache"] == int("--stage-tree-cache" in flags), "wrong edit cache")
        app = report.phase_rows(dict(rec, stats=stats), flags)
        # Physical counters include retries and metadata. The small
        # sequence must reach all members for each large write, make
        # physical reads and reclaim space after the separate warm pass.
        for name in ("warm", "seq-write"):
            writes = {r["input"] for r in rows if r["phase"] == name and
                      r["operation"] in ("data_write", "data_fua") and r["bytes"]}
            require(writes == set(range(4)), "missing physical data writes")
            require(any(r["calls"] for r in rows if r["phase"] == name and r["operation"] == "flush"),
                    "missing member flush")
        require(any(r["bytes"] for r in rows if r["phase"] == "seq-read" and r["operation"] == "data_read"),
                "missing physical reads")
        require(all(d["zone_reset"]["calls"] for d in final), "warm bands never reset")
        phases.extend(dict(layout=layout, **row) for row in app)
        devices.extend(dict(layout=layout, stack=stack, mode=mode, rep=rep, **row) for row in rows)
    return phases, devices


def native_reads(cases, expected):
    """Check the normal Linux sequence before joining the additional counter windows."""
    from stripe_windows import read_rows
    plain = [{k: v for k, v in case.items() if k != "reads"} for case in cases]
    _, devices = audit(plain, expected)
    result = []
    for case in cases:
        identity = {k: case[k] for k in ("layout", "stack", "mode", "rep")}
        related = [d for d in devices if all(d[k] == v for k, v in identity.items())]
        rows = read_rows(case["reads"], case, related, sequence.NAMES)
        result.extend(dict(identity, **r) for r in rows)
    return result


def summary(phases):
    result = []
    for layout in dict.fromkeys(row["layout"] for row in phases):
        part = [row for row in phases if row["layout"] == layout]
        result.extend(dict(layout=layout, **r) for r in report.summary(part))
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("input", type=Path)
    parser.add_argument("--layout", choices=matrix.LAYOUTS)
    parser.add_argument("--stack", choices=guest.STACKS)
    parser.add_argument("--mode", choices=zoned.MODES)
    parser.add_argument("--rep", type=int, choices=matrix.ROUNDS)
    outputs = parser.add_mutually_exclusive_group()
    outputs.add_argument("--summary", action="store_true")
    outputs.add_argument("--devices", action="store_true")
    outputs.add_argument("--reads", action="store_true",
                         help="expect S6R records with per-phase native read counters")
    args = parser.parse_args()
    try:
        cases = list(archive.records(args.input))
        if args.reads:
            rows = native_reads(cases, selected(args))
        else:
            phases, devices = audit(cases, selected(args))
            rows = devices if args.devices else summary(phases) if args.summary else phases
    except (OSError, KeyError, IndexError, TypeError, ValueError, RuntimeError, OverflowError, AttributeError) as exc:
        parser.error(f"invalid Linux sequence ({type(exc).__name__})")
    writer = csv.DictWriter(sys.stdout, fieldnames=list(rows[0]), lineterminator="\n")
    writer.writeheader()
    writer.writerows(rows)


if __name__ == "__main__":
    main()
