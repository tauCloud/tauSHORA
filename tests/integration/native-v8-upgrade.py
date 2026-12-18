#!/usr/bin/env python3
"""Manual cross-version test. Use the pre-S1.5 CLI at 0959f6a and the candidate CLI.

All members are new sparse files. Rebuilding 920+ zones publishes many checkpoints,
so run this separately from the short file tests.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import subprocess
import tempfile


def check_case(old, current, layout, initial, growth):
    zones = initial + growth
    members = ["a", "b"] if layout == "mirror" else ["a", "b", "c", "d"]
    with tempfile.TemporaryDirectory(prefix="taushora-v8-upgrade-") as directory:
        def run(binary, *args, check=True):
            result = subprocess.run([binary, *map(str, args)], cwd=directory, capture_output=True)
            if check and result.returncode:
                raise RuntimeError(f"{layout} {zones} {args[0]}: {result.stderr.decode(errors='replace')}")
            return result

        for member in [*members, "spare"]:
            run(old, "native-member-create", member, 1, 950, 256 if layout == "mirror" else 512)
        run(old, "native-array-create", layout, "upgrade", initial, *members)
        run(old, "native-volume-create", "data", initial, *members)
        if growth:
            run(old, "native-grow-pool", growth, *members)
            run(old, "native-grow-volume", "data", growth, *members)
        data = bytes(range(256)) * 512
        (Path(directory) / "source").write_bytes(data)
        run(old, "native-write", "data", 0, "source", *members)
        survivors = members[1:]
        read = ("native-read", "data", 0, len(data) // 512)
        assert run(old, *read, *survivors).stdout == data
        replace = ("native-replace", 0, "spare", *survivors)
        refusal = run(old, *replace, check=False)
        assert refusal.returncode and b"rebuilding metadata reserve" in refusal.stderr, refusal.stderr

        budget = json.loads(run(current, "native-inspect", *survivors).stdout)["checkpoint_budget"]
        assert budget["fits"] and budget["replacement_bytes"] == 4096
        assert budget["required_bytes"] <= budget["limit_bytes"] == 192 * 1024
        run(current, *replace)
        run(current, "native-resume", "spare", *survivors)
        state = json.loads(run(current, "native-inspect", "spare", *survivors).stdout)
        assert state["redundancy_restored"] and state["rebuild"] is None
        # Drop another original member. In a mirror the spare is now the only source.
        assert run(current, *read, "spare", *survivors[1:]).stdout == data
        print(f"PASS {layout} {initial}+{growth}: old refusal, {budget['required_bytes']} bytes reserved, "
              "replacement complete, degraded read matched", flush=True)


def main():
    if not __debug__:
        raise SystemExit("requires Python assertions")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("old", type=Path, help="shora built at 0959f6a")
    parser.add_argument("current", type=Path, help="shora containing the S1.5 budget fix")
    parser.add_argument("--jobs", type=int, default=1)
    args = parser.parse_args()
    old = args.old.resolve(strict=True)
    current = args.current.resolve(strict=True)
    cases = [("mirror", 920, 1), ("mirror", 921, 0), ("mirror", 930, 0), ("mirror", 940, 0),
             ("raid5", 921, 0), ("raid6", 921, 0), ("raid10", 921, 0)]
    with ThreadPoolExecutor(max_workers=args.jobs) as executor:
        futures = [executor.submit(check_case, old, current, *case) for case in cases]
        for future in futures:
            future.result()


if __name__ == "__main__":
    main()
