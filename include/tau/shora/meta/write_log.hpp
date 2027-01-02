#pragma once
// RFC 0047, stage 1. The caller owns the binding, exclusive device ranges and
// serialization. All positions count bytes from the start of the first segment,
// without reducing modulo the ring size.
#include <tau/shora/device/device.hpp>

#include <array>
#include <deque>

namespace tau::shora::write_log
{
using uuid = std::array<std::uint8_t, 16>;
using digest = std::array<std::uint8_t, 32>;
using devices = std::array<std::shared_ptr<storage_device>, 2>;

inline constexpr std::size_t block_bytes = 4_KiB;
inline constexpr std::uint32_t sector_bytes = 512;
inline constexpr std::size_t max_segment_bytes = 8_MiB;
inline constexpr std::size_t max_group_bytes = 2 * max_segment_bytes;
inline constexpr std::size_t max_items = 4096;

// Select once at format and retain in the binding, including for survivor reads.
std::uint32_t frame_alignment(const devices& media, std::optional<std::uint32_t> requested = {});

struct member
{
    uuid id{};
    std::string identity;
};

struct binding
{
    uuid array{}, filesystem{}, log_set{}, epoch{};
    digest geometry{};
    std::string volume;
    std::uint64_t segments = 0;
    std::uint32_t segment_bytes = max_segment_bytes;
    std::uint32_t legs = 2;
    std::array<member, 2> roster;
    std::uint32_t alignment = block_bytes;
};

struct anchor
{
    std::uint64_t lsn = 0, end = 0;
    digest chain{};

    bool operator==(const anchor&) const = default;
};

struct head
{
    std::uint64_t generation = 0;
    digest previous{};
    anchor committed, floor;
    // When F is inside a segment its first frame may already be released.
    digest floor_header{};

    bool operator==(const head&) const = default;
};

// Optional independent witnesses from a durable base. Both must lie on the
// selected chain, including their exact byte positions.
struct recovery_points
{
    anchor applied, required;
};

enum class operation : std::uint32_t
{
    write = 1,
    setattr,
    create,
    mkdir,
    unlink,
    rmdir,
    rename,
    pin,
    unpin,
    carry
};

enum class item_type : std::uint32_t
{
    metadata = 1,
    page
};

// Copy from a callback buffer before entering the sequencer. Only
// immutable, owned pages can carry a checksum across admission retries.
struct prepared_page
{
    const std::shared_ptr<const byte_buffer> bytes;
    const std::uint32_t checksum;

    const std::uint64_t inode, offset;
    const std::array<std::uint8_t, 24> prefix;

    prepared_page(std::span<const std::uint8_t> source, std::uint64_t ino, std::uint64_t at);
};

// Metadata stays opaque to the media layer. A page carries exactly 4 KiB and
// its logical identity. Only page items use the fields after bytes.
struct item
{
    item_type type;
    std::span<const std::uint8_t> bytes;
    std::uint64_t inode = 0, offset = 0, user_lsn = 0, dirty_since = 0;
    // Set by the decoder for visitors. Never trusted on append.
    std::uint32_t checksum = 0;
    std::uint64_t position = 0;
    const prepared_page* prepared = nullptr;
};

struct inspection
{
    head selected;
    // Indexed by leg and bank. Zero denotes an absent or torn bank.
    // A compact bank is intact only if both records agree.
    bool complete = true;
    std::array<std::array<std::uint64_t, 2>, 2> generations{};
};

// Offline only. Verify the entire protected interval before delivering
// (applied, committed] or, without a base, (floor, committed]. Views expire
// when the callback returns. Discard the replay if the call fails.
using visitor = std::function<void(const anchor&, operation, std::span<const item>)>;

inspection inspect(
    const binding& config,
    const devices& media,
    std::optional<recovery_points> base = {},
    const visitor& visit = {}
);

// Only for a known current survivor. A whole-device rollback cannot be
// detected without an independent witness.
inspection inspect_survivor(
    const binding& config,
    std::uint32_t ordinal,
    std::shared_ptr<storage_device> survivor,
    std::optional<recovery_points> base = {},
    const visitor& visit = {}
);

// Requires a fresh epoch and blank head slots. Opening never formats.
void format(const binding& config, const devices& media);

class mirror_io;

class writer
{
public:
    // Verify before bringing lagging or torn heads into agreement.
    // The leased devices must not silently change images. Diagnostic
    // verification also rechecks the old heads and reads back new writes.
    // Replay under the writer leases. A rejected transaction stops open
    // before any flush or head repair. Discard the view on any failure.
    writer(
        binding config,
        devices media,
        std::optional<recovery_points> base = {},
        bool verify_writes = false,
        const visitor& replay = {}
    );
    ~writer();
    writer(const writer&) = delete;
    writer& operator=(const writer&) = delete;

    const head& durable() const
    {
        return head_;
    }

    // First byte not reserved by append, including any PAD and segment
    // header. Like durable(), read under the caller's append guard.
    std::uint64_t reserved_end() const
    {
        return visible_.end;
    }

    // One caller-defined group. Admission copies the items and reserves all
    // ring bytes. A clean refusal leaves earlier appends committable.
    anchor append(operation type, std::span<const item> items);
    // Submit immutable body ranges ahead of the commit flush. Only
    // call when all records in the group have no native dependency.
    void stage_body();
    // With a held guard, permit append and durable() while the frozen
    // group is on the device. The caller still serializes all other
    // operations including staging, release and other commits.
    anchor commit(std::mutex* guard = nullptr);

    // The caller certifies that the base through this committed point is
    // durable and that no reader still needs the released segments.
    void release(const anchor& point);
    // Advance only F. Keep the volatile group private until its native
    // dependencies are ready. D and the pending group's positions stay put.
    void release_committed(const anchor& point);

private:
    binding config_;
    devices media_;
    std::array<std::shared_ptr<void>, 2> leases_;
    std::unique_ptr<mirror_io> io_;
    head head_;
    anchor visible_;
    std::vector<byte_buffer> pending_;
    byte_buffer spare_;
    std::size_t staged_ = 0;
    std::uint64_t staged_bytes_ = 0;
    // One entry per frame above F, including pending appends. Each
    // occupies at least one alignment unit, even after a short release.
    std::deque<std::pair<anchor, digest>> retained_;
    bool verify_writes_, failed_ = false;

    void publish(head next, std::mutex* guard = nullptr);
    void persist(const head& next, const std::vector<byte_buffer>& body);
};
} // namespace tau::shora::write_log
