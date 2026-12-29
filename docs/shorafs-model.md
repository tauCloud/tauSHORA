# Random whole-filesystem model

[The driver](../tests/fs/whole_test.cpp) runs random sequences of
filesystem operations on simulated members and compares every result
with an [independent model](../tests/fs/whole_model.hpp) of names,
attributes, sizes, contents, unlinked open files, history points and
keeps. The model has no physical addresses, zones or extents. Caches
hold one page or stripe so that eviction happens constantly.

Each run executes the sequence once, restarts without unsynced data and
compares. It then repeats the sequence, cuts power at one randomly
chosen write or barrier and drops, keeps or truncates the volatile cache
of each member independently. The recovered state must equal one prefix
of the operations that is not older than the last completed sync. In the
buffered case any subset of the overwrites pending at that sync is
allowed. This follows the [durability contract](durability.md). On
RAID10, RAID5 and RAID6 the state is checked again with a member missing.
Space may run out during an ordinary operation, never in a sync.

The seed selects the layout (RAID0, RAID10, RAID5, RAID6 in turn).

| Part | Volume | Frontend |
|---:|---|---|
| 0, 1 | empty, nearly full | Format 3 |
| 2, 3 | empty, nearly full | Format 4 with points and keeps |
| 4, 5 | empty, nearly full | Format 3 with a mirrored write log |
| 6, 7 | empty, nearly full | Format 3 with staging and append batching |

The regular suite runs `shoraFS whole model` for a few seconds. For a
longer search start one process per part, here seed 1000, 600 seconds,
part 5 and 250 steps.

```sh
shora_tests --whole 1000 600 5 250
```

A failure is reduced to the fewest steps that still give the same
diagnostic. It prints the operations and a replay command. Its seconds
argument is 0 and the kept step numbers follow the step count.

The driver calls the library from one thread. It does not cover the FUSE
frontend, concurrent clients, media damage, member replacement or real
devices.
