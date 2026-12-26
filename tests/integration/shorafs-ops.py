#!/usr/bin/env python3
"""Cross-process, offline filesystem operations with no FUSE or external cache."""
import argparse
import fcntl
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile


def exercise(bindir, array_format, version):
    with tempfile.TemporaryDirectory(prefix="shorafs-ops-") as root:
        def run(*args, ok=True, program="shora"):
            result = subprocess.run([bindir / program, *map(str, args)], cwd=root, capture_output=True, timeout=60)
            if result.returncode != (0 if ok else 1):
                raise AssertionError((args, result.returncode, result.stdout, result.stderr))
            return result.stdout

        def fs(*args, **kwargs):
            return json.loads(run("fs", *args, **kwargs))

        def snapshot():
            contents = []
            for name in files:
                with (Path(root) / name).open("rb") as f:
                    contents.append(hashlib.file_digest(f, "sha256").digest())
            return contents

        files = ["a", "b", "c", "d"]
        for name in files:
            run("native-member-create", name, 1, 16, 32, 4096)
        run("native-array-create", "raid10", "offline", 8, "--format", array_format, *files)
        run("native-volume-create", "data", 6, *files)
        run("native-volume-create", "blank", 1, *files)
        run("mkfs", "data", "--format", version, "--metadata-pages", 96, *files, program="shorafs")
        before = snapshot()
        state = fs("status", "data", *reversed(files))
        assert state["array_format"] == array_format and state["fs_format"] == version
        assert state["layout"] == "raid10" and state["members"] == state["supplied"] == 4
        assert state["redundancy_restored"] and not state["rebuilding"] and not state["maintenance"]
        assert state["zones"] == 6 and state["capacity_bytes"] == 12 << 20
        assert state["metadata_pages"] == 96 and not state["live_bytes"] and not state["inodes"]
        clean = fs("fsck", "data", *files)
        assert clean["clean"] and clean["complete"] and clean["transaction"]
        assert clean["fs_format"] == version and not clean["findings"] and not clean["repaired"]
        assert clean == fs("fsck", "data", "--repair", *files)
        assert clean == fs("fsck", "data", *files[1:])
        missing = fs("fsck", "blank", "--repair", *files, ok=False)
        assert not missing["complete"] and not missing["clean"] and missing["findings"] and not missing["repaired"]
        for args in ((), ("fsck",), ("status", "blank", *files), ("bogus", "data", *files),
                     ("fsck", "data", "--repair"), ("status", "data", "--repair", *files),
                     ("fsck", "data", "--fix", *files), ("fsck", "data", *files, "--repair")):
            run("fs", *args, ok=False)
        with (Path(root) / "b").open("rb+") as owner:
            fcntl.flock(owner, fcntl.LOCK_EX)
            run("fs", "fsck", "data", "--repair", *files, ok=False)
        assert snapshot() == before, "offline probes or no-op repair altered a member"
        print(f"PASS RAID10 v{array_format} Format {version} offline status, fsck, busy owner and no-op repair")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bindir", type=Path)
    args = parser.parse_args()
    for version in (2, 3):
        exercise(args.bindir.resolve(), version + 6, version)


if __name__ == "__main__":
    main()
