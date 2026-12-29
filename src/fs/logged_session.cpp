#include <tau/shora/fs/dirty_set.hpp>
#include <tau/shora/fs/logged_session.hpp>
#include "../meta/write_log_format.hpp"
#include "names.hpp"

#include <bit>
#include <numeric>
#include <ranges>

namespace tau::shora
{
namespace
{
namespace wl = write_log;
using op = wl::operation;
using items = std::span<const wl::item>;
constexpr auto page = wl::block_bytes;
constexpr std::size_t max_frames = 16384;
constexpr std::size_t step_frames = 128;
constexpr std::size_t step_copies = logged_session::inline_limit / page;
constexpr std::size_t max_dirty = paged_index::max_deferred_changes / 2 / 25;

std::uint64_t millis(std::int64_t ns)
{
    return static_cast<std::uint64_t>(std::max<std::int64_t>(ns, 0)) / 1000000;
}

std::uint64_t aligned(std::uint64_t offset)
{
    return offset / page * page;
}

void valid(bool condition)
{
    require(condition, errc::corrupt, "invalid shoraFS log transaction");
}

bool zero(std::span<const std::uint8_t> bytes)
{
    return std::ranges::all_of(bytes, [](auto b) { return !b; });
}
} // namespace

struct logged_session::state
{
    struct dirty
    {
        byte_buffer bytes;
        std::uint32_t crc;
        std::uint64_t since, lsn, user_lsn;
    };

    struct inode
    {
        file info;
        std::uint64_t base_end = 0;
        std::map<std::uint64_t, dirty> pages{};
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

        // The predecessor may be hidden by this very after-image when
        // an HDD cut falls between two partial writes.
        std::vector<std::uint64_t> previous{};

        byte_buffer encode() const;
        static transaction decode(op type, items frame);
    };

    using key = std::pair<std::uint64_t, std::string>;
    std::unique_ptr<stripe_array> array;
    std::unique_ptr<shora_fs> base;
    std::unique_ptr<wl::writer> writer;
    wl::binding config;
    wl::devices logs;
    std::uint64_t destination = 0, ticket_pages = 0, packed = 0;

    // Verified anchors and the information needed to rebase the suffix
    // without rereading its payloads. One predecessor per complete image.
    struct record
    {
        wl::anchor point{};
        std::vector<std::uint64_t> previous{};
        std::uint64_t slots = 0, shrink = 0, clip = 0;
        unsigned survivors = 0;

        std::size_t fresh(std::uint64_t through) const
        {
            return std::ranges::count_if(previous, [&](auto source) { return source <= through; });
        }
    };

    std::vector<record> records;
    std::uint64_t copies = 0, last_ms = 0;
    std::uint64_t capacity_slots = 0, capacity_pages = 0;
    std::unique_ptr<dirty_set> heat;
    bool pressure = false;
    std::function<std::int64_t()> now;
    std::map<std::uint64_t, inode> nodes;
    std::map<key, std::uint64_t> names;
    // Last modifying frame, including victims that no longer have a
    // visible name. At a cut only entries newer than H stay in the overlay.
    std::map<std::uint64_t, std::uint64_t> touched;

    struct saved_view
    {
        std::uint64_t rewound = 0;
        file root_info;
        decltype(nodes) entries;
        decltype(touched) changes;
    };

    statistics space;
    mutable bool failed = false;

