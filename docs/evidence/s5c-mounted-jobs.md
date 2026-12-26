# S5-C mounted array jobs — software evidence

The isolated 28ca190 source snapshot plus RFC 0045 changes was compiled
using Clang 18, C++20, pthreads, `-O2 -Wall -Wextra -Werror`. An isolated
driver invoked `tau::shora::test::shorafs_job_tests()` against the library
built from `src/*/*.cpp`. Tests used in-memory sparse member adapters only.

| Configuration | Assertions in the job test | Result |
| --- | ---: | --- |
| Default write-back | 495 | Passed |
| `TAU_SHORA_PER_REQUEST_DURABILITY=1` | 486 | Passed |

The project test runner also registers this case as `shoraFS jobs`.
To repeat, build the `shora_tests` target in each configuration and run
the binary with the single filter argument `'shoraFS jobs'`. The runner
adds one assertion for successful filter selection. The test count can
vary if the number of slices needed for a copy changes.

## Coverage

* Four members, 4 KiB sectors, 2 MiB physical zones, 16 physical and 12
  logical zones, 64 KiB stripe unit, 64 MiB per-member conventional
  reservation. shoraFS Format 3. Ordinary write-back uses 1 MiB T1 and
  pipelined append batching. Per-request durability disables both.
* v8 and v9 RAID10. Separate owner-serialized foreground and maintenance
  threads interleaved 64 KiB job slices with checksummed data reads,
  append, overwrite, create, rename, unlink and sync. Both scrub and
  replacement completed while the foreground kept writing. Reopened
  without the retired member or T1, checked every file byte, mutated the
  recovered file and scrubbed the array.
* v9 RAID10, RAID5 and RAID6. Planned replacement, rejection of a second
  active view, admission before dirty cache loss, reads and a waiting
  writer during roster handoff, durable pause, resumed copy, partial
  target prefix, fresh writes and a final check with the old member
  omitted. RAID0 and RAID5 also exercised scrub pause, resume and cancel.
  RAID0 replacement was rejected.
* The enrollment worker received injected I/O failure, crash after
  submission, 511-byte torn write and dropped write. Waiting requests
  observed failure. Shutdown interrupted a waiter. Additional 1023-byte
  torn submissions exercised active scrub and rebuild after foreground
  sync. Recovery used drop-all, seeded prefix and random-subset volatile
  write policies across these cases.
* Lost unsynchronized T1 data blocked job admission without writing to
  the candidate. Read-only inspection observed the prior durable bytes.
  The missing-at-boot RAID5 case started replacement through the native
  API. An offline pause persisted through pre-mount index repair. A
  writable mount was refused while the filesystem index had enrolled
  ahead of the native checksum index.

The tests establish software behavior for the recorded cases. No NAS,
real disk replacement, physical power interruption, latency target or
large-volume completion bound was exercised by this test driver.

## Additional checks

An independent Clang 18 build using `-O1 -fsanitize=address,undefined
-fno-omit-frame-pointer` passed all 495 write-back assertions with
`UBSAN_OPTIONS=halt_on_error=1 ASAN_OPTIONS=detect_leaks=0`. The sandbox
prevented LeakSanitizer from inspecting threads, so leak detection remains
unverified. A separate optimized driver ran the existing filesystem,
tier, GC, staging, Format 3, tree, attribute, read-ahead and recovery
cases in one process. It passed 68,775 assertions, including all twelve
GC recovery scenarios. These assertions are separate from the job
totals above.
