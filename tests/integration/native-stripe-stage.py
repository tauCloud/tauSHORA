#!/usr/bin/env python3
"""Exercise the native CLI with disposable direct-I/O stripe staging."""

import argparse
import json
from pathlib import Path
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    binary = parser.parse_args().binary.resolve(strict=True)

    def run(*args, reject=False):
        result = subprocess.run([binary, *map(str, args)], capture_output=True)
        if bool(result.returncode) != reject:
            raise RuntimeError(f"{args[0]} returned {result.returncode}: {result.stderr.decode(errors='replace')}")
        return result.stdout

    with tempfile.TemporaryDirectory(prefix="shora-raid-stage-") as tmp:
        root = Path(tmp)
        for slots in (1, 64, 786431, (1 << 27) - 1):
            plan = json.loads(run("cache-file-plan", slots))
            assert plan == {
                "mode": "disposable-write-through", "slots": slots,
                "payload_bytes": 4096 * slots, "media_bytes": 8192 * (slots + 1),
                "file_bytes": 8192 * (slots + 2),
            }
            if slots <= 64:
                path = root / f"tier-{slots}"
                assert json.loads(run("cache-file-create", path, slots)) == plan
                assert path.stat().st_size == plan["file_bytes"]
                before = path.read_bytes()
                run("cache-file-create", path, slots, reject=True)
                assert path.read_bytes() == before
        unused = root / "invalid"
        for slots in (0, -1, "1x", 1 << 27, (1 << 64) - 1):
            run("cache-file-plan", slots, reject=True)
            run("cache-file-create", unused, slots, reject=True)
        run("cache-file-plan", unused, 8, reject=True)
        assert not unused.exists()
        for layout, width in (("raid0", 4), ("raid10", 2), ("raid5", 3), ("raid6", 2)):
            members = [root / f"{layout}-{i}" for i in range(4)]
            for member in members:
                run("native-member-create", member, 2, 8)
            run("native-array-create", layout, "test", 4, "--stripe-unit-kib", 128, *members)
            run("native-volume-create", "data", 2, *members)
            source, stage = root / "payload", root / f"{layout}-stage"
            stripe = 128 * 1024 * width
            payload = bytes(range(256)) * (stripe // 256 - 2)
            source.write_bytes(payload)
            args = ("--stripe-stage", stage, 524288, *members)
            stats = json.loads(run("native-write", "data", 0, source, *args))
            assert stage.stat().st_size == 524288 + 8192
            assert stats["stripe_staged_bytes"] == len(payload)
            assert stats["stripe_stage_errors"] == stats["stripe_stage_corrupt"] == 0
            assert stats["stripe_stage_writes"] == stats["stripe_stage_reads"] == stripe // 65536

            # Existing paths must never be truncated or reopened as scratch.
            offset = len(payload) // 512
            before = stage.read_bytes()
            run("native-write", "data", offset, source, *args, reject=True)
            assert stage.read_bytes() == before
            stage.unlink()
            assert run("native-read", "data", 0, offset, *reversed(members)) == payload
            run("native-scrub", *members)

            # Seal the old tail and add a whole stripe, leaving no residual.
            source.write_bytes(bytes(512 + stripe))
            stats = json.loads(run("native-write", "data", offset, source, *args))
            assert stats["stripe_staged_bytes"] == stats["stripe_stage_writes"] == 0
            assert stats["stripe_bypass_bytes"] == 512 + stripe
            stage.unlink()
            assert run("native-read", "data", 0, 2 * stripe // 512, *members) == payload + bytes(512 + stripe)
            print(f"PASS {layout}: direct scratch, cache-free restart, full-stripe bypass")


if __name__ == "__main__":
    main()
