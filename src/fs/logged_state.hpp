#pragma once
#include <tau/shora/fs/dirty_set.hpp>
#include <tau/shora/fs/logged_session.hpp>
#include "../meta/write_log_format.hpp"
#include "names.hpp"

#include <bit>
#include <condition_variable>
#include <deque>
#include <list>
#include <numeric>
#include <ranges>
#include <variant>

namespace tau::shora
{
namespace logged_detail
{
namespace wl = write_log;
using op = wl::operation;
using items = std::span<const wl::item>;
constexpr auto page = wl::block_bytes;

// A CARRY contains a 33-byte descriptor and one page. All framing
// and both item headers fit in one sector.
inline std::uint64_t copy_bytes(const wl::binding& config)
{
    return page + config.alignment;
}

inline std::uint64_t ring_frames(const wl::binding& config)
{
    // Discount one partial floor. Byte and copy funding still check exact positions.
    const auto per = (config.segment_bytes - page) / copy_bytes(config);
    return (config.segments - 1) * per;
}

inline std::uint64_t frame_limit(const wl::binding& config)
{
    return std::clamp<std::uint64_t>(ring_frames(config), 16384, 1 << 24);
}

// One framing block holds the inode, both edge descriptors, up to
// 17 zone spans and a running CRC for every page of a 1 MiB request.
constexpr std::size_t direct_limit = 1_MiB;
constexpr std::size_t direct_spans = 17;
constexpr std::size_t reference_headroom = 64_MiB / page;
constexpr std::size_t step_frames = 128;
constexpr std::size_t small_turn_frames = 1024;
constexpr std::size_t inline_pages = 16_MiB / page;
constexpr std::size_t max_install_pages = 32_MiB / page;
constexpr std::size_t group_pages = 64_MiB / page;

struct short_ticket
{
};

constexpr std::size_t segment_frames = wl::max_segment_bytes / page;
// A new mapping cannot split an old run. Even extending a migrated
// 1 MiB predecessor can add at most two missing proof records.
constexpr unsigned new_slots = 3, rewrite_slots = 25;

struct image_charge
{
    unsigned total = 0, fresh = 0;

    void add(unsigned slots, bool inherited)
    {
        total += slots;
        fresh += inherited ? 0 : slots;
    }
};

constexpr std::size_t step_copies = logged_session::inline_limit / page;
// Height 41 requires F(43) - 1 nodes, more than the largest arena.
// One AVL erase (including rotations), two retained runs with proofs
// and one incoming run. A long cut uses two splits and a join instead.
constexpr std::uint64_t tree_height = 40;
constexpr std::uint64_t image_pairs = 6 * tree_height + 25;
constexpr std::uint64_t range_pairs = 26 * tree_height + 24;

inline std::uint64_t millis(std::int64_t ns)
{
    return static_cast<std::uint64_t>(std::max<std::int64_t>(ns, 0)) / 1000000;
}

inline std::uint64_t aligned(std::uint64_t offset)
{
    return offset / page * page;
}

inline void valid(bool condition)
{
    require(condition, errc::corrupt, "invalid shoraFS log transaction");
}

inline bool zero(std::span<const std::uint8_t> bytes)
{
    return std::ranges::all_of(bytes, [](auto b) { return !b; });
}
} // namespace logged_detail

using namespace logged_detail;

struct logged_session::state
{
    // A slot stays allocated for the session. Reuse changes its absolute
    // log position, so stale hints miss even across a ring wrap. A group
    // joins the LRU in one splice only after commit on all legs.
    struct image
    {
        std::uint64_t position = 0;
        std::shared_ptr<const byte_buffer> bytes{};
    };

    using slots = std::list<image>;
    mutable slots images;
    slots pending, committing;
    std::size_t image_limit = 0;

    struct location
    {
        std::uint64_t position;
        mutable std::optional<slots::iterator> slot{};

        bool resident() const
        {
            return slot && (*slot)->position == position;
        }

        slots::iterator current() const
        {
            valid(resident());
            return require_value(slot, errc::corrupt, "missing logged page");
        }
    };

    struct dirty
    {
        // The independent installer owns its small replay batch outright.
        std::variant<byte_buffer, location> data;
        std::uint32_t crc;
        std::uint64_t since, lsn, user_lsn;
        std::uint64_t length = page;
        unsigned slots = new_slots;
        std::shared_ptr<const shora_fs::extent> direct{};
    };

