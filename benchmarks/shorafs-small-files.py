#!/usr/bin/env python3
"""Compare single-client 16 KiB file operations in two directories."""
import argparse
from contextlib import nullcontext
import os
import tempfile
import time


DATA = b"x" * 16384


def measure(parent, count, rounds, existing):
    work = nullcontext(parent) if existing else tempfile.TemporaryDirectory(dir=parent, prefix="small-files-")
    with work as folder:
        if existing:
            with os.scandir(folder) as entries:
                paths = []
                for entry in entries:
                    if not entry.is_file(follow_symlinks=False) or entry.stat().st_size != len(DATA):
                        raise ValueError(f"expected a regular 16 KiB file at {entry.path}")
                    paths.append(entry.path)
            if len(paths) != count:
                raise ValueError(f"expected {count} files in {folder}, found {len(paths)}")
        else:
            paths = [os.path.join(folder, str(i)) for i in range(count)]

        def create():
            for path in paths:
                fd = os.open(path, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600)
                try:
                    if os.write(fd, DATA) != len(DATA):
                        raise RuntimeError(f"short write to {path}")
                finally:
                    os.close(fd)

        def read():
            for path in paths:
                fd = os.open(path, os.O_RDONLY)
                try:
                    if len(os.read(fd, len(DATA))) != len(DATA):
                        raise RuntimeError(f"short read from {path}")
                finally:
                    os.close(fd)

        def stat():
            for path in paths:
                os.stat(path)

        def listing():
            with os.scandir(folder) as entries:
                for entry in entries:
                    entry.stat()

        def unlink():
            for path in paths:
                os.unlink(path)

        def rate(operation, repeats):
            start = time.perf_counter()
            for _ in range(repeats):
                operation()
            return repeats * count / (time.perf_counter() - start)

        rates = {} if existing else {"create+write+close": rate(create, 1)}
        for name, operation in (("open+read+close", read), ("stat", stat), ("list+stat", listing)):
            operation()  # Warm the same files before each timed series.
            rates[name] = rate(operation, rounds)
        if not existing:
            stat()
            rates["unlink"] = rate(unlink, 1)  # FORGET can finish later.
        return rates


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("first")
    parser.add_argument("second")
    parser.add_argument("--files", type=int, default=256)
    parser.add_argument("--rounds", type=int, default=64, help="warm passes per operation")
    parser.add_argument("--existing", action="store_true", help="use two flat sets of 16 KiB files, skip creation")
    args = parser.parse_args()
    if min(args.files, args.rounds) < 1:
        parser.error("files and rounds must be positive")
    print(f"A = {args.first}\nB = {args.second}")
    print(f"{args.files} files, 16 KiB, {args.rounds} warm passes, no fsync")
    a, b = (measure(parent, args.files, args.rounds, args.existing) for parent in (args.first, args.second))
    print(f"{'operation':20} {'A files/s':>12} {'B files/s':>12} {'A/B':>7}")
    for name in a:
        print(f"{name:20} {a[name]:12,.0f} {b[name]:12,.0f} {a[name] / b[name]:7.2f}")
