#!/usr/bin/env python3
"""Unprivileged, separate-process persistence and replacement acceptance test."""
import argparse
import hashlib
import itertools
import json
from pathlib import Path
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    binary = parser.parse_args().binary.resolve(strict=True)

    def run(*args):
        result = subprocess.run([str(binary), *map(str, args)], check=False,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        if result.returncode:
            raise RuntimeError(f"{args[0]} failed: {result.stderr.decode(errors='replace')}")
        return result.stdout

    with tempfile.TemporaryDirectory(prefix="taushora-file-acceptance-") as temp:
        root = Path(temp)
        for layout, width, tolerance in [("mirror", 2, 1), ("raid5", 3, 1), ("raid6", 4, 2)]:
            members = [root / f"{layout}-{i}" for i in range(width)]
            for member in members:
                run("file-create", member)
            run("file-array-create", layout, "acceptance", *members)
            run("file-volume-create", "block", "conventional", 2, *members)
            expected = bytes((i * 17 + 39) % 256 for i in range(4096))
            source = root / "payload"
            source.write_bytes(expected)
            run("file-write", "block", 2, source, *reversed(members))
            assert run("file-read", "block", 2, 8, *members) == expected
            info = json.loads(run("file-inspect", *members))
            assert info["healthy"] and not info["writable"]
            old = members[0]
            old_digest = hashlib.sha256(old.read_bytes()).digest()
            new = root / f"{layout}-replacement"
            run("file-create", new)
            run("file-replace", 0, new, *members[1:])
            members[0] = new
            run("file-step", *members)
            info = json.loads(run("file-inspect", *members))
            assert info["maintenance"] is not None
            run("file-resume", *reversed(members))
            info = json.loads(run("file-inspect", old, *members))
            assert info["healthy"] and info["membership_epoch"] == 1
            # Starting the next job before a foreground commit retains a page
            # from the completed replacement; reopening must select the new job.
            run("file-repair", *members)
            run("file-step", *members)
            run("file-resume", *members)
            for lost in itertools.combinations(range(width), tolerance):
                surviving = [member for i, member in enumerate(members) if i not in lost]
                assert run("file-read", "block", 2, 8, *surviving) == expected
            assert hashlib.sha256(old.read_bytes()).digest() == old_digest
            assert run("file-read", "block", 2, 8, old, *members) == expected
            print(f"PASS {layout}: process restart, replacement, repair, {tolerance}-member loss")


if __name__ == "__main__":
    main()
