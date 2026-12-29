#!/usr/bin/env python3
"""Reopen both writable namespaces with only two decoded index pages."""
import argparse
import os
from pathlib import Path
import runpy
import subprocess
import tempfile

from shorafs import mounted, require


history = runpy.run_path(str(Path(__file__).with_name("shorafs-version-history.py")))
cache = ["--index-cache-pages", "2"]


def prepare(bindir, root, version):
    fs, members = history["fixture"](bindir, root)
    subprocess.run([fs, "mkfs", "files", "--format", str(version),
                    "--metadata-pages", "1024", *members], check=True, timeout=240)
    return fs, members


def pairs(entries):
    return [(e.name, e.inode()) for e in entries]


def exercise(bindir, root, version):
    fs, members = prepare(bindir, root, version)
    point = root / "mnt"
    point.mkdir()
    folder = point / "before"
    later = point / "later"
    names = [f"{i:04}" + "x" * (251 if i % 2 else 5) for i in range(512)]
    source, target = folder / names[480], folder / names[490]
    with mounted(fs, members, point, *cache):
        folder.mkdir()
        for name in names:
            (folder / name).touch()
        source.write_bytes(b"source")
        target.write_bytes(b"victim")
        expected = {name: (folder / name).stat().st_ino for name in names}
        if version == 4:
            cut = history["command"](fs, point, "point")[0]["id"]

    # Start with a cold cache. Move entries beyond the first libc buffer.
    with mounted(fs, members[::-1], point, *cache):
        with os.scandir(folder) as entries, target.open("rb", buffering=0) as held:
            first = pairs([next(entries)])
            later.mkdir()
            source.replace(target)
            source.write_bytes(b"new")
            (folder / names[500]).rename(later / "moved")
            (folder / names[510]).unlink()
            require(first + pairs(entries) == list(expected.items()), "old directory changed")
            require(held.read() == b"victim" and os.fstat(held.fileno()).st_nlink == 0, "lost orphan")
        expected[target.name] = expected[source.name]
        expected[source.name] = source.stat().st_ino
        require(expected[source.name] != expected[target.name], "reused inode")
        moved = expected.pop(names[500])
        del expected[names[510]]
        history["sync"](point)

    subprocess.run([fs, "check", "files", *cache, *members], check=True, timeout=240)
    with mounted(fs, members, point, "--read-only", *cache):
        with os.scandir(folder) as entries:
            require(pairs(entries) == list(expected.items()), "wrong live directory")
        require((later / "moved").stat().st_ino == moved, "wrong destination")
        require(source.read_bytes() == b"new" and target.read_bytes() == b"source", "wrong live bytes")
        if version == 4:
            old = history["command"](fs, point, "list", cut, "/before")
            require(sorted(bytes.fromhex(e["name_hex"]).decode() for e in old) == names, "wrong cut")
            for path, data in ((source, b"source"), (target, b"victim")):
                saved = history["command"](fs, point, "read", cut, f"/before/{path.name}", 0, len(data))
                require(saved == data, "wrong historical bytes")
    print(f"PASS Format {version} mounted namespace with two index pages")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bindir", type=Path)
    args = parser.parse_args()
    if os.geteuid():
        parser.error("history requires UID 0, use unshare --map-root-user --mount --propagation private")
    for fmt in (3, 4):
        with tempfile.TemporaryDirectory(prefix="shorafs-scale-") as directory:
            exercise(args.bindir.resolve(), Path(directory), fmt)
