#!/usr/bin/env python3
"""Automatic balance, separate processes and HDD-only reassembly on fresh files."""
from itertools import combinations, product
import json
from pathlib import Path
import subprocess
import sys
import tempfile

cli = str(Path(sys.argv[1]).resolve(strict=True))


def call(*args, ok=True):
    result = subprocess.run([cli, *map(str, args)], capture_output=True, timeout=300)
    if ok and result.returncode:
        raise RuntimeError(f'{args[0]}: {result.stderr.decode()}')
    if not ok:
        assert result.returncode, f'unexpected success: {args[0]}'
    return result.stdout


def joined(groups):
    return [str(p) for i, group in enumerate(groups) for p in (['--group'] if i else []) + group]


for layout, width, parity in [('mirror', 2, 1), ('raid5', 3, 1), ('raid6', 4, 2)]:
    with tempfile.TemporaryDirectory(prefix='tau-balance-') as tmp:
        root = Path(tmp)
        groups = [[root/f'g{g}-m{i}' for i in range(width)] for g in range(2)]
        for g, members in enumerate(groups):
            for member in members:
                call('native-member-create', member, 1, 12)
            call('native-array-create-paged', layout, f'g{g}', 10, *members)
        call('pool-create', 'balance', *groups[0])
        call('pool-volume-create', 'v', 5, *groups[0])
        initial = json.loads(call('pool-inspect', *groups[0]))
        length = initial['groups'][0]['zone_blocks']
        original = initial['volumes'][0]['uuid']
        payload = root/'payload'
        for z in range(5):
            payload.write_bytes(bytes([41+z])*4096)
            call('pool-write', 'v', z*length, payload, *groups[0])
        assert json.loads(call('pool-balance-start', 'paused', *groups[0]))['directory_version'] == 1
        call('pool-add-group', *groups[0], '--new', *groups[1])
        args = joined(groups)
        assert json.loads(call('pool-balance-plan', *args))['plan']['target']
        job = json.loads(call('pool-balance-start', 'running', *args))['balance']
        assert job['volumes'] == ['v'] and job['completed'] == 0
        call('pool-balance-step', *args)  # Persist a move intent, then exit.
        paused = json.loads(call('pool-balance-pause', *args))
        assert paused['balance']['paused'] and paused['balance']['epoch'] == job['epoch']
        call('pool-move-cancel', *args, ok=False)
        call('pool-grow-volume', 'v', 1, *args, ok=False)
        call('pool-volume-create', 'other', 1, *args, ok=False)
        call('pool-balance-step', *args)
        assert json.loads(call('pool-balance-status', *args)) == paused
        call('pool-balance-cancel', *args)
        assert json.loads(call('pool-inspect', *args))['move'] is None
        assert json.loads(call('pool-balance-start', 'paused', *args))['balance']['epoch'] > job['epoch']
        assert json.loads(call('pool-balance-resume', *args))['balance'] is None
        info = json.loads(call('pool-inspect', *args))
        assert info['directory_version'] == 2 and info['volumes'][0]['uuid'] == original
        assert sum(x['group'] == 1 for x in info['volumes'][0]['extents']) == 3
        assert json.loads(call('pool-balance-plan', *args))['plan'] is None
        call('pool-scrub', *args)
        choices = list(combinations(range(width), parity))
        checks = 0
        for losses in product(choices, repeat=2):
            survivors = [[p for i, p in enumerate(g) if i not in lost] for g, lost in zip(groups, losses)]
            # Reverse discovery order too: identities determine the catalog order.
            survivors = [list(reversed(g)) for g in reversed(survivors)]
            for z in range(5):
                assert call('pool-read', 'v', z*length, 8, *joined(survivors)) == bytes([41+z])*4096
            assert json.loads(call('pool-balance-status', *joined(survivors)))['balance'] is None
            checks += 1
        print(f'PASS {layout}: separate-process pause/cancel/resume, v2 HDD-only reassembly, '
              f'3 capacity-weighted moves, {checks} independent maximum-loss combinations', flush=True)
