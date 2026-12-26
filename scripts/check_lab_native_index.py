#!/usr/bin/env python3
"""Check native index-page argument handling before any ublk device is opened."""

import argparse
import subprocess
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("lab", type=Path)
    lab = parser.parse_args().lab.resolve()
    flag = "--index-cache-pages"

    def expect(options, *errors, mode="--native"):
        # ID 0 fails before opening the control device even on the designated guest.
        volumes = ["vol", "meta"] if mode == "--xfs" else ["vol"]
        result = subprocess.run(
            [lab, "--disposable-vm", "0", *options, mode, *volumes, "absent-a", "absent-b"],
            check=False, capture_output=True, text=True, timeout=10
        )
        if result.returncode != 1 or not any(text in result.stderr for text in errors):
            raise AssertionError((result.args, result.returncode, result.stderr))

    guarded = ("requires the designated disposable QEMU VM", "lab device IDs must be 20..31")
    expect([], *guarded)
    for pages in ("1", "8192", "65536"):
        expect([flag, pages, "--member-metrics"], *guarded)
        expect(["--native-batch-mib", "4", flag, pages], *guarded, mode="--xfs")
    for pages in ("0", "65537"):
        expect([flag, pages], "expected --index-cache-pages in [1,65536]")
    for pages in ("-1", "1x", ""):
        expect([flag, pages], "invalid unsigned control argument")
    expect([flag, "32", flag, "64"], "--index-cache-pages requires one page count")
    expect([flag, "32"], "--index-cache-pages requires --native", mode="--block")


if __name__ == "__main__":
    main()
