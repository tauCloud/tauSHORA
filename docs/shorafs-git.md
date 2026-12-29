# Git on shoraFS

[The integration test](../tests/integration/shorafs-git.py) uses Python
3.9 or later and Git. For the mounted run, [build both binaries](shorafs.md#build-and-run)
and use a Linux host with FUSE 3. Run from the repository root.

```sh
bin=build/linux/x86_64/release
python3 tests/integration/shorafs-git.py "$bin/shora" "$bin/shorafs" \
    --layout raid10 --rounds 3 --log /tmp/shorafs-git-log
python3 tests/integration/shorafs-git.py --baseline
```

The test creates four temporary zoned files, a native v9 array and a
Format 3 filesystem. Layouts are `raid0`, `raid10` (default), `raid5` and
`raid6`. Add `--stage` for a fresh 16 MiB file staging area on each mount.
The staging directory must support direct I/O and preallocation.

Only the bare repository stays on the mount. Clients use `file://` URLs.
Each serial round writes 16 small files and adds a 3 MiB blob from a
seeded generator. The default is three rounds. Two clones then push
different branches and fetch during `git repack -ad` and `git gc`.
Concurrent commands get up to three attempts on a ref lock conflict.
Each round checks all refs against successful pushes and runs
`git fsck --full`.

One reader keeps the loose and packed refs open across a push and
`git pack-refs`. Both descriptors must retain their old bytes.
A hard link must fail with `EPERM`. Two temporary local path clones on
the same mount test default copying and `--no-hardlinks`. Both must have
independent object files and pass `git fsck --full`.

With writers stopped, the test syncs files and directories from the
leaves up. It checks recovery after clean unmount and again after a new
push, sync and `SIGKILL`. After each of these remounts it checks refs
and objects and compares SHA-256 file hashes for all three branches
in a fresh clone.

For the last push the receiver uses `core.fsync=none`. The test kills the
daemon before an explicit sync. The JSON summary reports the recovered
refs and Git diagnostics separately under `unsynced`. The mount must
still open and the offline `shorafs check` must pass.

`--baseline` runs the Git and sync steps in a local directory without the
binaries, mounts, daemon kills or offline checks. The ordinary local
clone may share inodes. Each run prints one JSON summary line.
`--log DIR` retains `commands.jsonl`, `updates.jsonl` and any daemon logs
outside the mount. Failed commands include the exit code and stderr.

## Results

On 2026-12-29 all four layouts passed with and without `--stage` on
emulated members (Git 2.43.0, Linux 6.18 under WSL2, seed 1397247826,
three rounds). The ext4 baseline passed with the same script. Every run
completed 11 pushes, two concurrent rounds and both replacements under an
open reader, with no failed or retried Git command. Default and
`--no-hardlinks` local clones both copied every object.

In all eight mounted runs the push that was never synced was absent after
`SIGKILL`. The branch pointed to its previous commit and `git fsck --full`
reported nothing. Git had already reported that push as successful, so
its exit status alone does not promise durability with `core.fsync=none`.
Losing the process does not test a physical power interruption.
