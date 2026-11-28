# RFC 0005: persistent zoned file members

Status: implemented file adapter; filesystem qualification is recorded separately.
This is a host-managed zoned-device emulator, not a Linux physical-drive driver.

## Layout and identity

One regular file contains all authoritative regions of one emulated HDD. It uses
RFC 0002's `FileDevice` identity, exclusive creation, size checks and host-local
writer lock. Relative to the FileDevice data address space, its layout is:

1. Two 4096-byte immutable zoned labels: format version 1, member UUID, physical
   geometry, zone count, conventional reservation size and data offset.
2. The reserved conventional address space exposed through a bounded metadata
   adapter with the same UUID. The native CLI reserves 64 MiB; the adapter API
   accepts an explicit page-aligned reservation. Checkpoints, maintenance and
   replicated partial-stripe records reside here.
3. Two 4096-byte pointer records for every physical zone. Each contains member
   UUID, zone index, monotonically increasing version, relative byte pointer and
   condition, inside the CRC32C frame. Version parity selects the slot.
4. Sparse physical data zones, with capacity and sector alignment enforced by
   the adapter. Reads of unwritten or reset bytes may expose old physical bytes;
   native generation and valid-range metadata hide them from exported volumes.

Creation persists initial pointer records before either zoned label. Opening
never initializes, truncates or reformats anything. Labels must agree when both
are valid; one corrupt label can fall back to the other. Each zone selects its
latest valid pointer record; losing both records fails opening that member.
An older surviving pointer is a hint, not logical data authority: native recovery
compares it with committed mappings before further append.

## Ordering

Before writing data, persist the next pointer record to its inactive slot and
fsync the member file. Then write data at the reserved sequential position. A
separate flush makes those bytes durable. This intentionally permits pointer
advancement to survive a process or host crash without its data, exercising the
same recovery requirement as a physical zoned device with divergent progress.

Reset and finish drain cached data before publishing the new pointer/condition.
Reset does not punch holes or erase data. Pointer or data I/O errors poison the
opened adapter until it is reopened. Conventional writes, pointer journals and
data share one filesystem durability domain; the filesystem, virtual disk and
host must honor fsync. This adapter cannot establish real controller or firmware
power-loss behavior.

The native CLI initializes new member files separately from creating an array.
Its automatic stripe-unit selection and native admission checks require the
mapping checkpoint to represent the entire advertised data capacity, including
space for volume ownership records. Growth that would exceed that bound is
rejected before publishing additional capacity.

The optional VM-only ublk transport opens the same files, recovers the native
engine, and exports one named volume. Every successful write is durable; daemon
destruction is not required. An incomplete same-roster checkpoint publication is
completed before a writable export starts. Native member replacement and live
kernel device recovery/replay are separate protocols and are not implied.
