"""Pool and block test profiles for file members and disposable QEMU exports."""
import argparse
from itertools import combinations, product
import os
from pathlib import Path
import subprocess
from typing import NamedTuple


class Profile(NamedTuple):
    layout: str
    width: int
    # Removing this prefix leaves a readable array. RAID10 pairs are 0/2 and 1/3.
    missing: int

    @property
    def shards(self):
        return self.width - self.missing

    def loss_sets(self):
        if self.layout == 'raid10':
            return list(product((0, 2), (1, 3)))
        return list(combinations(range(self.width), self.missing))


LEGACY = (Profile('mirror', 2, 1), Profile('raid5', 3, 1), Profile('raid6', 4, 2))
FOUR = (Profile('raid0', 4, 0), Profile('raid10', 4, 2), Profile('raid5', 4, 1), Profile('raid6', 4, 2))


def _parse(ublk=False, wide=False):
    parser = argparse.ArgumentParser()
    parser.add_argument('cli', type=Path)
    if ublk:
        parser.add_argument('daemon', type=Path)
    parser.add_argument('--four-drive', action='store_true', help='four members per group')
    parser.add_argument('--layout', help='run just this layout within the chosen matrix')
    args = parser.parse_args()
    if not __debug__:
        parser.error('requires Python assertions')
    profiles = FOUR if args.four_drive else LEGACY
    if wide:
        if args.four_drive:
            parser.error('wide RAID6 and --four-drive are mutually exclusive')
        profiles = [Profile('raid6', width, 2) for width in range(4, 9)]
    if args.layout is not None:
        profiles = [p for p in profiles if p.layout == args.layout]
        if not profiles:
            parser.error('layout not in selected matrix')
    return args, profiles


def file_matrix():
    args, profiles = _parse()
    return str(args.cli.resolve(strict=True)), profiles


def ublk_matrix(ids, *, wide=False):
    args, profiles = _parse(ublk=True, wide=wide)
    if (os.geteuid() or not Path('/etc/taushora-disposable-vm').is_file()
            or Path('/sys/class/dmi/id/sys_vendor').read_text().strip() != 'QEMU'):
        raise SystemExit('requires the designated disposable QEMU VM')
    if any(Path(f'/dev/ublk{kind}{n}').exists() for kind in ('b', 'c') for n in ids):
        raise SystemExit(f'reserved ublk ID in use: {ids}')
    subprocess.run(['modprobe', 'ublk_drv'], check=True)
    return str(args.cli.resolve(strict=True)), str(args.daemon.resolve(strict=True)), profiles


def check_writeback(*devices):
    for device in devices:
        queue = Path('/sys/class/block') / Path(device).name / 'queue'
        assert (queue / 'write_cache').read_text().strip() == 'write back', device
        assert (queue / 'fua').read_text().strip() == '1', device
