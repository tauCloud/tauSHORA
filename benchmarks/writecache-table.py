#!/usr/bin/env python3
"""Print a dm-writecache table for an already provisioned conventional test export."""
import argparse
import os
from pathlib import Path
import stat


def block_queue(path):
    device = path.stat()
    if not stat.S_ISBLK(device.st_mode):
        raise ValueError(f"{path} is not a block device")
    number = f"{os.major(device.st_rdev)}:{os.minor(device.st_rdev)}"
    disk = Path("/sys/dev/block", number).resolve(strict=True)
    queue = (disk.parent if (disk / "partition").exists() else disk) / "queue"
    if (queue / "zoned").read_text().strip() != "none":
        raise ValueError(f"{path} requires a conventional block export")
    return number, int((disk / "size").read_text()), int((queue / "max_sectors_kb").read_text())


def table(origin, cache, profile):
    number, sectors, max_kib = block_queue(origin)
    cache_number, cache_sectors, _ = block_queue(cache)
    if number == cache_number or sectors < 8 or sectors % 8 or cache_sectors < 8:
        raise ValueError("invalid source or cache geometry for 4 KiB blocks")
    # Enough writeback blocks for four maximum-sized origin requests. Keep a
    # separate watermarks-only comparison so the two changes can be isolated.
    jobs = 128 if profile == "legacy" else max(128, min(4096, 4 * (max_kib // 4)))
    high, low = (70, 45) if profile == "early" else (90, 75)
    return (f"0 {sectors} writecache s {number} {cache_number} 4096 6 "
            f"high_watermark {high} low_watermark {low} writeback_jobs {jobs}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("origin", type=Path)
    parser.add_argument("cache_slice", type=Path)
    parser.add_argument("--profile", choices=("legacy", "window", "early"), required=True)
    args = parser.parse_args()
    print(table(args.origin, args.cache_slice, args.profile))