    struct clean_image
    {
        dirty_set::key id{};
        location ref{};
        std::uint32_t crc = 0;
    };

    std::vector<clean_image> recent;

    // Fixed chains and FIFO replacement. An entry never owns or
    // reserves its log range. Zero is the end of a chain.
    struct ring_image
    {
        dirty_set::key id{};
        std::uint64_t position = 0;
        std::uint32_t crc = 0, next = 0;
    };

    std::vector<ring_image> ring;
    std::vector<std::uint32_t> buckets;
    std::uint32_t cursor = 0;
    std::uint64_t installed_hits = 0, installed_log_hits = 0, installed_misses = 0, installed_rejected = 0;
    std::uint32_t& link(dirty_set::key id);
    void remove_image(dirty_set::key id);
    void remember(dirty_set::key id, const dirty& value);
    bool intact(std::uint64_t position) const;
    clean_image& candidate(dirty_set::key id);
    bool eligible(dirty_set::key id) const;
    void invalidate(std::uint64_t ino, std::uint64_t start, std::uint64_t stop);

    void prepare_images(std::size_t count) const;
    void commit_images();
    const dirty* inline_page(std::uint64_t ino, std::uint64_t offset) const;
    const byte_buffer& load(const dirty& value) const;
    void fetch(std::span<const dirty* const> batch) const;
    void prefetch(const dirty_set::pack& plan) const;

    struct inode
    {
        file info;
        std::uint64_t base_end = 0;
        std::uint32_t tree_root = shora_fs::none;
        std::map<std::uint64_t, dirty> pages{};
        // One entry per inline page or visible piece of a direct span.
        // A split shares the original extent and its CRC prefix states.
        decltype(pages)::const_iterator lower_image(std::uint64_t offset) const;
        bool has_image(std::uint64_t offset) const;
        // Disjoint page-aligned masks over the base. New images take precedence.
        std::map<std::uint64_t, std::uint64_t> holes{};
        // Outstanding clip records for this inode, in storage order.
        std::uint64_t first_clip = 0, last_clip = 0, clipped = UINT64_MAX;
        std::uint64_t copies = 0;
        void mask(std::uint64_t start, std::uint64_t end, const std::function<void()>& visit = {});
        std::uint64_t next_boundary(std::uint64_t pos, bool& hole) const;
    };

    // Only the transaction's logical result crosses the media boundary.
    // Namespace edits set both parent times to the same recorded instant.
    struct transaction
    {
        op type;
        file result;
        std::uint64_t old_size = 0, offset = 0, length = 0;
        std::uint64_t source = 0, victim = 0;
        std::string from{};
        std::int64_t time = 0;
        bool keep = false, exchange = false;

        // The predecessor may be hidden by this very after-image when
        // an HDD cut falls between two partial writes.
        std::vector<std::uint64_t> previous{};

        std::uint64_t installing = 0;
        std::vector<shora_fs::extent> direct{};
        byte_buffer encode(std::uint64_t zone_length) const;
        static transaction decode(op type, items frame, std::uint64_t zone_length);
    };

    using key = std::pair<std::uint64_t, std::string>;
    std::shared_ptr<stripe_array> array;
    std::shared_ptr<shora_fs> base;
    // Only the installer mutates the physical graph. The foreground
    // dereferences reader instead until the verified switch.
    std::unique_ptr<state> installer;
    shora_fs* reader = nullptr;
    std::uint64_t installing = 0;
    shora_fs::statistics disk_usage{};
    std::uint64_t visible_bytes = 0, visible_files = 0;
    const shora_fs& physical(const inode& node) const;
    std::unique_ptr<wl::writer> writer;
    wl::binding config;
    wl::devices logs;
    std::uint64_t destination = 0, span_pages = 0, ticket_pages = 0, packed = 0;
    std::uint64_t soft_reserve = 0, zone_pages = 0;

    // Small rings keep their page allowance. A large ring can retain
    // compact spans. Budget 128 bytes of CRC states per unit and four
    // units per span for its map entry, descriptor and pin. Count
    // hidden versions until verified retirement, just like data space.
    std::uint64_t reference_limit() const
    {
        return std::clamp<std::uint64_t>(config.segment_bytes * config.segments / page, 128_MiB / page, 2_GiB / page);
    }

    std::uint64_t reference_cost(std::uint64_t pages, std::size_t spans) const
    {
        if (config.segment_bytes * config.segments < 2_GiB)
        {
            return pages;
        }
        return std::min<std::uint64_t>(pages, (pages + 31) / 32 + 4 * spans);
    }

