# RFC 0011: multi-group zoned frontend and deferred requests

Status: VM-only frontend experiment. The production frontend and live pool
administration gates remain open.

The transport-independent `dispatch(NativePool&, Request)` applies Linux's
512-byte sector units to native 512/4096-byte sectors, and forwards reads,
sequential writes, append, zero writes, flush and whole-zone management. Reports
preserve capacity, write pointer and state. Unsupported discard is rejected;
it is not translated into a potentially destructive zone reset.

The disposable ublk daemon accepts:

```
taushora_ublk_lab --disposable-vm 28 --pool VOLUME A0 A1 --group B0 B1
taushora_ublk_lab --disposable-vm 28 --pool-read-only VOLUME A1 --group B1
```

Member sets are candidate group hints, as in RFC 0010. The protected catalog
establishes identities and mapping. Writable exports require all committed
groups and exclusive writable members. Read-only exports permit member loss
within each group's protection budget but still require every committed group.
The zoned pool export accepts only unlimited open/active-zone
resources; finite per-group admission has not been converted to a safe global
kernel limit. RFC 0012 adds an experimental Linux adapter; physical hardware qualification
and finite pool resource scheduling remain separate gates.

## Migration and request ordering

The control thread advances an unpaused pool move in bounded logical copy or
verification steps. SIGUSR2 resumes persisted pool/native jobs. Enrollment and
starting/pausing/cancelling a move still use the CLI with the export closed.
There is no live administration socket yet.

The fetch worker retains tags for mutations of the source zone during a move,
including a paused move. Reads and other-zone requests can continue while there
is queue capacity. A reset-all waits for the move as well. After verified
promotion, the same fetched request operates on the new mapping. The backend
does not start a new move concurrently with request admission, so completion of
the existing move cannot introduce a new frozen zone between readiness and I/O.

A flush cannot pass an earlier retained request; later requests also wait behind
that barrier. The pool export advertises Linux's write-cache/flush capability to
retain explicit flush requests. Every successful write is nevertheless already
durable, including writes without FUA. Advertising a stronger flush contract
does not introduce a volatile acknowledged-data path. Native and conventional
single-array exports retain their existing parameter policy.

There are sixteen request tags, one queue and one fetch worker. Queue saturation
can backpressure unrelated requests. A paused move can intentionally retain a
source write indefinitely until resumed, cancelled externally after shutdown, or
stopped. No request-timeout SLA or kernel request replay is claimed. A background
job failure releases the readiness wait and fails subsequent requests; reopen
from members before retrying uncertain work.

## Shutdown

On stop, the worker keeps servicing fetched tags and returns I/O errors for
retained requests. It must not exit before these tags are completed: the kernel's
STOP_DEV path can wait for active requests before cancelling fetches. After the
kernel aborts fetches, the worker exits and registration cleanup follows.

On the tested baseline kernel, synchronous DEL_DEV also waits for the last
client reference. Clients must close handles after their failed pending I/O;
the process may otherwise remain in registration deletion. The VM test confirms
request failure before closing the client, then requires normal daemon exit.
This is distinct from the fixed owned-request drain deadlock. Production
asynchronous deletion and mounted-client recovery remain lifecycle work.

## Evidence and remaining work

Core tests cover both sector sizes on mirror/RAID5/RAID6, Linux-unit reports,
append results, cross-group reads, zone management and malformed requests. The
VM test uses direct I/O to hold a source write across a paused move, complete an
unrelated write, check flush ordering, resume, kill/reopen, independently degrade
every group, and stop with a deferred request. Original native Btrfs and
conventional ext4 tests exercise the shared fetch-worker changes.

See [VM validation](../vm-validation.md) for source manifests and exact results.
Mirror Btrfs has passed growth through a newly enrolled group, including
a payload larger than the entire original device. Other layout/filesystem
combinations are still being qualified. Enrollment requires an export outage; fresh exports report the new
zone count. Live enrollment, shared multi-volume pool exports, translated user
volumes on NativePool, finite-resource scheduling and production replay remain
outstanding. Existing paired XFS exports use a single NativeArray.
