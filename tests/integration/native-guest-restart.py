#!/usr/bin/env python3
"""Prepare/verify a native array around an externally initiated disposable-VM restart."""
import argparse
import hashlib
import os
from pathlib import Path
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=["prepare", "verify"])
    parser.add_argument("binary", type=Path)
    parser.add_argument("directory", type=Path)
    args = parser.parse_args()
    if not Path('/etc/taushora-disposable-vm').is_file() or Path('/sys/class/dmi/id/sys_vendor').read_text().strip() != 'QEMU':
        raise RuntimeError('requires the designated disposable QEMU VM')
    binary = args.binary.resolve(strict=True)
    root = args.directory.resolve()
    members = [root / name for name in ('a', 'b', 'c')]
    expected = bytes((i * 29 + 17) % 256 for i in range(131584))

    def run(*arguments):
        return subprocess.run([str(binary), *map(str, arguments)], check=True, stdout=subprocess.PIPE).stdout

    if args.mode == 'prepare':
        root.mkdir()  # Exclusive test-directory creation.
        fd = os.open(root.parent, os.O_RDONLY | os.O_DIRECTORY)
        try:
            os.fsync(fd)
        finally:
            os.close(fd)
        for member in members:
            run('native-member-create', member, 1, 8)
        run('native-array-create', 'raid5', 'restart-check', 4, *members)
        run('native-volume-create', 'data', 2, *members)
        source = root / 'payload'
        source.write_bytes(expected)
        run('native-write', 'data', 0, source, *members)
        run('native-scrub', *members)
        print('PREPARED: acknowledged native data; restart the disposable guest before verification')
    else:
        # Reconstruct the expected bytes independently; the source file and any
        # saved host configuration are not used for recovery or verification.
        for missing in (None, 0, 1, 2):
            surviving = [member for i, member in enumerate(members) if i != missing]
            actual = run('native-read', 'data', 0, len(expected) // 512, *surviving)
            if actual != expected:
                raise RuntimeError(f'recovery mismatch with missing member {missing}')
        run('native-scrub', *members)
        print('PASS: guest restart, HDD-only native recovery and each single-member loss')
    print('sha256=' + hashlib.sha256(expected).hexdigest())


if __name__ == '__main__':
    main()