    std::uint64_t referenced = 0, reference_units = 0;
    std::uint64_t reference_tail = 0, reference_depth = 0;
    std::uint64_t pending_pages = 0;
    std::uint64_t stream_ino = 0, stream_end = 0;
    // Volatile high water for direct overwrites. Only forward progress
    // over dirty data renews the lease on the next part of the file.
    std::uint64_t rewrite_ino = 0, rewrite_end = 0, rewrite_until = 0;
    static constexpr auto reorder_bytes = 16_MiB;
    bool covering(std::uint64_t stamp) const;
    std::mutex* request_mutex = nullptr;
    void (*handoff)() = nullptr;
    mutable std::condition_variable_any submitted;

    void before_wait() const
    {
        if (handoff)
        {
            handoff();
        }
    }

    template <class Predicate>
    void await_submission(Predicate ready) const
    {
        if (!ready())
        {
            before_wait();
            submitted.wait(*request_mutex, ready);
        }
    }

    template <class F>
    void outside(F work);
    bool submitting = false, folding = false, flushing = false, publishing = false;
    std::uint64_t inline_until = 0, bypass_pages = 0;
    bool hold_appends = false;
    bool inline_append(std::size_t bytes) const;
    // Callbacks completing visible references outside the guard.
    unsigned landing = 0;
    void settle_direct();
    void progress_direct();

    // The installer owns [destination, next). During its member I/O,
    // reserve consecutive writes behind that pack in the same zone.
    // Until F moves they are visible from RAM and cannot enter D.
    struct append_queue
    {
        std::uint64_t next = 0, generation = 0, room = 0, pages = 0;
        std::map<std::uint64_t, byte_buffer> requests;
    } queued;

    state* foreground = nullptr; // Installer only. Access under the request mutex.
    bool speculative = false;
    // Scattered writes need more paths as the file fragments. Remember
    // a smaller trial width after hitting the index limit.
    std::size_t inline_frames = 10_MiB / page;
    std::size_t group_limit = group_pages;
    bool grouped = false, stopped = false;
    std::stop_token shutdown;
    std::stop_source group_stop{std::nostopstate};
    std::size_t group_budget(std::size_t budget) const;
    void reserve_queue(std::size_t images);
    void submit_queued(std::unique_lock<std::mutex>& guard);

    // Verified anchors and the information needed to rebase the suffix
    // without rereading its payloads. One predecessor per complete image.
    struct record
    {
        wl::anchor point{};
        std::vector<std::uint64_t> previous{};
        std::uint64_t slots = 0, next_clip = 0, clip = 0;
        unsigned survivors = 0, transferred = 0, image_slots = 0;
        std::uint64_t hole_end = 0;
        std::uint64_t before = 0, after = 0, metadata = 0;
        std::uint64_t ino = 0, mapped_pages = 0;
        bool appending = false, overwrite = false, attributes = false, creation = false;

        bool groupable() const
        {
            return attributes || creation || overwrite || (appending && !direct_pages);
        }

        std::uint64_t first = 0, direct_pages = 0;
        std::vector<band_pin> pins{};

        std::uint64_t tree_pairs(unsigned images, bool continuing = false) const
        {
            if (direct_pages)
            {
                // One contiguous logical cut, then at most one insert
                // per zone and two separately funded edge images.
                const auto cut = appending ? 0 : range_pairs;
                return std::min(mapped_pages, cut + (tree_height + new_slots) * pins.size() + image_pairs * images);
            }
            if (appending && images)
            {
                // Sorted inserts after EOF only touch the existing right
                // spine. Allow one predecessor erase and its proofs if
                // the entire append extends a physically adjacent run.
                return std::min(mapped_pages, images + (continuing ? 0 : 4 * tree_height + 12));
            }
            // Only a shrink or punch carries a separate slot charge
            // on a content frame. Image charges follow previous[].
            const auto cut = ino && slots ? range_pairs : 0;
            return std::min(mapped_pages, cut + image_pairs * images);
        }

        std::size_t fresh(std::uint64_t through) const
        {
            return std::ranges::count_if(previous, [&](auto source) { return source <= through; });
        }
    };

    // Consecutive edits on one file publish just one inode pair and
    // one resulting tree. Keep the path bound as well as the page cap.
    struct edit_size
    {
        std::uint64_t pairs = 0, previous = 0, tree = 0;
        bool appending = false;
        void add(const record& entry);
    };

