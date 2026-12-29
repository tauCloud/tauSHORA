#pragma once
// The runtime of the per-member metadata journal (RFC 0023 S1-5, sections 4.1-4.6): rings in each
// member's protected auxiliary area, transactions packed into groups, commits that run a data barrier
// and then write every replica of every group with FUA, epoch restarts after checkpoints, the scan and
// merge of the rings at recovery through a bounded chunk cache, and the replica scrub. The on-media
// format is journal_format (S1-4). stripe_array commits and replays native zone deltas through it
// (S1-7c).
//
// Roster slot i of the journal is member i of the checkpoint_store. A journal object and a reader use
// the store only during the call they are given it for. Neither is thread-safe; S1-11 adds the locks.
#include <tau/shora/io/engine.hpp>
#include <tau/shora/meta/checkpoint_store.hpp>
#include <tau/shora/meta/journal_format.hpp>

#include <exception>
#include <functional>

namespace tau::shora
{
// The RFC 0023 4.1 placement for an array: parity() + 1 rotating replicas, one mirror pair for RAID10.
journal_format::replica_config journal_replicas(const raid_config& config);
// The binary form of a checkpoint_store incarnation UUID ("xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx").
journal_format::incarnation_id journal_incarnation(const std::string& uuid);

// Recovery reads a ring in chunks of this size (4.6 step 2); a region is 1 MiB aligned (3.2).
inline constexpr std::uint64_t journal_chunk_bytes = 1_MiB;
// Default bound on the chunks recovery retains for the merge's re-reads and for apply.
inline constexpr std::size_t journal_recovery_cache_bytes = 64_MiB;
// Aligned commit buffers a writer keeps for reuse (7.3).
inline constexpr std::size_t journal_buffer_bytes = 16_MiB;

// One transaction being assembled (4.1): entries packed in order into groups of at most
// group_max_bytes. An entry never spans groups; one that cannot fit an empty group is errc::invalid.
// The payload bytes are bounded by `limit_bytes` (errc::no_space beyond it, the entry not added).
class journal_transaction
{
public:
    journal_transaction(std::uint32_t group_max_bytes, std::size_t limit_bytes);

    void add(const journal_format::zone_delta& delta);
    void add(const journal_format::index_delta& delta);
    void clear();

    bool empty() const
    {
        return groups_.empty();
    }

    std::size_t groups() const
    {
        return groups_.size();
    }

    std::uint32_t group_max_bytes() const
    {
        return group_max_;
    }

    std::span<const std::uint8_t> payload(std::size_t group) const;
    std::uint32_t entries(std::size_t group) const;
    // The padded media size of one copy of every group.
    std::uint64_t media_bytes() const;

private:
    struct group_span
    {
        std::size_t begin = 0;
        std::size_t bytes = 0;
        std::uint32_t entries = 0;
    };

    void append(std::size_t bytes, const std::function<status(byte_writer&)>& encode);

    std::uint32_t group_max_;
    std::size_t limit_;
    byte_buffer payload_;
    std::vector<group_span> groups_;
};

// The writer of one epoch's rings. It starts at an epoch start: every ring empty, LSNs from
// descriptor.next_lsn. `region_offset` is the auxiliary offset of the region, 1 MiB aligned.
class journal
{
public:
    journal(const journal_format::journal_descriptor& descriptor, std::uint64_t region_offset);

    const journal_format::journal_descriptor& descriptor() const
    {
        return descriptor_;
    }

    std::uint64_t region_offset() const
    {
        return region_offset_;
    }

    // The LSN the next group gets.
    std::uint64_t next_lsn() const
    {
        return next_lsn_;
    }

    // The last LSN of the last durable transaction, or descriptor().next_lsn - 1.
    std::uint64_t durable_lsn() const
    {
        return durable_lsn_;
    }

    bool poisoned() const
    {
        return poisoned_;
    }

    // Bytes written to `slot`'s ring in this epoch.
    std::uint64_t used(std::uint32_t slot) const;
    // True when every group of `txn` fits the free space of every ring it goes to.
    bool fits(const journal_transaction& txn) const;
    // True when some ring is at least half full (4.5): the engine should checkpoint.
    bool checkpoint_due() const;
    // Soft threshold for an opportunistic checkpoint before half-full.
    bool checkpoint_near() const;

    // Commits one transaction (4.4). An empty transaction does nothing. A transaction that does not fit
    // is errc::no_space before anything happens, and the caller checkpoints instead. A store whose
    // checkpoint is not this epoch's (sequence, membership epoch, roster size, region) is errc::invalid
    // before anything happens (J4): restart_epoch must follow every durable checkpoint, and only it. Otherwise the
    // commit runs `barrier` once, which must make every data write the transaction references durable
    // (J1), then writes all replicas of all groups in ordered FUA pieces, in parallel across members. The
    // transaction is durable when commit returns. Any failure of the barrier or of a write poisons the
    // journal and the store: this and every later commit fail (errc::io), and only a new assembly
    // recovers.
    void commit(checkpoint_store& store, const journal_transaction& txn, const std::function<void()>& barrier);