    void remove_entries(const decltype(touched)& changes, saved_view* save = nullptr);
    wl::recovery_points reset(saved_view* save = nullptr);
    wl::recovery_points credits();
    void reserve();
    void limit_frames();
    std::uint64_t copy_slots(std::uint64_t end) const;
    void fund(std::size_t images) const;
    void retire(std::uint64_t ino, std::uint64_t offset, const dirty& value, bool replacing);
    void carry(items frame);
    dirty_set::pack select(std::size_t budget, bool force);
    drain_result drain(std::size_t budget, bool force);
    void filter(const dirty_set& latest, std::uint64_t through);
    void verify_pack() const;
    void verify_edit(shora_fs::edit& tx, const byte_buffer& context, std::span<const std::uint8_t> pack) const;
    void publish(const wl::anchor& applied, const wl::anchor& required, drain_result& result);
    void copy_pages(wl::writer& media, const dirty_set::pack& plan);
    void install_step(wl::writer& media, const dirty_set::pack& plan, drain_result& result);
    void install_all(wl::writer& media, drain_result& result);
    void rebase(saved_view& visible, drain_result& result);
    void live() const;
    void writable() const;
    const inode& get(std::uint64_t ino) const;
    std::uint64_t find(const key& name) const;
    bool empty(std::uint64_t ino) const;
    byte_buffer read(const inode& node, std::uint64_t offset, std::size_t length) const;
    std::uint64_t allocation(const inode& node, std::uint64_t size) const;
    file add(bool directory, const key& name, std::optional<attributes> initial);
    void remove(bool directory, const key& name);
    void submit(transaction tx, const std::vector<byte_buffer>& images = {});
    void apply(std::uint64_t lsn, op type, items frame);
    void namespace_edit(transaction tx, items frame);
    void content(transaction tx, items frame);
    void admit(op type, items frame, std::uint64_t slots, std::vector<std::uint64_t> previous = {});
    void sync();
};

byte_buffer logged_session::state::transaction::encode() const
{
    encoder e;
    e.u32(2);
    e.u64(result.ino);
    e.u64(result.parent);
    e.string(result.name);
    e.u8(result.directory);
    e.u64(result.size);
    shora_fs::encode_attributes(e, result);
    if (type == op::write || type == op::setattr)
    {
        e.u64(old_size);
        if (type == op::write)
        {
            e.u64(offset);
            e.u64(length);
        }
        for (auto source : previous)
        {
            e.u64(source);
        }
    }
    else
    {
        e.u64(std::bit_cast<std::uint64_t>(time));
        if (type == op::rename)
        {
            e.u64(source);
            e.string(from);
            e.u64(victim);
        }
    }
    return std::move(e.bytes);
}

logged_session::state::transaction logged_session::state::transaction::decode(op type, items frame)
{
    valid(!frame.empty() && frame.front().type == wl::item_type::metadata && type <= op::rename);
    decoder d{frame.front().bytes};
    require(d.u32() == 2, errc::unsupported, "unknown shoraFS log record");
    transaction tx{type, {}};
    auto& f = tx.result;
    f.ino = d.u64();
    f.parent = d.u64();
    f.name = d.string();
    const auto directory = d.u8();
    valid(directory <= 1);
    f.directory = directory;
    f.size = d.u64();
    valid(f.size <= INT64_MAX && (!f.directory || !f.size));
    shora_fs::decode_attributes(d, f);
    if (type == op::write || type == op::setattr)
    {
        tx.old_size = d.u64();
        if (type == op::write)
        {
            tx.offset = d.u64();
            tx.length = d.u64();
        }
        valid(frame.size() <= 2 + inline_limit / page);
        for (std::size_t i = 1; i < frame.size(); ++i)
        {
            tx.previous.push_back(d.u64());
        }
    }
    else
    {
        valid(frame.size() == 1 && f.ino > root && shora_fs::valid_name(f.name));
        tx.time = std::bit_cast<std::int64_t>(d.u64());
        if (type == op::rename)
        {
            tx.source = d.u64();
            tx.from = d.string();
            tx.victim = d.u64();
        }
    }
    d.end();
    return tx;
}

logged_session::logged_session(
    const zoned_file_set& members,
    const std::string& volume,
    const wl::devices& logs,
    mode access,
    std::optional<std::uint64_t> lost_leg_bytes,
    std::function<std::int64_t()> now
)
    : state_(std::make_unique<state>())
{
    require(access == mode::writable || access == mode::read_only, errc::invalid, "invalid log session mode");
    require(access != mode::writable || now, errc::invalid, "missing session clock");
    auto& s = *state_;
    s.now = std::move(now);
    s.logs = logs;
    s.array = write_log_fence::open(members, volume, logs, access == mode::writable, lost_leg_bytes, s.config);
    const auto points = s.reset();
    dirty_set::policy options;
    options.batch_pages = batch_pages;
    options.batch_ms = 30000;
    options.critical_percent = 95;
    // The next common boundary can span multiple physical stripes
    // (for example a 6 KiB RAID5 stripe and 4 KiB file pages).
    const auto stripe = s.array->stripe_bytes();
    options.stripe_pages = stripe / std::gcd(stripe, page);
    options.ticket_pages = std::max<std::size_t>(1, s.ticket_pages);
    s.heat = std::make_unique<dirty_set>(max_dirty, options);
    const wl::visitor replay = [&](const auto& point, op type, items frame)
    {
        s.apply(point.lsn, type, frame);
        s.records.back().point = point;
    };
    if (access == mode::writable)
    {
        s.writer = std::make_unique<wl::writer>(s.config, logs, points, true, replay);
        if (s.writer->durable().floor != points.applied)
        {
            s.verify_pack();
        }
        write_log_fence::resume(*s.array, !s.space.visible);
        // A checkpoint may have reached only part of the roster before
        // the cut. Finish and verify every certificate before catching F
        // up to H, even when there is nothing left to replay.
        s.writer->release(points.applied);
    }
    else if (lost_leg_bytes)
    {
        const auto leg = logs[0] ? 0U : 1U;
        wl::inspect_survivor(s.config, leg, logs[leg], points, replay);
    }
    else
    {
        wl::inspect(s.config, logs, points, replay);
    }
    s.space.committed = s.space.visible;
    s.limit_frames();
}

logged_session::~logged_session() = default;

// Drop all changed names before restoring any of them. A replacement
// can span two directories and either name may already be reused.
void logged_session::state::remove_entries(const decltype(touched)& changes, saved_view* save)
{
    for (auto ino : std::views::keys(changes))
    {
        if (auto entry = nodes.extract(ino))
        {
            const auto& f = entry.mapped().info;
            valid(names.erase({f.parent, f.name}) == 1);
            if (save)
            {
                save->entries.insert(std::move(entry));
            }
        }
    }
}

// Start from the checked physical graph. Only open visits the entire
// namespace. Leave unchanged neighbours in place for link and path checks.
wl::recovery_points logged_session::state::reset(saved_view* save)
{
    if (!base)
    {
        base.reset(
            new shora_fs(*array, config.volume, shora_fs::mode::check, 0, 3, {}, nullptr, shora_fs::log_access::replay)
        );
        require(base->format_version() == 3, errc::unsupported, "write log requires shoraFS Format 3");
        for (const auto& [ino, item] : base->nodes_)
        {
            touched.emplace(ino, 0);
        }
    }
    if (save)
    {
        save->root_info = std::move(nodes.at(root).info);
    }
    nodes.insert_or_assign(root, inode{base->root_info_});
    remove_entries(touched, save);
    decltype(touched) orphans;
    for (auto ino : std::views::keys(touched))
    {
        if (save)
        {
            ++save->rewound;
        }
        if (auto it = base->nodes_.find(ino); it != base->nodes_.end())
        {
            const auto& f = it->second.info;
            if (f.parent == shora_fs::unlinked)
            {
                orphans.emplace(ino, 0);
                continue;
            }
            nodes.emplace(ino, inode{f, f.size});
            valid(names.emplace(key{f.parent, f.name}, ino).second);
        }
    }
    if (save)
    {
        save->changes = std::move(touched);
    }
    touched = std::move(orphans);
    return credits();
}

wl::recovery_points logged_session::state::credits()
{
    const auto& fs = *base;
    const auto zero = wl::format_v1::genesis(config);
    const auto points = fs.log_points_.value_or(wl::recovery_points{zero, zero});
    space = {};
    space.applied = space.committed = space.visible = points.applied.lsn;
    space.next_inode = fs.next_;
    space.free_frames = max_frames;
    records.clear();
    records.reserve(max_frames);
    copies = 0;
    packed = 0;
    reserve();
    capacity_slots = space.free_slots;
    capacity_pages = space.free_pages;
    return points;
}

void logged_session::state::reserve()
{
    const auto& fs = *base;
    // Bound the *entire* dense high-water tree, even if a shrink
    // changes every AVL link. Allow both old and new radix images,
    // plus the index's spare path. Every slot is a pair in one leaf.
    const auto stats = array->index_stats(fs.index_);
    const auto levels = stats.height + 1U;
    const auto limit = std::min(array->index_dirty_limit(fs.index_), (stats.total_pages - levels) / 2);
    auto fits = [&](std::uint64_t slots)
    {
        auto count = slots;
        std::uint64_t pages = 0;
        for (unsigned i = 0; i < levels; ++i)
        {
            count = (count + (i ? 63 : 31)) / (i ? 64 : 32);
            pages += count;
        }
        return pages <= limit;
    };
    std::uint64_t low = 0;
    auto high = std::min<std::uint64_t>(fs.limit_, paged_index::max_deferred_changes / 2);
    while (low < high)
    {
        const auto mid = (low + high + 1) / 2;
        if (fits(mid))
        {
            low = mid;
        }
        else
        {
            high = mid - 1;
        }
    }
    if (fs.high_ > low)
    {
        space.free_frames = 0;
        return;
    }
    space.free_slots = fs.free_.size() + low - fs.high_;

    // A contiguous run of at most 64 checksum keys touches at most
    // two paths, even with a carried partial stripe. Native v9 reserves
    // these paths on top of the dense checksum tree.
    const auto stripe = array->stripe_bytes();
    ticket_pages = std::min<std::uint64_t>(
                       stripe_array::indexed_write_limit(stripe),
                       (paged_index::max_changes / array->checksum_slots()) * stripe
                   )
                   / page;
    const auto zones = array->report_volume(config.volume);
    const auto empty = std::ranges::count(zones, zone_state::empty, &stripe_zone_report::state);
    if (!empty)
    {
        return;
    }
    // Select one append stream for this backlog. All batches must fit
    // without a reset, even if none of their overwritten pages die.
    unsigned active = 0;
    unsigned open = 0;
    for (const auto& z : array->report_zones())
    {
        active += z.state != zone_state::empty && z.state != zone_state::full;
        open += z.state == zone_state::implicit_open || z.state == zone_state::explicit_open;
    }
    const auto layout = array->journal_layout();
    for (const auto& z : zones)
    {
        const auto used = z.wp - z.start;
        const bool opened = z.state == zone_state::implicit_open || z.state == zone_state::explicit_open;
        if (z.state == zone_state::full || (!opened && open >= layout.logical_max_open)
            || (!used && (empty <= 1 || active >= layout.logical_max_active))
            || (array->active_tails_ >= array->tail_limit() && !(used * array->block_size() % stripe)))
        {
            continue;
        }
        const auto pages = (z.capacity - used) / fs.sectors_;
        if (pages > space.free_pages)
        {
            destination = z.wp;
            space.free_pages = pages;
        }
    }
}

// Reserve an edit per outstanding frame, one for detach and native
// checkpoints for folding, remap and both detach banks. Apply this to
// new admissions only. A recovery checkpoint must never block replay.
void logged_session::state::limit_frames()
{
    const auto backlog = space.visible - space.applied;
    auto limit = [&](std::uint64_t counter, std::uint64_t extra)
    {
        const auto remaining = UINT64_MAX - counter;
        const auto held = backlog + extra;
        space.free_frames = std::min(space.free_frames, remaining > held ? remaining - held : 0);
    };
    if (writer)
    {
        limit(writer->durable().generation, 1);
    }
    limit(base->transaction_, 1);
    limit(array->store_.sequence(), 4);
}

void logged_session::state::live() const
{
    require(!failed, errc::io, "logged session needs reassembly");
}

void logged_session::state::writable() const
{
    live();
    require(writer != nullptr, errc::read_only, "read-only logged session");
}

const logged_session::state::inode& logged_session::state::get(std::uint64_t ino) const
{
    live();
    const auto it = nodes.find(ino);
    require(it != nodes.end(), errc::invalid, "missing inode");
    return it->second;
}

std::uint64_t logged_session::state::find(const key& name) const
{
    require(get(name.first).info.directory, errc::invalid, "not a directory");
    const auto it = names.find(name);
    return it == names.end() ? 0 : it->second;
}

bool logged_session::state::empty(std::uint64_t ino) const
{
    const auto it = names.lower_bound({ino, {}});
    return it == names.end() || it->first.first != ino;
}

logged_session::statistics logged_session::stats() const
{
    state_->live();
    auto result = state_->space;
    result.reserved_pages = state_->capacity_pages - result.free_pages;
    result.reserved_copies = state_->copies;
    return result;
}

std::optional<logged_session::file> logged_session::stat(std::uint64_t ino) const
{
    state_->live();
    const auto it = state_->nodes.find(ino);
    if (it == state_->nodes.end())
    {
        return {};
    }
    return it->second.info;
}

std::optional<logged_session::file> logged_session::lookup(const std::string& name, std::uint64_t parent) const
{
    return stat(state_->find({parent, name}));
}

std::vector<logged_session::file> logged_session::list(std::uint64_t parent) const
{
    require(state_->get(parent).info.directory, errc::invalid, "not a directory");
    std::vector<file> result;
    const auto& names = state_->names;
    for (auto it = names.lower_bound({parent, {}}); it != names.end() && it->first.first == parent; ++it)
    {
        result.push_back(state_->get(it->second).info);
    }
    return result;
}

void logged_session::state::sync()
{
    live();
    if (writer && space.visible != space.committed)
    {
        failed = true;
        try
        {
            space.committed = writer->commit().lsn;
        }
        catch (const error& e)
        {
            throw error(errc::io, e.what());
        }
        failed = false;
    }
}

void logged_session::sync()
{
    state_->sync();
}

void logged_session::audit()
{
    auto& s = *state_;
    s.writable();
    s.failed = true;
    write_log_fence::verify(*s.array);
    const shora_fs checked(
        *s.array,
        s.config.volume,
        shora_fs::mode::check,
        0,
        3,
        s.base->lease_,
        nullptr,
        shora_fs::log_access::audit
    );
    const auto head = wl::inspect(s.config, s.logs, checked.log_points_);
    valid(head.selected == s.writer->durable());
    for (unsigned i = 0; i < s.config.legs; ++i)
    {
        for (auto generation : head.generations[i])
        {
            valid(generation == head.selected.generation);
        }
    }
    s.failed = false;
}

// Check every shard of every newly sealed stripe without using the read
// cache. Include the previous partial stripe and the new replicated tail.
// The context CRC covers the exact append, including all EOF padding.
void logged_session::state::verify_pack() const
{
    const auto& pack = base->log_pack_;
    if (!pack.bytes)
    {
        valid(!pack.lba && !pack.crc);
        return;
    }
    const auto zone = pack.lba / base->zone_length_;
    valid(
        zone < base->streams_.size() && pack.lba % base->sectors_ == 0 && pack.bytes % page == 0
        && pack.bytes <= ticket_pages * page
    );
    const auto index = array->volumes_.at(config.volume).at(zone);
    const auto& z = array->mapping(index);
    const auto start = (pack.lba % base->zone_length_) * array->block_size();
    valid(array->valid_bytes(z) == checked_add(start, pack.bytes));
    const auto stripe = array->stripe_bytes();
    const auto sealed = array->stripe_count(z);
    if (sealed)
    {
        for (const auto& device : array->devices_)
        {
            valid(device->report_zone(z.band).wp == sealed * array->unit_);
        }
    }
    auto skip = start % stripe;
    std::uint32_t crc = 0;
    for (auto i = start / stripe; i < sealed; ++i)
    {
        const auto bytes = array->read_stripe(z, i, true);
        crc = extend_crc32c(crc, std::span(bytes).subspan(skip));
        skip = 0;
    }
    if (!z.tail().empty())
    {
        const auto bytes = array->encode_tail(index, z.generation, z.tail_version, z.tail());
        const auto offset = array->tail_offset(index, z.tail_version, z.tail_slot);
        for (std::uint32_t i = 0; i < array->devices_.size(); ++i)
        {
            valid(array->store_.read_auxiliary(i, offset, bytes.size()) == bytes);
        }
        crc = extend_crc32c(crc, std::span(z.tail()).subspan(skip));
    }
    valid(crc == pack.crc);
}

// The native checkpoint compares every newly written CoW page on every
// member before certification. Check the corresponding logical changes
// through the published root as well, including their reachability.
void logged_session::state::verify_edit(
    shora_fs::edit& tx,
    const byte_buffer& context,
    std::span<const std::uint8_t> pack
) const
{
    write_log_fence::verify_checkpoint(*array);
    const auto& fs = *base;
    valid(array->index_context(fs.index_) == context && array->index_stats(fs.index_).entries == fs.high_ * 2ULL);
    for (const auto& [slot, pos] : tx.modified)
    {
        const auto pair = array->index_get_pair(fs.index_, slot * 2ULL);
        valid(pair && pair->front() == tx.changes.at(pos).value && pair->back() == tx.changes.at(pos + 1).value);
    }
    auto next = destination;
    for (auto ino : std::views::keys(touched))
    {
        if (!nodes.contains(ino))
        {
            continue;
        }
        const auto& expected = fs.nodes_.at(ino);
        auto slot = expected.slot;
        auto previous = fs.next_;
        const auto item = fs.decode_inode(slot, previous, [&](auto n) { tx.modified.erase(n); });
        const auto& a = item.info;
        const auto& b = expected.info;
        valid(
            a.ino == ino && a.attrs == b.attrs && a.size == b.size && a.directory == b.directory && a.parent == b.parent
            && a.name == b.name && slot == fs.next_slot(ino) && item.tree_root == expected.tree_root
        );
        fs.check_logged_tree(item, tx, pack);
        for (const auto& [offset, value] : nodes.at(ino).pages)
        {
            const auto run = fs.tree_mapping(item, offset);
            valid(
                run && run->lba + (offset - run->offset) / array->block_size() == next
                && run->end() >= std::min(offset + page, a.size)
            );
            next += fs.sectors_;
        }
    }
    valid(tx.modified.empty() && (next - destination) * array->block_size() == pack.size());
}

void logged_session::state::publish(const wl::anchor& applied, const wl::anchor& required, drain_result& result)
{
    auto& fs = *base;
    fs.writable_ = true;
    fs.log_points_ = wl::recovery_points{applied, required};
    shora_fs::edit tx(fs);
    tx.next = space.next_inode;
    tx.put_root(nodes.at(root).info);
    auto live_bytes = fs.counters_.live;
    // Mutate only the private base. An exception fences the session.
    // A deletion also changes the next surviving higher inode's link.
    for (auto ino : std::views::keys(touched))
    {
        auto it = fs.nodes_.find(ino);
        if (it == fs.nodes_.end())
        {
            continue;
        }
        const auto& old = it->second;
        live_bytes -= old.info.allocated;
        fs.names_->erase(old.info);
        if (!nodes.contains(ino))
        {
            fs.release_tree(old, tx);
            tx.release_name(old.names);
            tx.released.push_back(old.slot);
            fs.nodes_.erase(it);
            if (auto higher = nodes.upper_bound(ino); higher != nodes.end())
            {
                touched.try_emplace(higher->first, 0);
            }
        }
    }

    byte_buffer bytes;
    bytes.reserve(packed * page);
    std::vector<shora_fs::extent> placed;
    for (auto ino : std::views::keys(touched))
    {
        if (!nodes.contains(ino))
        {
            continue;
        }
        const auto& node = nodes.at(ino);
        auto [it, fresh] = fs.nodes_.try_emplace(ino);
        auto& item = it->second;
        const bool renamed = !fresh && item.info.name != node.info.name;
        const auto old_size = item.info.size;
        item.info = node.info;
        live_bytes += item.info.allocated;
        valid(fs.names_->load(item.info));
        if (fresh)
        {
            item.slot = tx.allocate();
        }
        if (renamed)
        {
            tx.release_name(item.names);
            item.names = {};
        }
        if (fresh || renamed)
        {
            tx.put_name(item);
        }
        if (!node.pages.empty() || node.base_end < old_size)
        {
            std::vector<shora_fs::append> plan;
            for (const auto& [offset, value] : node.pages)
            {
                valid(crc32c(value.bytes) == value.crc);
                const auto start = bytes.size();
                bytes.insert(bytes.end(), value.bytes.begin(), value.bytes.end());
                if (!plan.empty() && plan.back().logical + plan.back().bytes.size() == offset)
                {
                    auto& last = plan.back();
                    last.bytes = std::span(bytes).subspan(start - last.bytes.size());
                }
                else
                {
                    plan.push_back(
                        {destination + start / array->block_size(), std::span(bytes).subspan(start), offset}
                    );
                }
            }
            item.tree_root = fs.logged_tree(tx, item, node.base_end, plan, placed);
        }
        tx.put_inode(item, fs.next_slot(ino), item.tree_root);
    }
    tx.head = fs.next_slot(UINT64_MAX);
    valid(bytes.size() <= ticket_pages * page && array->index_batch_fits(fs.index_, tx.changes));
    fs.log_pack_ = {bytes.empty() ? 0 : destination, bytes.size(), crc32c(bytes)};
    valid(tx.remaining + tx.released.size() <= tx.high);
    const auto live_slots = static_cast<std::uint32_t>(tx.high - tx.remaining - tx.released.size());
    const auto context = fs.context(tx.version, tx.next, tx.head, tx.high, live_slots, tx.root_attributes);
    if (bytes.empty())
    {
        tx.publish();
    }
    else
    {
        const shora_fs::append piece{destination, bytes};
        tx.publish({&piece, 1});
        ++result.appends;
        result.pages += bytes.size() / page;
    }
    array->flush();
    for (const auto& run : placed)
    {
        fs.account(run, true);
    }
    valid(fs.counters_.live == live_bytes && fs.high_ - fs.free_.size() == live_slots);
    verify_edit(tx, context, bytes);
    verify_pack();
    ++result.edits;
}

// The log stores a single-page CARRY in two blocks. Count exactly the
// copies that fit after end, including a short first segment, PAD and
// headers. The segment containing a partial F remains occupied.
std::uint64_t logged_session::state::copy_slots(std::uint64_t end) const
{
    const auto segment = config.segment_bytes;
    const auto first = writer->durable().floor.end / segment;
    const auto used = end / segment - first;
    if (used >= config.segments)
    {
        return 0;
    }
    const auto offset = end % segment;
    const auto rest = segment - (offset ? offset : page);
    const auto per = (segment - page) / (2 * page);
    return std::min((UINT64_MAX - end) / (4 * page), rest / (2 * page) + (config.segments - used - 1) * per);
}

void logged_session::state::fund(std::size_t images) const
{
    // Up to 17 images. Their item headers, metadata, frame header and
    // trailer together fit in one more block. Include pending appends.
    const auto length = (images + 1) * page;
    const auto segment = config.segment_bytes;
    const auto end_position = records.empty() ? writer->durable().committed.end : records.back().point.end;
    const auto left = segment - end_position % segment;
    const auto overhead = left < length ? left + page : left == segment ? page : 0;
    const auto held = copies + (images ? images - 1 : 0);
    require(
        length + overhead <= UINT64_MAX - end_position && held < space.free_frames
            && held <= copy_slots(end_position + overhead + length),
        errc::no_space,
        "no room for logged copies"
    );
}

void logged_session::state::retire(std::uint64_t ino, std::uint64_t offset, const dirty& value, bool replacing)
{
    auto& count = records.at(value.lsn - space.applied - 1).survivors;
    valid(count != 0);
    --count;
    copies -= count != 0;
    if (heat && !replacing)
    {
        valid(heat->erase({ino, offset}, value.lsn));
    }
}

// Before H moves a copy must match the current source byte for byte.
// Afterwards it can be the only record of the page. R then witnesses
// the copy, including its logical version and original age.
void logged_session::state::carry(items frame)
{
    valid(
        !writer && frame.size() == 2 && frame[0].type == wl::item_type::metadata && frame[1].type == wl::item_type::page
    );
    const auto& image = frame[1];
    decoder d{frame[0].bytes};
    valid(d.u32() == 2);
    const auto source = d.u64();
    const auto last = d.u64();
    const auto rewrites = d.u32();
    const auto hot = d.u8();
    d.end();
    valid(hot <= 1 && image.user_lsn <= source && source <= space.visible && nodes.contains(image.inode));
    auto& node = nodes.at(image.inode);
    const auto offset = image.offset;
    valid(
        !node.info.directory && offset < node.info.size
        && (node.info.size - offset >= page || zero(image.bytes.subspan(node.info.size - offset)))
    );
    const dirty_set::key id{image.inode, offset};
    auto it = node.pages.find(offset);
    const bool fresh = it == node.pages.end();
    if (fresh)
    {
        valid(source <= space.applied && base->log_points_ && space.visible < base->log_points_->required.lsn);
        if (offset >= node.base_end || !base->tree_mapping(base->nodes_.at(image.inode), offset))
        {
            node.info.allocated += page;
        }
        node.pages.emplace(
            offset,
            dirty{
                {image.bytes.begin(), image.bytes.end()},
                crc32c(image.bytes),
                image.dirty_since,
                space.visible + 1,
                image.user_lsn
            }
        );
        if (heat)
        {
            last_ms = std::max(last_ms, last);
            heat->restore(
                {id,
                 space.visible + 1,
                 image.user_lsn,
                 millis(std::bit_cast<std::int64_t>(image.dirty_since)),
                 last,
                 rewrites,
                 hot != 0}
            );
        }
    }
    else
    {
        auto& prior = it->second;
        valid(
            prior.lsn == source && prior.since == image.dirty_since && prior.user_lsn == image.user_lsn
            && std::ranges::equal(prior.bytes, image.bytes)
        );
        retire(image.inode, offset, prior, true);
        prior.lsn = space.visible + 1;
        if (heat)
        {
            valid(heat->carry(id, source, prior.lsn));
        }
    }
    touched[image.inode] = space.visible + 1;
    admit(op::carry, frame, 0, {source});
}

dirty_set::pack logged_session::state::select(std::size_t budget, bool force)
{
    const auto& head = writer->durable();
    const auto end = head.committed.end;
    const auto segment = config.segment_bytes;
    const auto bytes = segment * config.segments;
    const auto used = end - head.floor.end + head.floor.end % segment;
    auto percent = [](std::uint64_t n, std::uint64_t total) -> unsigned
    { return total ? static_cast<unsigned>(n * 100 / total) : 0; };
    const auto available = std::min(space.free_frames, copy_slots(end));
    valid(available >= copies);
    const auto spare = std::min<std::uint64_t>(available - copies, step_copies);
    const auto dirty = heat->size();
    dirty_set::request turn{};
    turn.now_ms = millis(now());
    turn.ring_percent = percent(used, bytes);
    turn.reserved_percent = std::max(
        {percent(capacity_pages - space.free_pages, capacity_pages),
         percent(capacity_slots - space.free_slots, capacity_slots),
         percent(copies, available),
         percent(max_frames - space.free_frames + copies, max_frames)}
    );
    const auto stripe = array->stripe_bytes();
    const auto period = stripe / std::gcd(stripe, page);
    turn.tail_pages = destination % base->zone_length_ / base->sectors_ % period;
    turn.max_pages = std::min(budget, ticket_pages);
    turn.drain = force || pressure;
    turn.clock_uncertain = turn.now_ms < last_ms;
    turn.sweep = !dirty;
    // Look ahead for colder neighbours only while their copies are
    // funded. On a full ring a single indivisible frame may exceed the
    // budget. Its other survivors have their own reserved copy slots.
    auto prefix = [&](std::size_t extra)
    {
        auto through = space.applied;
        std::size_t pages = 0;
        for (const auto& entry : std::span(records).first(std::min(step_frames, records.size())))
        {
            const auto count = entry.survivors;
            if (pages && count && pages + count > turn.max_pages + extra)
            {
                break;
            }
            pages += count;
            ++through;
        }
        return through;
    };
    turn.through = prefix(turn.drain ? 0 : spare);
    auto plan = heat->select(turn);
    if (!plan.through)
    {
        return {};
    }
    // Stop before a trailing run of deferred frames. Copying them would
    // burn space without reaching another selected page.
    if (!plan.write.empty() && !plan.carry.empty())
    {
        const auto last = std::ranges::max(plan.write, {}, &dirty_set::page::lsn).lsn;
        const auto tail = std::ranges::upper_bound(plan.carry, last, {}, &dirty_set::page::lsn);
        if (tail != plan.carry.end())
        {
            plan.through = tail->lsn - 1;
            plan.carry.erase(tail, plan.carry.end());
        }
    }
    if (plan.carry.size() > spare)
    {
        // At most one frame can now exceed the budget. Placing at least
        // one of its survivors pays for every other copy before H moves.
        turn.through = prefix(0);
        turn.drain = true;
        plan = heat->select(turn);
    }
    if (plan.write.empty() && !plan.carry.empty() && plan.through == space.visible
        && (plan.carry.size() == records.size() || end / segment == head.floor.end / segment))
    {
        return {};
    }
    valid(plan.write.size() <= budget && plan.carry.size() <= step_copies && plan.carry.size() <= available);
    return plan;
}

// The logical prefix includes the new sizes, names and clipping points.
// Leave a hole or an old mapping for every skipped version. Its durable
// replacement, deletion or truncate is part of the required suffix.
void logged_session::state::filter(const dirty_set& latest, std::uint64_t through)
{
    for (auto ino : std::views::keys(touched))
    {
        if (!nodes.contains(ino))
        {
            continue;
        }
        auto& node = nodes.at(ino);
        std::erase_if(
            node.pages,
            [&](const auto& entry)
            {
                const auto offset = entry.first;
                const auto current = latest.find({ino, offset}, 0);
                if (current && current->lsn <= through)
                {
                    valid(current->lsn == entry.second.lsn);
                    ++packed;
                    return false;
                }
                if (offset >= node.base_end || !base->tree_mapping(base->nodes_.at(ino), offset))
                {
                    valid(node.info.allocated >= page);
                    node.info.allocated -= page;
                }
                return true;
            }
        );
    }
}

logged_session::drain_result logged_session::drain_step(std::size_t max_pages, bool force)
{
    require(max_pages, errc::invalid, "empty write-back budget");
    return state_->drain(max_pages, force);
}

logged_session::drain_result logged_session::drain()
{
    return state_->drain(0, true);
}

logged_session::drain_result logged_session::state::drain(std::size_t budget, bool force)
{
    writable();
    sync();
    drain_result result;
    if (space.applied == space.committed)
    {
        return result;
    }
    auto plan = budget ? select(budget, force) : dirty_set::pack{};
    if (budget && !plan.through)
    {
        return result;
    }
    // Keep the leases throughout. The interpreter runs without an
    // appender. Any failure, including ambiguous publication, fences it.
    auto media = std::move(writer);
    try
    {
        if (array->journal_layout().epoch != array->store_.sequence())
        {
            array->recovery_checkpoint();
        }
        while (array->pending_remaps())
        {
            array->step_remap(1_MiB);
            if (budget)
            {
                writer = std::move(media);
                result.remap = true;
                return result;
            }
        }
        if (budget)
        {
            install_step(*media, plan, result);
        }
        else
        {
            install_all(*media, result);
        }
        pressure = false;
        if (!heat->size())
        {
            last_ms = 0;
        }
    }
    catch (...)
    {
        writer = std::move(media);
        failed = true;
        throw;
    }
    writer = std::move(media);
    limit_frames();
    return result;
}

void logged_session::state::copy_pages(wl::writer& media, const dirty_set::pack& plan)
{
    for (const auto& p : plan.carry)
    {
        const auto& value = get(p.id.ino).pages.at(p.id.offset);
        valid(p.lsn == value.lsn && p.user_lsn == value.user_lsn && crc32c(value.bytes) == value.crc);
        const auto original = require_value(heat->find(p.id, 0), errc::corrupt, "missing dirty page");
        encoder e;
        e.u32(2);
        e.u64(p.lsn);
        e.u64(p.last_ms);
        e.u32(original.rewrites);
        e.u8(p.hot);
        const std::array frame{
            wl::item{wl::item_type::metadata, e.bytes},
            wl::item{wl::item_type::page, value.bytes, p.id.ino, p.id.offset, p.user_lsn, value.since}
        };
        const auto point = media.append(op::carry, frame);
        apply(point.lsn, op::carry, frame);
        records.back().point = point;
    }
    space.committed = media.commit().lsn;
}

// The composed values do not change. Restart the clipping masks at
// the new physical EOFs. The first suffix image in each dirty lifetime
// inherits the original page and slot charge, even if it is a copy.
void logged_session::state::rebase(saved_view& visible, drain_result& result)
{
    remove_entries(visible.changes);
    nodes.at(root).info = std::move(visible.root_info);
    for (auto& [ino, node] : visible.entries)
    {
        ++result.rebased;
        const auto it = base->nodes_.find(ino);
        node.base_end = it == base->nodes_.end() ? 0 : it->second.info.size;
        valid(names.emplace(key{node.info.parent, node.info.name}, ino).second);
    }
    nodes.merge(visible.entries);
    valid(visible.entries.empty());
    std::erase_if(visible.changes, [&](const auto& entry) { return entry.second <= space.applied; });
    touched = std::move(visible.changes);
    for (const auto& entry : records)
    {
        if (entry.shrink && nodes.contains(entry.shrink))
        {
            auto& end = nodes.at(entry.shrink).base_end;
            end = std::min(end, entry.clip);
        }
        const auto pages = entry.fresh(space.applied);
        const auto slots = entry.slots + 25 * pages;
        valid(space.free_frames && pages <= space.free_pages && slots <= space.free_slots);
        --space.free_frames;
        space.free_pages -= pages;
        space.free_slots -= slots;
        copies += entry.survivors ? entry.survivors - 1 : 0;
    }
}

void logged_session::state::install_step(wl::writer& media, const dirty_set::pack& plan, drain_result& result)
{
    const auto count = plan.through - space.applied;
    const auto cut = records.at(count - 1).point;
    copy_pages(media, plan);
    result.carried = plan.carry.size();
    const auto required = media.durable().committed;
    const auto next = space.next_inode;
    saved_view visible;
    auto latest = std::move(heat);
    auto suffix = std::move(records);
    const auto points = reset(&visible);
    result.rewound = visible.rewound;

    // Open checked the entire span. Subsequent commits flush and read
    // back every new byte on both legs. These immutable anchors let us
    // recheck the exact source prefix without scanning through D again.
    auto prefix = media.durable();
    valid(points.applied == prefix.floor && cut.lsn == plan.through);
    prefix.committed = cut;
    for (unsigned leg = 0; leg < config.legs; ++leg)
    {
        wl::visitor replay;
        if (!leg)
        {
            replay = [&](const auto& point, op type, items frame) { apply(point.lsn, type, frame); };
        }
        wl::format_v1::scan(config, *logs[leg], prefix, prefix, {prefix.floor, cut}, replay);
    }
    filter(*latest, cut.lsn);
    valid(packed == plan.write.size());
    publish(cut, required, result);
    const auto recovered = credits();
    valid(recovered.applied == cut && recovered.required == required);
    media.release(cut);

    for (const auto& p : plan.write)
    {
        valid(latest->erase(p.id, p.lsn) && visible.entries.at(p.id.ino).pages.erase(p.id.offset) == 1);
    }
    suffix.erase(suffix.begin(), suffix.begin() + static_cast<std::ptrdiff_t>(count));
    records = std::move(suffix);
    heat = std::move(latest);
    space.next_inode = next;
    space.committed = space.visible = required.lsn;
    rebase(visible, result);
}

// Explicit drain retains its single verification pass and needs no
// copies. Split only before whole frames, using the funded ticket size.
void logged_session::state::install_all(wl::writer& media, drain_result& result)
{
    std::vector<std::uint64_t> batches;
    auto through = space.applied;
    std::size_t pages = 0;
    for (const auto& entry : records)
    {
        pages += entry.fresh(through);
        if (pages > ticket_pages)
        {
            through = entry.point.lsn - 1;
            batches.push_back(through);
            pages = entry.previous.size();
        }
    }
    const auto start = media.durable();
    const auto target = start.committed;
    batches.push_back(target.lsn);
    auto next = batches.begin();
    auto latest = std::move(heat);
    auto points = reset();
    points.required = target;
    const auto checked = wl::inspect(
        config,
        logs,
        points,
        [&](const auto& point, op type, items frame)
        {
            apply(point.lsn, type, frame);
            if (next != batches.end() && point.lsn == *next)
            {
                filter(*latest, point.lsn);
                publish(point, target, result);
                for (auto ino : std::views::keys(touched))
                {
                    if (nodes.contains(ino))
                    {
                        for (const auto& [offset, value] : nodes.at(ino).pages)
                        {
                            valid(latest->erase({ino, offset}, value.lsn));
                        }
                    }
                }
                const auto recovered = reset();
                valid(recovered.applied == point && recovered.required == target);
                media.release(point);
                ++next;
            }
        }
    );
    valid(checked.selected == start && next == batches.end() && media.durable().floor == target && !latest->size());
    heat = std::move(latest);
}

// All replacement nodes and payloads exist before append. The media
// writer charges actual frame, segment and PAD bytes atomically. Only
// non-allocating installation remains once it has assigned the LSN.
void logged_session::state::admit(op type, items frame, std::uint64_t slots, std::vector<std::uint64_t> previous)
{
    const auto count = static_cast<unsigned>(previous.size());
    record entry{{}, std::move(previous), slots, 0, 0, count};
    const auto pages = entry.fresh(space.applied);
    slots += 25 * pages;
    require(
        space.free_frames && slots <= space.free_slots && pages <= space.free_pages && count <= ticket_pages,
        writer ? errc::no_space : errc::corrupt,
        "shoraFS log credits exhausted"
    );
    if (writer)
    {
        fund(frame.size() - 1);
        try
        {
            entry.point = writer->append(type, frame);
        }
        catch (const error& e)
        {
            if (e.code != errc::resource)
            {
                throw;
            }
            sync();
            entry.point = writer->append(type, frame);
        }
    }
    records.push_back(std::move(entry));
    copies += count ? count - 1 : 0;
    --space.free_frames;
    space.free_slots -= slots;
    space.free_pages -= pages;
    ++space.visible;
}

void logged_session::state::submit(transaction tx, const std::vector<byte_buffer>& images)
{
    std::vector<wl::item> frame{{wl::item_type::metadata, {}}};
    if (!images.empty())
    {
        const auto& pages = get(tx.result.ino).pages;
        auto offset = aligned(tx.type == op::write ? tx.offset : tx.result.size);

        for (const auto& image : images)
        {
            const auto it = pages.find(offset);
            tx.previous.push_back(it == pages.end() ? 0 : it->second.lsn);
            const auto since =
                it == pages.end() ? std::bit_cast<std::uint64_t>(tx.result.attrs.ctime_ns) : it->second.since;
            frame.push_back({wl::item_type::page, image, tx.result.ino, offset, space.visible + 1, since});
            offset += page;
        }
    }
    const auto bytes = tx.encode();
    frame.front().bytes = bytes;
    try
    {
        apply(space.visible + 1, tx.type, frame);
    }
    catch (const error& e)
    {
        // A tree lookup for allocation accounting also reads media.
        // Only a clean pre-admission refusal may leave the view usable.
        if (e.code == errc::no_space)
        {
            pressure = true;
        }
        else if (e.code != errc::invalid)
        {
            failed = true;
        }
        throw;
    }
}

void logged_session::state::apply(std::uint64_t lsn, op type, items frame)
{
    valid(lsn == space.visible + 1);
    if (type == op::carry)
    {
        carry(frame);
        return;
    }
    auto tx = transaction::decode(type, frame);
    // Reserve tracking entries before admission, then install without
    // allocating. A refused operation leaves no bookkeeping behind.
    decltype(touched) changes;
    const bool data = type == op::write || type == op::setattr;
    const std::array affected{tx.result.ino, data ? root : tx.result.parent, tx.source, tx.victim};
    for (auto ino : affected)
    {
        if (ino > root && !touched.contains(ino))
        {
            changes.emplace(ino, lsn);
        }
    }
    if (data)
    {
        content(std::move(tx), frame);
    }
    else
    {
        namespace_edit(std::move(tx), frame);
    }
    touched.merge(changes);
    for (auto ino : affected)
    {
        if (ino > root)
        {
            touched.at(ino) = lsn;
        }
    }
}

logged_session::file logged_session::state::add(bool directory, const key& name, std::optional<attributes> initial)
{
    writable();
    require(shora_fs::valid_name(name.second) && !find(name), errc::invalid, "invalid or duplicate name");
    require(space.next_inode < UINT64_MAX, errc::no_space, "inode numbers exhausted");
    file f{space.next_inode, 0, name.second, name.first, directory};
    f.attrs = initial.value_or(f.attrs);
    const auto time = now();
    f.attrs.ctime_ns = f.attrs.atime_ns = f.attrs.mtime_ns = time;
    transaction tx{directory ? op::mkdir : op::create, f};
    tx.time = time;
    submit(tx);
    return f;
}

logged_session::file logged_session::create(
    const std::string& name,
    std::uint64_t parent,
    std::optional<attributes> initial
)
{
    return state_->add(false, {parent, name}, initial);
}

logged_session::file logged_session::mkdir(
    const std::string& name,
    std::uint64_t parent,
    std::optional<attributes> initial
)
{
    return state_->add(true, {parent, name}, initial);
}

void logged_session::state::remove(bool directory, const key& name)
{
    writable();
    const auto& f = get(find(name)).info;
    require(f.directory == directory && (!directory || empty(f.ino)), errc::invalid, "invalid removal");
    transaction tx{directory ? op::rmdir : op::unlink, f};
    tx.time = now();
    submit(tx);
}

void logged_session::unlink(const std::string& name, std::uint64_t parent)
{
    state_->remove(false, {parent, name});
}

void logged_session::rmdir(const std::string& name, std::uint64_t parent)
{
    state_->remove(true, {parent, name});
}

void logged_session::rename(const std::string& from, const std::string& to, std::uint64_t parent, std::uint64_t dest)
{
    auto& s = *state_;
    s.writable();
    state::transaction tx{op::rename, s.get(s.find({parent, from})).info};
    if (parent == dest && from == to)
    {
        return;
    }
    require(shora_fs::valid_name(to), errc::invalid, "invalid rename target");
    tx.source = parent;
    tx.from = from;
    tx.victim = s.find({dest, to});
    tx.result.parent = dest;
    tx.result.name = to;
    tx.result.attrs.ctime_ns = tx.time = s.now();
    s.submit(tx);
}

void logged_session::state::namespace_edit(transaction tx, items frame)
{
    auto& f = tx.result;
    const key target{f.parent, f.name};
    const auto found = find(target);
    const bool creating = tx.type == op::create || tx.type == op::mkdir;
    const bool moving = tx.type == op::rename;
    const key source{tx.source, tx.from};
    const auto ino = f.ino;
    const auto parent = f.parent;
    decltype(nodes) added;
    decltype(names) link;
    std::uint64_t slots = 0;
    if (creating || moving)
    {
        link.emplace(target, ino);
        if (f.name.size() > shora_fs::inline_name)
        {
            slots = (f.name.size() - shora_fs::inline_name + shora_fs::more_name - 1) / shora_fs::more_name;
        }
    }
    if (creating)
    {
        valid(
            !found && ino == space.next_inode && ino < UINT64_MAX && !f.size && f.directory == (tx.type == op::mkdir)
            && f.attrs.ctime_ns == tx.time && f.attrs.atime_ns == tx.time && f.attrs.mtime_ns == tx.time
        );
        added.emplace(ino, inode{f});
        slots += 2;
    }
    else
    {
        const auto& old = get(ino).info;
        valid(old.directory == f.directory && old.size == f.size);
        if (moving)
        {
            auto attrs = old.attrs;
            attrs.ctime_ns = tx.time;
            valid(find(source) == ino && found == tx.victim && found != ino && f.attrs == attrs);
            f.allocated = old.allocated;
            const auto code = writer ? errc::invalid : errc::corrupt;
            if (found)
            {
                require(get(found).info.directory == f.directory && empty(found), code, "incompatible rename victim");
            }
            if (f.directory)
            {
                for (auto p = parent; p != root; p = get(p).info.parent)
                {
                    require(p != ino, code, "directory cycle");
                }
            }
        }
        else
        {
            valid(found == ino && f.attrs == old.attrs && f.directory == (tx.type == op::rmdir) && empty(ino));
        }
    }
    admit(tx.type, frame, slots);
    auto stamp = [&](std::uint64_t dir)
    {
        auto& attrs = nodes.at(dir).info.attrs;
        attrs.mtime_ns = attrs.ctime_ns = tx.time;
    };
    stamp(parent);
    if (found)
    {
        for (const auto& [offset, value] : nodes.at(found).pages)
        {
            retire(found, offset, value, false);
        }
        nodes.erase(found);
        names.erase(target);
    }
    if (moving)
    {
        stamp(tx.source);
        names.erase(source);
        nodes.at(ino).info = std::move(f);
    }
    if (creating)
    {
        ++space.next_inode;
        nodes.merge(added);
    }
    names.merge(link);
}

byte_buffer logged_session::state::read(const inode& node, std::uint64_t offset, std::size_t length) const
{
    require(!node.info.directory, errc::invalid, "not a regular file");
    if (offset >= node.info.size || !length)
    {
        return {};
    }
    const auto size = std::min<std::uint64_t>(node.info.size - offset, length);
    byte_buffer out(size);
    const auto end = offset + size;
    auto it = node.pages.lower_bound(aligned(offset));
    try
    {
        auto dest = std::span(out);
        while (offset < end)
        {
            const auto next = it == node.pages.end() ? end : std::min(it->first, end);
            if (offset < next)
            {
                if (offset < node.base_end)
                {
                    const auto n = std::min(next, node.base_end) - offset;
                    const auto bytes = base->read(node.info.ino, offset, n);
                    require(bytes.size() == n, errc::io, "short shoraFS base read");
                    std::ranges::copy(bytes, dest.begin());
                }
                dest = dest.subspan(next - offset);
                offset = next;
                continue;
            }
            const auto& value = it->second;
            require(crc32c(value.bytes) == value.crc, errc::io, "damaged logged page");
            const auto n = std::min(page - offset % page, end - offset);
            std::ranges::copy(std::span(value.bytes).subspan(offset % page, n), dest.begin());
            dest = dest.subspan(n);
            offset += n;
            ++it;
        }
    }
    catch (const error&)
    {
        failed = true;
        throw;
    }
    return out;
}

byte_buffer logged_session::read(std::uint64_t ino, std::uint64_t offset, std::size_t length) const
{
    return state_->read(state_->get(ino), offset, length);
}

void logged_session::write(std::uint64_t ino, std::uint64_t offset, std::span<const std::uint8_t> bytes)
{
    auto& s = *state_;
    s.writable();
    const auto& node = s.get(ino);
    require(!node.info.directory, errc::invalid, "not a regular file");
    require(bytes.size() <= inline_limit, errc::unsupported, "direct log writes are unavailable");
    const auto end = checked_add(offset, bytes.size());
    require(end <= INT64_MAX, errc::bounds, "file offset overflow");
    if (bytes.empty())
    {
        return;
    }
    state::transaction tx{op::write, node.info, node.info.size, offset, bytes.size()};
    auto& f = tx.result;
    f.size = std::max(f.size, end);
    f.attrs.ctime_ns = f.attrs.mtime_ns = s.now();
    f.attrs.mode &= ~06000U;
    std::vector<byte_buffer> images;
    for (auto at = aligned(offset); at < end; at += page)
    {
        const auto start = std::max(offset, at);
        const auto n = std::min(at + page, end) - start;
        auto& image = images.emplace_back();
        if (n != page)
        {
            image = s.read(node, at, page);
        }
        image.resize(page);
        std::ranges::copy(bytes.subspan(start - offset, n), std::span(image).subspan(start - at).begin());
    }
    s.submit(tx, images);
}

std::uint64_t logged_session::append(std::uint64_t ino, std::span<const std::uint8_t> bytes)
{
    const auto offset = state_->get(ino).info.size;
    write(ino, offset, bytes);
    return offset;
}

void logged_session::truncate(std::uint64_t ino, std::uint64_t size)
{
    attribute_change change{};
    change.size = size;
    set_attributes(ino, change);
}

void logged_session::set_attributes(std::uint64_t ino, const attribute_change& update)
{
    auto& s = *state_;
    s.writable();
    const auto& node = s.get(ino);
    state::transaction tx{op::setattr, node.info, node.info.size};
    auto& f = tx.result;
    require(!update.size || !f.directory, errc::invalid, "cannot resize directory");
    require(update.size.value_or(0) <= INT64_MAX, errc::bounds, "file offset overflow");
    const auto time = s.now();
    std::vector<byte_buffer> images;
    if (update.size && *update.size != f.size)
    {
        f.size = *update.size;
        f.attrs.mtime_ns = time;
        f.attrs.mode &= ~06000U;
        const auto at = aligned(f.size);
        if (f.size < tx.old_size && f.size != at && node.pages.contains(at))
        {
            auto& boundary = images.emplace_back(s.read(node, at, f.size - at));
            boundary.resize(page);
        }
    }
    shora_fs::apply_attributes(f, update);
    f.attrs.ctime_ns = time;
    s.submit(tx, images);
}

// Start with the visible allocation and subtract only the discarded
// suffix. A clipped final page remains allocated, even after regrowth.
std::uint64_t logged_session::state::allocation(const inode& node, std::uint64_t size) const
{
    const auto first = aligned(size + page - 1);
    std::uint64_t removed = 0;
    if (first < node.base_end)
    {
        base->walk_tree(
            base->nodes_.at(node.info.ino),
            [&](const auto& run)
            {
                const auto length = std::min(node.base_end, run.end()) - std::max(first, run.offset);
                removed += aligned(length + page - 1);
            },
            first,
            node.base_end
        );
    }
    for (auto it = node.pages.lower_bound(first); it != node.pages.end(); ++it)
    {
        if (it->first >= node.base_end || !base->tree_mapping(base->nodes_.at(node.info.ino), it->first))
        {
            removed += page;
        }
    }
    valid(removed <= node.info.allocated);
    return node.info.allocated - removed;
}

void logged_session::state::content(transaction tx, items frame)
{
    auto& f = tx.result;
    valid(nodes.contains(f.ino));
    auto& node = nodes.at(f.ino);
    const auto& old = node.info;
    valid(old.parent == f.parent && old.name == f.name && old.directory == f.directory && old.size == tx.old_size);
    const bool shrink = f.size < old.size;
    const bool writing = tx.type == op::write;
    auto at = aligned(writing ? tx.offset : f.size);
    if (writing)
    {
        auto expected = old.attrs;
        expected.mtime_ns = expected.ctime_ns = f.attrs.ctime_ns;
        expected.mode &= ~06000U;
        valid(
            !f.directory && tx.length && tx.length <= inline_limit && tx.offset <= INT64_MAX - tx.length
            && f.size == std::max(old.size, tx.offset + tx.length) && f.attrs == expected
        );
        valid(frame.size() == 2 + (tx.offset + tx.length - 1 - at) / page);
    }
    else
    {
        // A dirty boundary always has a complete after-image, even
        // when the predecessor is now below H.
        const bool boundary = shrink && at != f.size;
        valid(
            frame.size() == 1 ? !boundary || !node.pages.contains(at)
                              : frame.size() == 2 && boundary && tx.previous.front()
        );
    }
    f.allocated = shrink ? allocation(node, f.size) : old.allocated;
    decltype(node.pages) replacement;
    for (const auto& item : frame.subspan(1))
    {
        valid(
            item.type == wl::item_type::page && item.inode == f.ino && item.offset == at
            && item.user_lsn == space.visible + 1 && item.bytes.size() == page
        );
        const auto it = node.pages.find(at);
        if (it == node.pages.end() && (at >= node.base_end || !base->tree_mapping(base->nodes_.at(f.ino), at)))
        {
            f.allocated += page;
        }
        const auto source = tx.previous.at(replacement.size());
        const bool consumed = source && source <= space.applied;
        if (consumed)
        {
            // R proves this exact image was already durable and checked
            // before H hid its predecessor. The old HDD bytes can be a hole.
            valid(it == node.pages.end() && base->log_points_ && space.visible < base->log_points_->required.lsn);
        }
        else if (it == node.pages.end())
        {
            valid(!source && item.dirty_since == std::bit_cast<std::uint64_t>(f.attrs.ctime_ns));
        }
        else
        {
            valid(source == it->second.lsn && item.dirty_since == it->second.since);
        }
        // Check preserved bytes too. Neither a page with another file's
        // prefix nor stale padding at EOF may enter the composed view.
        const auto first = writing ? std::max(at, tx.offset) - at : f.size - at;
        const auto last = writing ? std::min(page, tx.offset + tx.length - at) : page;
        if (!writer && !consumed && (first || last < page))
        {
            auto previous = read(node, at, page);
            previous.resize(page);
            valid(
                std::ranges::equal(item.bytes.first(first), std::span(previous).first(first))
                && std::ranges::equal(item.bytes.subspan(last), std::span(previous).subspan(last))
            );
        }
        valid(f.size - at >= page || zero(item.bytes.subspan(f.size - at)));
        replacement.emplace(
            at,
            dirty{
                {item.bytes.begin(), item.bytes.end()},
                crc32c(item.bytes),
                item.dirty_since,
                space.visible + 1,
                space.visible + 1
            }
        );
        at += page;
    }
    // Two retained slices with proofs and one incoming node. Retain
    // charges after deletion. No future free is needed for admission.
    admit(tx.type, frame, shrink ? 25 : 0, std::move(tx.previous));
    if (shrink)
    {
        records.back().shrink = f.ino;
        records.back().clip = f.size;
        node.base_end = std::min(node.base_end, f.size);
        const auto first = node.pages.lower_bound(f.size);
        for (auto it = first; it != node.pages.end(); ++it)
        {
            retire(f.ino, it->first, it->second, false);
        }
        node.pages.erase(first, node.pages.end());
    }
    for (const auto& [offset, value] : replacement)
    {
        if (auto it = node.pages.find(offset); it != node.pages.end())
        {
            retire(f.ino, offset, it->second, true);
            node.pages.erase(it);
        }
        if (heat)
        {
            last_ms = std::max(last_ms, millis(f.attrs.ctime_ns));
            heat->write(
                {f.ino, offset},
                space.visible,
                millis(f.attrs.ctime_ns),
                millis(std::bit_cast<std::int64_t>(value.since))
            );
        }
    }
    node.pages.merge(replacement);
    node.info = std::move(f);
}
} // namespace tau::shora