    // Snapshot at H. Admission must not inspect the changing physical
    // graph or acquire a member lock while the installer is running.
    struct arena
    {
        std::uint64_t pages, levels, dirty, high, slots, files, next, orphans;
        bool fits(std::uint64_t before, std::uint64_t after, std::uint64_t pairs, bool contiguous = false) const;
    } index{};

    std::uint64_t carry_pairs = 0;
    std::uint64_t ceiling(std::uint64_t slots, std::uint64_t pages, bool create) const;

    std::deque<record> records;

    // Retirement can discard already installed records in slices.
    // V tracks the back even while H and the old charges stay fixed.
    record& record_at(std::uint64_t lsn)
    {
        valid(lsn <= space.visible && space.visible - lsn < records.size());
        return records.at(records.size() - 1 - (space.visible - lsn));
    }

    wl::inspection inspected{}; // Read-only replay, including both head copies per leg.
    std::uint64_t copies = 0, last_ms = 0;
    std::uint64_t capacity_slots = 0, capacity_pages = 0;
    std::unique_ptr<dirty_set> heat;
    // Indexed only by a live heat slot. Install the iterator on every
    // insertion, including replay. Erasing the slot retires it.
    std::vector<decltype(inode::pages)::iterator> by_slot;
    bool pressure = false, busy = false;
    std::function<std::int64_t()> now;
    std::map<std::uint64_t, inode> nodes;
    // Removed inodes keep their already charged pages until the next
    // worker slices. Inode numbers are never reused.
    decltype(nodes) discarded;
    std::size_t discarded_pages = 0, discarded_hot = 0;
    void reap(std::uint64_t through, std::unique_lock<std::mutex>* guard, const std::function<void()>& between);
    void pause(std::unique_lock<std::mutex>& guard, const std::function<void()>& between);
    // V indexes exactly the visible file pointers. The installer has
    // no heat table and indexes only its own replayed prefix.
    shora_fs::name_index names;
    mutable std::uint64_t directory_visits = 0;
    // Last modifying frame, including victims that no longer have a
    // visible name. At a cut only entries newer than H stay in the overlay.
    std::map<std::uint64_t, std::uint64_t> touched;

    struct directory
    {
        std::uint64_t parent;
        std::uint64_t end_cookie = UINT64_MAX;

        // [first, key] replaces a changed range by its one original
        // successor, or EOF. New names inside the gap cost nothing.
        struct saved
        {
            std::string first;
            std::uint64_t ino;
            bool folder;
        };

        std::map<std::string, saved> original{};
        void preserve(const std::string& name, const file* next);
        std::map<std::uint64_t, std::string> starts{{2, {}}};
    };

    std::map<std::pair<std::uint64_t, std::uint64_t>, directory> directories;

    statistics space;
    log_credits watermarks;
    mutable bool failed = false;

