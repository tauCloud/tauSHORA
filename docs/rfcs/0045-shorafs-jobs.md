# RFC 0045 — Mounted shoraFS scrub and member replacement

S5-C uses the native v8/v9 job descriptors and existing shoraFS format.
The job covers **the entire array**, including other volumes. The mounted
administrative owner must control the whole group. There is no writable
standby filesystem, extra job log or change to the disk format.

## Ownership and scheduling

Construct a non-owning `fs_jobs(fs)` view while holding the mount's
`fs_maintenance::acquire()` guard. Keep the filesystem and native array
alive until the last request, job slice and waiter have exited. Never
drive a second native job runner against the same array. The mount owns
the only live volume view when starting a replacement. The native layer
checks the lease token and its control block inside its exclusive section.
Do not open new views or dispatch raw management operations behind this
owner during enrollment.

* Run one `step(max_bytes)` per guard acquisition. Release the guard
  between slices. The caller schedules the next slice. A paused job
  returns false without doing device work. Completion and idle return
  true. Use `status()` to distinguish paused and idle.
* The default copy quantum is 1 MiB per member, adjustable from one
  physical stripe unit through 16 MiB. The budget covers the native
  copy or verification slice. Initial sync,
  reset draining, roster checkpoints, tail verification, index repair,
  map verification, final publication and actual device waits have
  separate costs. Concurrent requests run **between** slices.
* `status().zone` and `copied_bytes` report native progress hints.
  The byte count belongs to the current copy prefix and can decrease
  after revalidation. It cannot be used to promote a member.
* Scrub verifies stripes, tails, paged indexes, checkpoint metadata and
  v9 map replicas through native maintenance. Pause/resume and scrub
  cancellation publish the native descriptor change. Cancellation
  never unwinds a completed member transition. Rebalance is outside this
  interface. A concurrently changed zone or index root can cause a new
  validation pass, so highly active large indexes may require a quieter
  interval. Scrub checks successive durable states as it advances.

## Replacing a member

1. A healthy read-write mount accepts a planned replacement only on a
   redundant layout. Supply a fresh, exclusive, writable member with
   matching data and metadata identities, matching geometry, sufficient
   conventional reservation, an empty checkpoint prefix and reset data
   zones. Keep all staging and cache devices separate. The filesystem
   explicitly rejects a replacement aliasing its dirty staging identity.
   The native layer also excludes existing member and stripe-stage IDs.
2. Under the owner guard, `begin_replacement` first calls `fs.sync()`,
   including the append window, T1 dirty pages and the native FLUSH.
   It drains outstanding resets before native enrollment. Scrub startup
   uses the same barrier. A failed T1 read or CRC check cannot retire
   the dirty page or begin the member transition. A rejected candidate
   can still leave valid foreground writes synchronized.
3. Save the committed filesystem index context, then persist the native
   replacement intent. The filesystem gates mutations, including T1
   and append fast paths, attribute edits and GC. Reads continue using
   the native old or reconstructed mapping. Opportunistic access-time
   updates are skipped while gated. No active filesystem object retains
   a pointer to a native index across roster adoption.
4. The worker drives metadata enrollment, journal recovery and paged
   index repair with `step()`. Only after the native checksum index
   **and** the mounted filesystem index are writable and the filesystem
   context matches the saved transaction does it admit mutations again.
   `shora_fs::writable()` describes mount intent. Use `status().writable`
   for current job admission. Rebuild can now be paused and resumed.
5. Data copy, prefix checks and final verification proceed with foreground
   operations admitted. A reset, remap or new sealed stripe invalidates
   an affected copy scan. Native recovery checks the target write
   pointer and checksums before trusting a copied prefix. A replacement
   cannot be cancelled via this API. Keep the proposed devices available
   for restart. Do not remove the original member merely because the job
   was accepted.

## Waiting, errors and restart

Foreground mutators may call `wait_writable(hold)` **before** obtaining
mutable request state. It releases the owner mutex while waiting and
reacquires it before returning or throwing. Revalidate handles and names
after the wait. A missing worker yields a retryable resource error
after five seconds by default, subject to mutex reacquisition and device
completion. Direct calls during enrollment return a resource error.
Do not wait in the job worker, status or shutdown path. Run
`stop_waiters()` under the owner guard before tearing down the frontend,
then release the guard and join waiters. A worker failure fences all
new writes, including volatile staging, and wakes waiters with an I/O
error. Reassemble before resuming a failed job. A stopped enrollment
has already synchronized the filesystem and admits no newer writes.

Reassemble the members including any recorded replacement. Before
constructing a writable shoraFS, call
`fs_jobs::prepare_mount_step(array, volume, budget)` until it returns
true or throws. It completes interrupted enrollment and index repair.
A pause recorded offline between roster commit and index repair is
preserved. The remaining copy work and scrub are resumed by the
mounted worker unless paused. Read-only verification never drives this
procedure. Never infer successful enrollment from the filesystem index
alone, since its membership can advance before the checksum index.

If a member was already missing at boot, explicitly start native
replacement on a reassembled group before writable mount preparation.
An I/O failure that poisoned a live array requires reassembly. This
interface does not implement physical hot removal or automatic adoption
of arbitrary media. Previously synchronized data requires no T1 device
on restart. Unsynchronized dirty staging retains its usual loss window.

See [software evidence](../evidence/s5c-mounted-jobs.md).