    // The descriptor of the epoch a checkpoint committed at store sequence `epoch` starts: LSNs
    // continue from next_lsn().
    journal_format::journal_descriptor next_epoch(std::uint64_t epoch, std::uint64_t membership) const;
    // Starts that epoch once its checkpoint is durable on every member (J4): rings restart at offset 0.
    void restart_epoch(const journal_format::journal_descriptor& next);

    // Replica scrub (4.7.4): reads every copy of every group of this epoch again. Every copy must be
    // valid and chained, copies must agree, and the rings must hold exactly what this writer wrote
    // (errc::corrupt otherwise; errc::unavailable for a missing member). Writes nothing.
    void scrub(const checkpoint_store& store, std::size_t cache_bytes = journal_recovery_cache_bytes) const;

private:
    journal_format::journal_descriptor descriptor_;
    std::uint64_t region_offset_ = 0;
    std::uint64_t next_lsn_ = 0;
    std::uint64_t durable_lsn_ = 0;
    std::vector<std::uint64_t> tail_;   // per slot: ring bytes used this epoch
    std::vector<std::uint64_t> prev_;   // per slot: LSN of the slot's last group this epoch
    std::vector<std::uint64_t> copies_; // per slot: groups written this epoch
    bool poisoned_ = false;
    io::buffer_pool buffers_{journal_buffer_bytes}; // the commits' aligned member buffers (7.3)

    void start_epoch();
    std::vector<std::uint64_t> placed_bytes(const journal_transaction& txn) const;
};

struct journal_member_scan
{
    journal_format::scan_result scan;
    std::size_t damaged = 0;    // records accepted with a damaged payload
    bool unavailable = false;   // the member could not be read at all
    std::uint64_t last_lsn = 0; // highest accepted LSN, or next_lsn - 1
};

// What recovery found in one epoch's rings (4.6 steps 2-3).
struct journal_recovery
{
    journal_format::merge_result merged;
    // The groups [merged.first_lsn, merged.end_lsn), every one with its verified copies.
    std::vector<journal_format::merged_group> groups;
    std::vector<journal_member_scan> members; // by roster slot
    // One past the highest LSN of any accepted record, of the merged log, of the durable evidence and
    // of any verified header the reader saw (rejected resync candidates included): where the next
    // epoch's LSNs start, so that no LSN is reused even for a dropped transaction.
    std::uint64_t next_free_lsn = 0;
};

// Device reads a reader issued.
struct journal_read_counters
{
    std::uint64_t reads = 0;
    std::uint64_t bytes = 0;
};

// Reads one epoch's rings at recovery and scrub. It never writes (J8).
//
// Reads go through chunks of 1 MiB (the whole region when it is smaller). The scans of the slots run
// one after another, then the merge re-reads every verified copy, and apply reads each group's payload
// again; all three go forward through each slot's ring. Per slot, the first
// cache_bytes / (members * chunk) chunks are retained once read, so a log within that budget is read
// from the device exactly once. Beyond it each slot keeps one streaming chunk, and the merge and apply
// each read the rest of the log once more. A chunk that cannot be read whole falls back to reads of
// the requested range, so a latent sector error affects only the groups it touches; a missing member
// is not read again.
//
// Memory: the retained chunks (at most cache_bytes) plus one streaming chunk per slot; one scan
// record buffer of region_bytes / 4 KiB records (32 B each), after which each slot keeps only its
// records; one merged group (88 B) per LSN present from next_lsn on; two group_max_bytes scratches.
class journal_reader
{
public:
    journal_reader(
        const checkpoint_store& store,
        const journal_format::journal_descriptor& descriptor,
        std::uint64_t region_offset,
        std::size_t cache_bytes = journal_recovery_cache_bytes
    );
    journal_reader(const journal_reader&) = delete;
    journal_reader& operator=(const journal_reader&) = delete;
    ~journal_reader();

    // Scans every roster slot of the descriptor and merges them. A missing member contributes no
    // records. Does not refuse a proven loss: journal_format::check_loss does.
    journal_recovery recover();

    // The payload of a merged group from its first copy that still verifies, read into `scratch`
    // (group_max_bytes); errc::corrupt when none does.
    std::span<const std::uint8_t> payload(const journal_format::merged_group& group, std::span<std::uint8_t> scratch);

    const journal_read_counters& counters() const
    {
        return counters_;
    }

private:
    struct member_cache;

    const checkpoint_store* store_;
    journal_format::journal_descriptor descriptor_;
    std::uint64_t region_offset_;
    std::uint64_t chunk_bytes_;
    std::size_t retained_chunks_; // per slot
    std::vector<member_cache> members_;
    journal_read_counters counters_;
    std::exception_ptr failure_;    // a non-read failure inside a codec callback, rethrown after it
    std::uint64_t highest_lsn_ = 0; // highest LSN of a verified header of this epoch seen in any read

    static status read_callback(void* context, std::uint32_t member, std::uint64_t offset, std::span<std::uint8_t> out);
    status read(std::uint32_t member, std::uint64_t offset, std::span<std::uint8_t> out);
    status direct_read(std::uint32_t member, std::uint64_t offset, std::span<std::uint8_t> out);
    void note_header(std::uint32_t member, std::uint64_t offset, std::span<const std::uint8_t> bytes);
    result<std::span<const std::uint8_t>> chunk(std::uint32_t member, std::uint64_t index);
    journal_format::group_source source();
    void rethrow();
};
} // namespace tau::shora