    wl::recovery_points reset(bool visible_index = false);
    wl::recovery_points credits();
    void reserve();
    void reserve_data();
    void plan_direct(transaction& tx, std::span<const std::uint8_t> bytes);
    void append_direct(const transaction& tx, std::span<const std::uint8_t> bytes);
    void pin_direct(record& entry, const transaction& tx);
    void limit_frames();
    bool low_credits() const;
    bool idle_fold_due() const;
    unsigned pressure_percent(log_credits& sample) const;
    unsigned pressure_percent() const;
    std::uint64_t copy_slots(std::uint64_t end) const;
    void fund(items frame) const;
    void retire(std::uint64_t ino, std::uint64_t offset, const dirty& value, bool replacing);
    void carry(items frame);
    dirty_set::request turn_request(std::size_t budget, bool force) const;
    std::uint64_t pending_ms = 0;
    std::uint64_t commit_wait_ms(std::uint64_t stamp) const;
    std::uint64_t wait_ms(const dirty_set::request& turn, std::size_t cold_pages = 0) const;
    // A summary can trigger a batch whose prefix cannot fund its copies.
    std::uint64_t idle_ms = 0, blocked_at = 0, retry_ms = 0, blocked_until = 0;
    bool blocked_cleaning = false, blocked_sweep = false;
    dirty_set::pack select(std::size_t budget, bool force, bool trial = false);
    drain_result drain(
        std::size_t budget,
        bool force,
        std::unique_lock<std::mutex>* guard = nullptr,
        const std::function<void()>& between_slices = {},
        std::uint64_t start_ns = 0
    );
    void filter(const std::function<bool(dirty_set::key, std::uint64_t)>& selected);
    void verify_pack(bool require_all = true) const;
    void verify_edit(shora_fs::edit& tx, const byte_buffer& context, std::span<const std::uint8_t> pack) const;
    void publish(
        const wl::anchor& applied,
        const wl::anchor& required,
        drain_result& result,
        std::unique_lock<std::mutex>* guard = nullptr
    );
    void copy_pages(wl::writer& media, const dirty_set::pack& plan);
    void member_work(
        std::unique_lock<std::mutex>* guard,
        const std::function<void()>& run,
        const std::function<void()>& finish = {}
    );
    void install_step(
        const dirty_set::pack& plan,
        drain_result& result,
        std::unique_lock<std::mutex>* guard,
        const std::function<void()>& between_slices = {}
    );
    void replay_step(
        std::uint64_t start,
        std::uint64_t span,
        wl::head prefix,
        const wl::anchor& required,
        const dirty_set::pack& plan,
        drain_result& result,
        std::unique_lock<std::mutex>* guard
    );
    void install_all(wl::writer& media, drain_result& result);
    void rebase(
        const dirty_set::pack& plan,
        drain_result& result,
        std::unique_lock<std::mutex>* guard,
        const std::function<void()>& between_slices
    );
    void check_health() const;
    void live() const;
    void writable() const;
    const file* visible(std::uint64_t ino) const;
    const file& info(std::uint64_t ino) const;
    const inode& view(std::uint64_t ino, inode& clean) const;
    void shadow(std::uint64_t ino);
    void forget(std::uint64_t ino);
    void children(std::uint64_t parent, const std::function<bool(const file&)>& visit) const;
    std::uint64_t find(const key& name) const;
    bool empty(std::uint64_t ino) const;
    mutable stripe_array::page_probe::table loading{};

    struct scan_job;

    struct scan_stream
    {
        std::uint64_t ino = 0, high = 0, step = 0, used = 0;
        std::uint32_t recent = 0;
        bool cold = false;
        std::uint64_t first = 0, end = 0, next_probe = 0, visible = 0;
        std::size_t window = 0, bytes = 0;
        std::weak_ptr<scan_job> job{};
    };

    std::array<scan_stream, 2> scans{};
    scan_limits limits{};
    fragment_stats fragments{};
    std::uint64_t scan_tick = 0;
    std::size_t scan_limit = 0;
    bool scans_paused = false;
    void trim_scans();
    std::function<void()> scan_hint(std::uint64_t ino, std::uint64_t offset, std::size_t length);
    fragment_stats::result fill_scan(scan_stream& stream, scan_job& job);
    std::function<void()> hint(std::uint64_t ino, std::uint64_t offset, stripe_array::page_probe* probe) const;
    void fill_hint(std::uint64_t ino, std::uint64_t offset, stripe_array::page_probe& pages) const;
    byte_buffer read(
        const inode& node,
        std::uint64_t offset,
        std::size_t length,
        stripe_array::read_plan* plan = nullptr
    ) const;
    file add(bool directory, const key& name, std::optional<attributes> initial);
    void remove(bool directory, const key& name, bool keep = false);
    bool mapped(const inode& node, std::uint64_t offset) const;

    std::uint64_t allocated(const inode& node, std::uint64_t start, std::uint64_t end);
    void submit(
        transaction tx,
        std::span<byte_buffer> images = {},
        std::span<const std::uint64_t> offsets = {},
        std::span<const std::uint8_t> payload = {},
        const wl::prepared_page* prepared = nullptr
    );
    void apply(
        std::uint64_t lsn,
        op type,
        items frame,
        std::span<byte_buffer> images = {},
        std::span<const std::uint8_t> payload = {}
    );
    void namespace_edit(transaction tx, items frame);
    void content(
        transaction tx,
        items frame,
        std::span<byte_buffer> images,
        std::span<const std::uint8_t> payload,
        std::uint32_t slot = 0
    );
    void admit(
        op type,
        items frame,
        std::uint64_t slots,
        std::uint64_t metadata,
        const file* data = nullptr,
        std::vector<std::uint64_t> previous = {},
        image_charge charge = {},
        const transaction* direct = nullptr
    );
    void prepare_native();
    void finish_native();
    void sync(std::unique_lock<std::mutex>* guard = nullptr, bool foreground_sync = false);
};
} // namespace tau::shora
