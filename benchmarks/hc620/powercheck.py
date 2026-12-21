"""Validate a witness and cold HDD readback. Never opens a device or switches power."""
import argparse
import json
from pathlib import Path
import re


def require(ok, reason):
    if not ok:
        raise ValueError(reason)


def check(witness, recovery):
    require(witness["event"] == "physical-cut" and witness["outside_power_domain"] is True,
            "independent physical-cut witness required")
    require(witness["run"] and witness["run"] == recovery["run"] and
            witness["array"] and witness["array"] == recovery["array"], "test identity mismatch")
    require(witness["boot"] and recovery["boot"] and recovery["boot"] != witness["boot"],
            "expected cold boot")
    require(recovery["cache_attached"] is False and recovery["scrub"] == "pass",
            "HDD-only scrub required")
    require(len(set(witness["members"])) == len(witness["members"]) == 4 and
            witness["members"] == recovery["members"], "member order changed")
    require(len(witness["wp"]) == len(recovery["wp_before_repair"]) == 4, "four member WPs required")
    differences = []
    for base, physical in zip(witness["wp"], recovery["wp_before_repair"], strict=True):
        require(type(base) is int and type(physical) is int and 0 <= base <= physical <= 65536,
                "invalid or regressed member WP")
        differences.append(physical-base)
    require(any(differences), "no advanced write pointer observed")
    stripe = witness["stripe_blocks"]
    require(stripe in (32, 48, 64), "expected four-member 64 KiB stripe units")
    acknowledged = {}
    frontier = 0
    types = set()
    for record in witness["ack"]:
        lba = record["lba"]
        require(type(lba) is int and lba == frontier and record["op"] in ("flush", "fua"),
                "acknowledged probe must append contiguous, non-overwritten blocks")
        hashes = record["sha256"]
        require(hashes and all(re.fullmatch("[0-9a-f]{64}", h) for h in hashes), "bad witness hash")
        for h in hashes:
            acknowledged[str(frontier)] = h
            frontier += 1
        types.add(record["op"])
    require(types == {"flush", "fua"} and frontier % stripe, "missing barrier or partial stripe")
    require(recovery["durable_blocks"] >= frontier, "durable frontier behind witness")
    require(all(recovery["sha256"].get(k) == h for k,h in acknowledged.items()),
            "acknowledged block missing or changed")
    return dict(verified_blocks=frontier, advanced_by=differences)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("witness", type=Path)
    parser.add_argument("recovery", type=Path)
    args = parser.parse_args()
    try:
        print(json.dumps(check(json.loads(args.witness.read_text()), json.loads(args.recovery.read_text()))))
    except (ValueError, TypeError, KeyError, OSError) as exc:
        parser.error(str(exc))
