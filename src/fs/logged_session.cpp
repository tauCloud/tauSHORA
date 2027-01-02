#include <tau/shora/device/member_phase.hpp>
#include "../array/read_plan.hpp"
#include "logged_state.hpp"
#include "ownership.hpp"

#include <thread>

namespace tau::shora
{
byte_buffer logged_session::state::transaction::encode(std::uint64_t zone_length) const
{
    encoder e;
    e.bytes.reserve(128 + result.name.size());
    e.u32(!direct.empty() ? 5 : installing ? 4 : 3);
    if (installing || !direct.empty())
    {
        e.u64(installing);
    }
    e.u64(result.ino);
    e.u64(result.parent);
    e.string(result.name);
    e.u8(result.directory);
    e.u64(result.size);
    shora_fs::encode_attributes(e, result);
    if (type == op::write || type == op::setattr)
    {
        e.u64(old_size);
        e.u64(offset);
        e.u64(length);
        if (!direct.empty())
        {
            e.u32(static_cast<std::uint32_t>(direct.size()));
            for (const auto& run : direct)
            {
                e.u64(result.ino);
                e.u64(run.offset);
                e.u64(run.length);
                e.u64(run.lba / zone_length);
                e.u64(run.generation);
                e.u64(run.lba % zone_length);
                e.u64(run.physical());
                e.u32(run.crc);
                for (auto crc : std::span(run.prefixes).subspan(1))
                {
                    e.u32(crc);
                }
            }
        }
        for (auto source : previous)
        {
            e.u64(source);
        }
    }
    else
    {
        e.u64(std::bit_cast<std::uint64_t>(time));
        e.u8(keep);
        e.u8(exchange);
        if (type == op::rename)
        {
            e.u64(source);
            e.string(from);
            e.u64(victim);
        }
    }
    return std::move(e.bytes);
}

logged_session::state::transaction logged_session::state::transaction::decode(
    op type,
    items frame,
    std::uint64_t zone_length
)
{
    valid(!frame.empty() && frame.front().type == wl::item_type::metadata && type <= op::rename);
    decoder d{frame.front().bytes};
    const auto version = d.u32();
    require(version == 3 || version == 4 || version == 5, errc::unsupported, "unknown shoraFS log record");
    transaction tx{type, {}};
    if (version >= 4)
    {
        tx.installing = d.u64();
        valid(
            version == 5 ? type == op::write
                         : tx.installing && frame.size() > 1 && (type == op::write || type == op::setattr)
        );
    }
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
        tx.offset = d.u64();
        tx.length = d.u64();
        if (version == 5)
        {
            const auto count = d.u32();
            valid(count && count <= direct_spans && tx.length <= direct_limit && tx.offset <= INT64_MAX - tx.length);
            auto at = aligned(tx.offset + page - 1);
            const auto stop = aligned(tx.offset + tx.length);
            for (unsigned i = 0; i < count; ++i)
            {
                valid(d.u64() == f.ino && d.u64() == at);
                const auto length = d.u64();
                const auto zone = d.u64();
                const auto generation = d.u64();
                const auto within = d.u64();
                valid(
                    length && length % page == 0 && at < stop && length <= stop - at && within < zone_length
                    && zone <= (UINT64_MAX - within) / zone_length && d.u64() == length
                );
                auto& run =
                    tx.direct.emplace_back(shora_fs::extent{at, length, zone * zone_length + within, generation});
                run.crc = d.u32();
                run.prefixes.reserve(1 + length / page);
                run.prefixes.push_back(0);
                for (std::size_t j = 0; j < length / page; ++j)
                {
                    run.prefixes.push_back(d.u32());
                }
                valid(run.prefixes.back() == run.crc);
                at += length;
            }
            valid(at == stop);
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
        const auto keep = d.u8();
        const auto exchange = d.u8();
        valid(keep <= 1 && exchange <= 1 && !(keep && exchange));
        valid(!keep || type == op::unlink || type == op::rename);
        valid(!exchange || type == op::rename);
        tx.keep = keep;
        tx.exchange = exchange;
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
    std::function<std::int64_t()> now,
    std::size_t minimum_write,
    logged_index_cache cache
)
    : state_(std::make_shared<state>())
{
    require(access == mode::writable || access == mode::read_only, errc::invalid, "invalid log session mode");
    require(access != mode::writable || now, errc::invalid, "missing session clock");
    auto& s = *state_;
    s.now = std::move(now);
    s.logs = logs;
    using purpose = write_log_fence::access;
    const auto request = access == mode::writable ? purpose::writer : purpose::inspect;
    s.array = write_log_fence::open(members, volume, logs, request, lost_leg_bytes, s.config, cache);
    s.array->configure_logged_index("fs/" + volume);
    const auto points = s.reset(true);
    s.base->delta_limit_ = std::min(s.base->delta_limit_, cache.suffix_pairs);
    open_tree_ = s.base->tree_stats();
    require(max_write() >= minimum_write, errc::unsupported, "write log cannot fund the minimum unaligned request");
    dirty_set::policy options;
    options.batch_pages = batch_pages;
    options.prefix_pages = group_pages + step_copies;
    options.batch_ms = batch_ms;
    options.hot_batch_ms = 1000;
    options.critical_percent = 95;
    if (s.config.segment_bytes * s.config.segments >= 256_MiB)
    {
        options.high_percent = 90;
        options.low_percent = 80;
    }
    else if (s.config.segment_bytes * s.config.segments >= 8_MiB)
    {
        options.high_percent = 50;
        options.low_percent = 35;
    }
    // The next common boundary can span multiple physical stripes
    // (for example a 6 KiB RAID5 stripe and 4 KiB file pages).
    const auto stripe = s.array->stripe_bytes();
    options.stripe_pages = stripe / std::gcd(stripe, page);
    options.ticket_pages = std::max<std::size_t>(1, s.ticket_pages);
    const auto limit = std::min<std::uint64_t>(
        {frame_limit(s.config), s.index.slots / new_slots, s.config.segment_bytes * s.config.segments / page}
    );
    s.heat = std::make_unique<dirty_set>(limit, options);
    s.by_slot.resize(limit + 1);
    if (limit >= 32768)
    {
        s.heat->begin_replay();
    }
    s.image_limit = std::min<std::size_t>(64_MiB / page, s.config.segment_bytes * s.config.segments / (8 * page));
    const wl::visitor replay = [&](const auto& point, op type, items frame)
    {
        s.apply(point.lsn, type, frame);
        s.records.back().point = point;
    };
    if (access == mode::writable)
    {
        s.writer = std::make_unique<wl::writer>(s.config, logs, points, false, replay);
        if (s.writer->durable().floor != points.applied)
        {
            s.verify_pack();
        }
        write_log_fence::resume(*s.array);
        // A checkpoint may have reached only part of the roster before
        // the cut. Finish and verify every certificate before catching F
        // up to H, even when there is nothing left to replay.
        s.writer->release(points.applied);
    }
    else if (lost_leg_bytes)
    {
        const auto leg = logs[0] ? 0U : 1U;
        s.inspected = wl::inspect_survivor(s.config, leg, logs[leg], points, replay);
    }
    else
    {
        s.inspected = wl::inspect(s.config, logs, points, replay);
    }
    if (access == mode::writable)
    {
        // Match the largest Format 3 append group, including writes queued behind an install.
        s.array->options_.zone_batch_bytes = 8_MiB;
        // An unaligned page can span two proof intervals.
        s.array->enable_logged_reads(2 * shora_fs::region_size);
    }
    s.heat->finish_replay();
    s.base->replay_ownership_.reset();
    s.space.committed = s.space.visible;
    s.limit_frames();
}

logged_session::~logged_session() = default;

// Copy only the packed pointer leaves at open or after an exclusive
// drain. No installer step copies the base index or the live overlay.
wl::recovery_points logged_session::state::reset(bool visible_index)
{
    if (!base)
    {
        base.reset(
            new shora_fs(*array, config.volume, shora_fs::mode::check, 0, 3, {}, nullptr, shora_fs::log_access::replay)
        );
        require(base->format_version() == 3, errc::unsupported, "write log requires shoraFS Format 3");
    }
    bypass_pages = 0;
    std::ranges::fill(recent, clean_image{});
    std::ranges::fill(buckets, 0U);
    if (!ring.empty())
    {
        ring.resize(1);
    }
    cursor = 0;
    names = {};
    if (visible_index)
    {
        names = *base->names_;
    }
    nodes.clear();
    touched.clear();
    nodes.emplace(root, inode{base->root_info_});
    visible_bytes = base->counters_.live;
    visible_files = base->nodes_.size() + 1;
    if (!base->log_points_)
    {
        auto cursor = base->names_->lower_bound({shora_fs::unlinked, {}});
        while (const auto* f = cursor.get())
        {
            if (f->parent != shora_fs::unlinked)
            {
                break;
            }
            if (visible_index)
            {
                names.erase(*f);
            }
            touched.emplace(f->ino, 0);
            visible_bytes -= f->allocated;
            --visible_files;
            cursor.advance();
        }
    }
    return credits();
}

// Materialize just the old tree roots actually requested during a
// checkpoint. Namespace, EOF and dirty data always come from V.
const shora_fs& logged_session::state::physical(const inode& node) const
{
    if (!reader)
    {
        return *base;
    }
    auto& item = reader->nodes_[node.info.ino];
    item.info.ino = node.info.ino;
    item.info.size = node.base_end;
    item.tree_root = node.tree_root;
    return *reader;
}

wl::recovery_points logged_session::state::credits()
{
    const auto& fs = *base;
    disk_usage = fs.stats();
    const auto zero = wl::format_v5::genesis(config);
    const auto points = fs.log_points_.value_or(wl::recovery_points{zero, zero});
    space = {};
    pending_ms = idle_ms = blocked_at = 0;
    space.applied = space.committed = space.visible = points.applied.lsn;
    space.next_inode = fs.next_;
    space.free_frames = frame_limit(config);
    records.clear();
    copies = carry_pairs = 0;
    packed = referenced = reference_units = 0;
    rewrite_ino = rewrite_end = rewrite_until = 0;
    reserve();
    capacity_slots = space.free_slots;
    capacity_pages = space.free_pages;
    return points;
}

void logged_session::state::edit_size::add(const record& entry)
{
    pairs += entry.metadata;
    if (entry.ino && entry.ino == previous)
    {
        pairs -= 2 + tree;
    }
    else
    {
        tree = 0;
        appending = false;
    }
    previous = entry.ino;
    tree = std::min(entry.mapped_pages, tree + entry.tree_pairs(entry.survivors, appending));
    appending = entry.appending && entry.survivors;
    pairs += tree;
}

// One leaf per 32 slot pairs, then one parent per 64 children.
// Every visited page might need a new image. Old pages remain live
// until certification. The resulting tree must leave one spare path.
bool logged_session::state::arena::fits(
    std::uint64_t before,
    std::uint64_t after,
    std::uint64_t pairs,
    bool contiguous
) const
{
    if (pairs > paged_index::max_deferred_changes / 2)
    {
        return false;
    }
    auto first = contiguous ? before : 0;
    std::uint64_t old = 0;
    std::uint64_t dense = 0;
    std::uint64_t changed = 0;
    for (unsigned i = 0; i < levels; ++i)
    {
        const auto fanout = i ? 64U : 32U;
        before = (before + fanout - 1) / fanout;
        after = (after + fanout - 1) / fanout;
        old += before;
        dense += after;
        first /= fanout;
        changed += std::min(after - first, pairs);
    }
    return changed <= dirty && old + changed <= pages && dense + levels <= pages;
}

// Allocation uses released slots and the free bitmap before growing.
// Even if all pages fragment, a run plus its proof slots uses at most
// one slot per page. The second bound matters on small, mostly empty
// arenas where charging 25 slots per page greatly overstates growth.
std::uint64_t logged_session::state::ceiling(std::uint64_t slots, std::uint64_t pages, bool create) const
{
    const auto files = index.files + (space.next_inode - index.next) + create;
    const auto data = disk_usage.live / page + referenced + (capacity_pages - space.free_pages) + pages;
    return std::max(index.high, std::min(index.slots - space.free_slots + slots, 7 * files + data));
}

void logged_session::state::reserve()
{
    static_assert(std::uint64_t{paged_index::max_pages} * shora_fs::slots_per_page < 433494436);
    const auto& fs = *base;
    const auto stats = array->index_stats(fs.index_);
    index = {
        stats.total_pages,
        stats.height + 1U,
        array->index_dirty_limit(fs.index_),
        fs.high_,
        fs.limit_,
        fs.nodes_.size(),
        fs.next_,
        fs.log_points_ ? 0 : touched.size()
    };
    space.free_slots = fs.free_.size() + fs.limit_ - fs.high_;

    // A contiguous run of at most 64 checksum keys touches at most
    // two paths, even with a carried partial stripe. Native v9 reserves
    // these paths on top of the dense checksum tree.
    const auto stripe = array->stripe_bytes();
    ticket_pages = std::min<std::uint64_t>(
                       stripe_array::indexed_write_limit(stripe),
                       (paged_index::max_changes / array->checksum_slots()) * stripe
                   )
                   / page;
    // Leave three quarters of the ring for racing requests, held
    // segments and copies. The original minimum preserves tiny rings.
    const auto ring = config.segment_bytes * config.segments;
    const auto window = ring / (12 * page);
    ticket_pages = std::max(ticket_pages, std::min(window, array->logged_write_limit() / page));
    reserve_data();
}

void logged_session::state::reserve_data()
{
    const auto& fs = *base;
    const auto stripe = array->stripe_bytes();
    space.free_pages = 0;
    const auto zones = array->report_volume(config.volume);
    const auto empty = std::ranges::count(zones, zone_state::empty, &stripe_zone_report::state);
    // A hard floor survives any replay. Withhold the extra dynamic
    // GC target from new charges only. Deletes can raise it after an
    // older promise was made, even during recovery.
    zone_pages = fs.zone_capacity_bytes_ / page;
    disk_usage.reserve = std::max(disk_usage.reserve, fs.zone_capacity_bytes_);
    soft_reserve = disk_usage.reserve / page - zone_pages;
    span_pages = 0;
    if (!empty)
    {
        return;
    }
    // Finish partial zones first. Completing any eligible one frees
    // an active slot, leaves an open slot available and removes its
    // tail. Then every other zone can follow serially in that slot.
    auto opened = [](zone_state state)
    { return state == zone_state::implicit_open || state == zone_state::explicit_open; };
    unsigned active = 0;
    unsigned open = 0;
    for (const auto& z : array->report_zones())
    {
        active += z.state != zone_state::empty && z.state != zone_state::full;
        open += opened(z.state);
    }
    const auto layout = array->journal_layout();
    std::uint64_t total = 0;
    bool partial = false;
    for (const auto& z : zones)
    {
        if (z.state == zone_state::full)
        {
            continue;
        }
        const auto used = z.wp - z.start;
        const auto pages = (z.capacity - used) / fs.sectors_;
        total += pages;
        // Keep at least the span promised to install_all even if
        // aligning a stripe has just made a shorter tail eligible.
        if ((span_pages && (!used || (partial && pages <= span_pages)))
            || (!opened(z.state) && open >= layout.logical_max_open)
            || (z.state == zone_state::empty && (empty <= 1 || active >= layout.logical_max_active))
            || (array->active_tails_ >= array->tail_limit() && !(used * array->block_size() % stripe)))
        {
            continue;
        }
        destination = z.wp;
        span_pages = pages;
        partial = used != 0;
    }
    if (span_pages)
    {
        space.free_pages = total - zone_pages;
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
        const auto frames = (remaining - std::min(remaining, extra)) / 2;
        space.free_frames = std::min(space.free_frames, frames - std::min(frames, backlog));
    };
    if (writer)
    {
        // Allow a separate commit and release for each new frame.
        // Existing frames still need a release, pending ones both.
        const auto remaining = UINT64_MAX - writer->durable().generation;
        const auto held = backlog + (space.visible - space.committed);
        space.free_frames = std::min(space.free_frames, remaining > held ? (remaining - held) / 2 : 0);
    }
    // Each future install may need to fold its predecessor as well.
    // Leave one more fold for a drained detach.
    limit(base->transaction_, 2);
    limit(array->store_.sequence(), 5);
    pressure_percent(watermarks);
}

void logged_session::state::check_health() const
{
    require(!failed, errc::io, "logged session needs reassembly");
    base->require_live();
}

void logged_session::state::live() const
{
    if (submitting)
    {
        await_submission([&] { return !submitting; });
    }
    check_health();
}

void logged_session::state::writable() const
{
    live();
    require(writer && !array->closed_, errc::read_only, "read-only or closed logged session");
}

const logged_session::file* logged_session::state::visible(std::uint64_t ino) const
{
    // append_direct drops the guard only after creating the old shadow.
    // Until content publishes the replacements, names, sizes and pages
    // still describe the previous edit. Never consult the live array here.
    check_health();
    if (auto it = nodes.find(ino); it != nodes.end())
    {
        return &it->second.info;
    }
    const auto it = base->nodes_.find(ino);
    return it == base->nodes_.end() || touched.contains(ino) ? nullptr : &it->second.info;
}

const logged_session::file& logged_session::state::info(std::uint64_t ino) const
{
    const auto* f = visible(ino);
    require(f, errc::invalid, "missing inode");
    return *f;
}

const logged_session::state::inode& logged_session::state::view(std::uint64_t ino, inode& clean) const
{
    live();
    if (auto it = nodes.find(ino); it != nodes.end())
    {
        return it->second;
    }
    const auto& f = info(ino);
    clean = inode{f, f.size, base->nodes_.at(ino).tree_root};
    return clean;
}

void logged_session::state::shadow(std::uint64_t ino)
{
    const auto it = base->nodes_.find(ino);
    if (it != base->nodes_.end())
    {
        const auto& f = it->second.info;
        if (!heat)
        {
            valid(!names.find({f.parent, f.name}));
        }
        auto spare = heat ? shora_fs::name_index::spare{} : names.prepare(f);
        auto [node, fresh] = nodes.emplace(ino, inode{f, f.size, it->second.tree_root});
        valid(fresh);
        if (heat)
        {
            names.replace(node->second.info);
        }
        else
        {
            names.insert(node->second.info, std::move(spare));
        }
    }
}

void logged_session::state::forget(std::uint64_t ino)
{
    if (auto entry = nodes.extract(ino))
    {
        if (heat)
        {
            names.replace(base->nodes_.at(ino).info);
        }
        else
        {
            names.erase(entry.mapped().info);
        }
    }
}

std::uint64_t logged_session::state::find(const key& name) const
{
    require(info(name.first).directory, errc::invalid, "not a directory");
    const auto* local = names.find(name);
    if (local || heat)
    {
        return local ? local->ino : 0;
    }
    const auto* f = base->names_->find(name);
    return f && !touched.contains(f->ino) ? f->ino : 0;
}

void logged_session::state::children(std::uint64_t parent, const std::function<bool(const file&)>& visit) const
{
    auto cursor = names.lower_bound({parent, {}});
    while (const auto* f = cursor.get())
    {
        if (f->parent != parent)
        {
            break;
        }
        ++directory_visits;
        if (!visit(*f))
        {
            return;
        }
        cursor.advance();
    }
    // Only the private replay interpreter needs to consult H for
    // untouched children when validating a directory removal.
    if (!heat)
    {
        cursor = base->names_->lower_bound({parent, {}});
        while (const auto* f = cursor.get())
        {
            if (f->parent != parent || (!touched.contains(f->ino) && !visit(*f)))
            {
                break;
            }
            cursor.advance();
        }
    }
}

bool logged_session::state::empty(std::uint64_t ino) const
{
    bool result = true;
    children(
        ino,
        [&](const file&)
        {
            result = false;
            return false;
        }
    );
    return result;
}

logged_session::statistics logged_session::stats() const
{
    if (!state_->stopped)
    {
        state_->live();
    }
    auto result = state_->space;
    result.reserved_pages = state_->capacity_pages - result.free_pages;
    result.free_pages -= std::min(state_->soft_reserve, result.free_pages);
    result.reserved_copies = state_->copies;
    const auto& s = *state_;
    result.referenced_pages = s.referenced;
    result.queued_pages = s.queued.pages;
    result.members = s.array->store_.config().members;
    const auto segment = s.config.segment_bytes;
    const auto& head = s.writer ? s.writer->durable() : s.inspected.selected;
    const auto floor = head.floor.end;
    const auto end = head.committed.end;
    result.ring_bytes = segment * s.config.segments;
    result.log_block = s.config.alignment;
    result.occupied_bytes = (s.records.empty() ? end : s.records.back().point.end) - floor + floor % segment;
    result.overlay_inodes = s.nodes.size() - 1;
    result.directory_visits = s.directory_visits;
    result.installed_hits = s.installed_hits;
    result.installed_log_hits = s.installed_log_hits;
    result.installed_misses = s.installed_misses;
    result.installed_rejected = s.installed_rejected;
    result.dirty_bytes = (s.heat->size() - s.discarded_pages) * page;
    result.pinned_bytes = s.heat->pinned_pages() * page;
    result.retained_bytes = (s.heat->hot_pages() - s.discarded_hot) * page;
    return result;
}

// If an ordinary maximum write could be short, do not wait for
// age or a full stripe to start replenishing the missing resource.
bool logged_session::state::low_credits() const
{
    return (space.free_pages < capacity_pages && space.free_pages <= soft_reserve + step_copies)
           || (space.free_slots < capacity_slots && space.free_slots < (step_copies + 1) * rewrite_slots);
}

std::uint64_t logged_session::write_room() const
{
    const auto& s = *state_;
    s.writable();
    const auto end = s.records.empty() ? s.writer->durable().committed.end : s.records.back().point.end;
    auto room = s.copy_slots(end);
    const auto segment = s.config.segment_bytes;
    if (segment * s.config.segments >= 8_MiB)
    {
        // A turn returns frames immediately, but the rest of the
        // oldest segment has to retire before any of its bytes do.
        // Smooth this step even on rings below the frame limit floor.
        const auto offset = s.writer->durable().floor.end % segment;
        const auto held = (segment - std::max(page, offset)) / copy_bytes(s.config);
        room -= std::min(room, held);
    }
    const auto frames = std::min(s.space.free_frames, room);
    return std::min(
        {frames - std::min(frames, s.copies),
         s.space.free_slots / rewrite_slots,
         s.space.free_pages - std::min(s.space.free_pages, s.soft_reserve)}
    );
}

bool logged_session::can_defer() const
{
    const auto& s = *state_;
    // The next installation waits for a whole fold. Once begun, no
    // pause can help a later writer.
    if (!s.heat->size() || s.records.empty() || s.base->fold_ || remap_pending() || read_repair_pending()
        || !s.discarded.empty())
    {
        return false;
    }
    const auto turn = s.turn_request(background_budget(), s.low_credits());
    const auto status = s.heat->service(turn);
    return !turn.sweep && !status.force && status.due_ms > turn.now_ms && s.commit_wait_ms(turn.now_ms);
}

const char* logged_session::turn_reason() const
{
    const auto& s = *state_;
    if (remap_pending() || read_repair_pending() || s.records.empty())
    {
        return "maintenance";
    }
    const auto turn = s.turn_request(background_budget(), s.low_credits());
    const auto status = s.heat->service(turn);
    if (status.force || status.cleaning)
    {
        return "pressure";
    }
    if (!s.commit_wait_ms(turn.now_ms))
    {
        return "commit";
    }
    if (turn.sweep)
    {
        return "sweep";
    }
    return status.due_ms <= turn.now_ms ? "age" : "batch";
}

bool logged_session::idle_fold_due() const
{
    return state_->idle_fold_due();
}

bool logged_session::state::idle_fold_due() const
{
    if (!writer || busy || !records.empty() || !base->delta_slots_)
    {
        return false;
    }
    const auto& fs = *base;
    return fs.fold_ || fs.delta_slots_ >= fs.delta_limit_ * 2 / 3 || !fs.delta_room(paged_index::max_install_changes);
}

unsigned logged_session::pressure_percent() const
{
    state_->live();
    return state_->pressure_percent();
}

log_credits logged_session::credit_stats() const
{
    return state_->watermarks;
}

unsigned logged_session::state::pressure_percent() const
{
    log_credits sample;
    return pressure_percent(sample);
}

unsigned logged_session::state::pressure_percent(log_credits& sample) const
{
    const auto frames = frame_limit(config);
    // Discount the unusable prefix of the floor, but leave a whole
    // segment for rollover. Include funded copies before they are made.
    const auto segment = config.segment_bytes;
    const auto& head = writer ? writer->durable() : inspected.selected;
    const auto end = records.empty() ? head.committed.end : records.back().point.end;
    const auto bytes = end - head.floor.end;
    const auto ring = segment * config.segments;
    // Small rings use the actual occupied segments. Holding a whole
    // extra segment there can force a checkpoint on every short batch.
    const auto used = ring < 8_MiB ? sample.ring_bytes.observe(bytes + head.floor.end % segment, ring)
                                   : sample.ring_bytes.observe(bytes + copies * copy_bytes(config), ring - segment);
    const auto pages = capacity_pages - std::min(space.free_pages, soft_reserve);
    return std::max(
        {std::min(100U, used),
         sample.frames.observe(frames - space.free_frames + copies, frames),
         sample.append_pages.observe(capacity_pages - space.free_pages, pages),
         sample.slots.observe(capacity_slots - space.free_slots, capacity_slots)}
    );
}

std::size_t logged_session::background_budget() const
{
    const auto s = stats();
    // A small ring keeps the old 64-page quantum. Count obsolete
    // frames as well, so a hot stream can quickly free whole segments.
    const auto backlog = std::max(s.dirty_bytes / page, s.visible - s.applied);
    const auto room = std::bit_floor(s.ring_bytes / (12 * page));
    // A mounted turn with images shares the session with requests.
    // Selection also bounds its records.
    const auto limit = state_->request_mutex && s.dirty_bytes ? state_->group_limit : max_install_pages;
    return std::max(batch_pages, std::min({room, backlog, state_->ticket_pages, limit}));
}

std::uint64_t logged_session::service_delay_ms(std::size_t cold_pages) const
{
    const auto& s = *state_;
    s.live();
    if (remap_pending() || read_repair_pending() || !s.discarded.empty())
    {
        return 0;
    }
    if (!s.writer || s.records.empty() || s.busy)
    {
        return UINT64_MAX;
    }
    const auto turn = s.turn_request(background_budget(), s.low_credits());
    return std::min(s.commit_wait_ms(turn.now_ms), s.wait_ms(turn, cold_pages));
}

bool logged_session::needs_service(std::size_t cold_pages) const
{
    return !service_delay_ms(cold_pages);
}

std::optional<logged_session::file> logged_session::stat(std::uint64_t ino) const
{
    const auto* f = state_->visible(ino);
    return f ? std::optional(*f) : std::nullopt;
}

std::optional<logged_session::file> logged_session::lookup(const std::string& name, std::uint64_t parent) const
{
    return stat(state_->find({parent, name}));
}

std::vector<logged_session::file> logged_session::list(std::uint64_t parent) const
{
    require(state_->info(parent).directory, errc::invalid, "not a directory");
    std::vector<file> result;
    state_->children(
        parent,
        [&](const file& f)
        {
            result.push_back(f);
            return true;
        }
    );
    return result;
}

bool logged_session::wait_for_flush()
{
    auto& s = *state_;
    const auto pending = [&] { return s.flushing || (s.request_mutex && s.installing && s.speculative); };
    if (!pending())
    {
        return false;
    }
    s.await_submission([&] { return s.failed || !pending(); });
    s.live();
    return true;
}

void logged_session::state::sync(std::unique_lock<std::mutex>* guard, bool foreground_sync)
{
    live();
    // A worker can commit our cut and open another queue before this
    // waiter reacquires the guard. Do not chase that queue. Waiting for
    // a submission also yields the guard, and a worker can start its own
    // flush there. Look again, since only that worker may end its flush.
    const auto target = space.visible;
    while (flushing || !queued.requests.empty())
    {
        await_submission([&] { return failed || space.committed >= target || (!flushing && queued.requests.empty()); });
        live();
        if (space.committed >= target)
        {
            return;
        }
    }
    if (writer && space.visible != space.committed)
    {
        auto fail = [&]
        {
            if (guard && !guard->owns_lock())
            {
                guard->lock();
            }
            failed = true;
            publishing = flushing = false;
            submitted.notify_all();
        };
        try
        {
            // Even a reference already hidden at V must be replayable
            // from H. No log body may precede its native checkpoint.
            if (pending_pages)
            {
                const bool unlocked = request_mutex && guard;
                if (unlocked)
                {
                    busy = flushing = true;
                    settle_direct();
                }
                member_work(
                    unlocked ? guard : nullptr,
                    [&]
                    {
                        array->flush();
                        write_log_fence::verify_checkpoint(*array);
                    }
                );
                pending_pages = 0;
                if (unlocked)
                {
                    busy = flushing = false;
                    submitted.notify_all();
                }
            }
            // Only an external sync can yield here. Internal commits
            // can own a provisional edit or a frozen installation plan.
            // While a native snapshot is exposed, its owner waits for
            // this publication before retiring the snapshot.
            if (foreground_sync && request_mutex && (!busy || reader))
            {
                publishing = flushing = true;
                committing.splice(committing.begin(), pending);
                before_wait();
                space.committed = writer->commit(request_mutex).lsn;
                images.splice(images.begin(), committing);
                publishing = flushing = false;
                submitted.notify_all();
                live();
            }
            else
            {
                space.committed = writer->commit().lsn;
                commit_images();
            }
        }
        catch (const error& e)
        {
            fail();
            throw error(errc::io, e.what());
        }
        catch (...)
        {
            fail();
            throw;
        }
    }
}

void logged_session::check_health() const
{
    state_->check_health();
}

bool logged_session::short_sync() const
{
    const auto& s = *state_;
    return s.writer && !s.pending_pages && !s.flushing && s.queued.requests.empty()
           && s.writer->reserved_end() - s.writer->durable().committed.end <= 64_KiB;
}

bool logged_session::submitting() const
{
    return state_->submitting;
}

void logged_session::sync(bool foreground_sync)
{
    state_->sync(nullptr, foreground_sync);
}

void logged_session::close()
{
    auto& s = *state_;
    require(!s.busy, errc::resource, "write-back in progress");
    require(
        std::ranges::all_of(s.scans, [](const auto& stream) { return stream.job.expired(); }),
        errc::resource,
        "read window in progress"
    );
    s.sync();
    s.array->close();
}

void logged_session::hold_appends(bool hold)
{
    state_->hold_appends = hold;
}

bool logged_session::remap_pending() const
{
    return state_->folding || state_->array->pending_remaps() != 0;
}

bool logged_session::read_repair_pending() const
{
    return state_->array->read_repair_pending();
}

stripe_read_stats logged_session::read_stats() const
{
    auto stats = state_->array->read_stats();
    stats.fragments = state_->fragments;
    return stats;
}

void logged_session::audit()
{
    auto& s = *state_;
    s.writable();
    require(!s.busy, errc::resource, "write-back in progress");
    s.failed = true;
    write_log_fence::verify(*s.array);
    // A fold replaces the allocation map along with the whole tree.
    paged_index::scrub_cursor cursor;
    valid(s.array->index(s.base->index_).tree->scrub_pages(cursor, SIZE_MAX));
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
    valid(head.complete && head.selected == s.writer->durable());
    s.failed = false;
}

// Check every shard of every newly sealed stripe without using the read
// cache. Include the previous partial stripe and the new replicated tail.
// The context CRC covers the exact append, including all EOF padding.
// Only offline repair preflight may use reconstructed bytes, after a
// full scrub verified every reconstruction. Release always needs all copies.
void logged_session::state::verify_pack(bool require_all) const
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
    if (sealed && require_all)
    {
        for (const auto& device : array->devices_)
        {
            valid(device->report_zone(z.band).wp == sealed * array->unit_);
        }
    }
    auto skip = start % stripe;
    std::uint32_t crc = 0;
    // Read consecutive shards together, bypassing the stripe cache.
    // Still check each physical CRC and decode the complete stripe,
    // including all redundant shards, before releasing any log space.
    const auto unit = array->unit_;
    const auto band = z.band * array->geometry_.zone_blocks * array->block_size();
    std::vector<byte_buffer> runs(array->devices_.size());
    std::vector<byte_buffer> shards(runs.size());
    for (auto i = start / stripe; i < sealed;)
    {
        if (!require_all)
        {
            const auto bytes = array->read_stripe(z, i++, false);
            crc = extend_crc32c(crc, std::span(bytes).subspan(skip));
            skip = 0;
            continue;
        }
        array->store_.install_.check();
        const auto count = std::min<std::uint64_t>(sealed - i, std::max<std::size_t>(1, member_transfer / unit));
        member_phase(
            array->devices_,
            [&](zoned_device& dev, std::size_t m)
            {
                runs[m] = dev.read_range(band + i * unit, count * unit);
                valid(runs[m].size() == count * unit);
            }
        );
        for (std::size_t j = 0; j < count; ++j, ++i)
        {
            const auto sums = array->stripe_checksums(z, i);
            for (std::size_t m = 0; m < runs.size(); ++m)
            {
                const auto shard = std::span(runs[m]).subspan(j * unit, unit);
                valid(crc32c(shard) == sums[m]);
                shards[m].assign(shard.begin(), shard.end());
            }
            const auto bytes = array->read_stripe(z, i, true, UINT32_MAX, sums, shards);
            crc = extend_crc32c(crc, std::span(bytes).subspan(skip));
            skip = 0;
        }
    }
    if (!z.tail().empty())
    {
        if (require_all)
        {
            const auto bytes = array->encode_tail(index, z.generation, z.tail_version, z.tail());
            const auto offset = array->tail_offset(index, z.tail_version, z.tail_slot);
            const auto members = array->store_.current_devices();
            require(
                !members.empty() && std::ranges::all_of(members, [](const auto& dev) { return dev != nullptr; }),
                errc::unavailable,
                "auxiliary member missing"
            );
            member_phase(
                members,
                [&](storage_device&, std::size_t i)
                { valid(array->store_.read_auxiliary(static_cast<std::uint32_t>(i), offset, bytes.size()) == bytes); }
            );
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
    // commit_image verified the prepared shards (if any) and every
    // certificate against the exact encoded root. Recovery still has
    // to verify the selected bank independently.
    const auto& fs = *base;
    valid(array->index_context(fs.index_) == context && array->index_stats(fs.index_).entries == fs.stored_keys());
    // Start from the published root, independent of the pre-publication
    // walk. A leaf shortcut is weak and local to this verification.
    stripe_array::pair_scan scan{fs.transaction_, (fs.stored_keys() + 63) / 64};
    for (const auto& [slot, pos] : tx.modified)
    {
        array->store_.install_.check();
        const auto pair = fs.slot_pair(slot, &scan);
        valid(pair.front() == tx.changes.at(pos).value && pair.back() == tx.changes.at(pos + 1).value);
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
        const bool rewrites = tx.logged_rewrites.contains(ino);
        if (!rewrites)
        {
            const auto& node = nodes.at(ino);
            fs.check_logged_tree(
                item,
                scan,
                tx,
                pack,
                [&](auto offset)
                {
                    const auto it = node.lower_image(offset);
                    return it == node.pages.end() || it->first > offset ? nullptr : it->second.direct.get();
                }
            );
        }
        std::optional<shora_fs::extent> run;
        for (const auto& [offset, value] : nodes.at(ino).pages)
        {
            array->store_.install_.check();
            // A visible piece can cross a physical run boundary. Verify
            // its entire mapping even when only its first page is keyed.
            const auto end = std::min(offset + value.length, a.size);
            for (auto at = offset; at < end; at = run->end())
            {
                if (!run || at >= run->end())
                {
                    run = fs.tree_mapping(item, at, &scan);
                }
                const auto expected_lba =
                    value.direct ? value.direct->lba + (at - value.direct->offset) / array->block_size() : next;
                valid(
                    run && run->offset <= at && at < run->end()
                    && run->lba + (at - run->offset) / array->block_size() == expected_lba
                );
                if (value.direct)
                {
                    valid(!rewrites && run->generation == value.direct->generation);
                }
                else
                {
                    valid(run->end() >= end);
                }
            }
            if (rewrites && run)
            {
                // Check reachability through the unchanged paths, even
                // though the ancestors themselves needed no slot edits.
                valid(
                    run->offset == offset && run->length == value.length && run->proof == shora_fs::none
                    && !run->sliced() && run->crc == value.crc && tx.modified.erase(run->slot)
                );
                fs.validate_extent(*run, array->report_volume_zone(config.volume, run->lba / fs.zone_length_));
            }
            if (!value.direct)
            {
                next += fs.sectors_;
            }
        }
    }
    valid(
        !tx.logged_prefix_crc && tx.modified.empty() && tx.logged_paths.empty()
        && (next - destination) * array->block_size() == pack.size()
    );
}

namespace
{
// Attribute the existing non-overlapping native wall samples inside
// array.flush(). Keep capture, encoding and finalization in index_build.
void split_checkpoint(log_turn& turn, const stripe_concurrency_stats& stats)
{
    auto& build = turn.stages[static_cast<std::size_t>(log_stage::index_build)].ns;
    auto charge = [&](log_stage stage, std::uint64_t ns)
    {
        if (ns)
        {
            const auto elapsed = std::min(ns, build);
            turn.stages[static_cast<std::size_t>(stage)].add(elapsed);
            build -= elapsed;
        }
    };
    const auto& t = stats.last_commit;
    charge(log_stage::flush, stats.last_barrier_ns);
    if (t.members && !t.members->empty() && t.members->front().invalidate_ns)
    {
        charge(log_stage::invalidate, t.invalidate_ns);
    }
    if (t.flush_ns)
    {
        charge(log_stage::index_write, t.prepare_ns + t.write_ns);
        charge(log_stage::flush, t.flush_ns);
        charge(log_stage::index_compare, t.verify_ns);
    }
    else if (t.members && !t.members->empty())
    {
        // Short commits overlap writes, barriers and reads across
        // members. Take the longest lane once, leaving dispatch and
        // join overhead in index_build.
        const auto longest = std::ranges::max_element(
            *t.members,
            {},
            [](const auto& m) { return m.write_ns + m.flush_ns + m.verify_ns; }
        );
        charge(log_stage::index_write, longest->write_ns);
        charge(log_stage::flush, longest->flush_ns);
        charge(log_stage::index_compare, longest->verify_ns);
    }
    charge(log_stage::certificate, t.certificate_ns);
}
} // namespace

void logged_session::state::publish(
    const wl::anchor& applied,
    const wl::anchor& required,
    drain_result& result,
    std::unique_lock<std::mutex>* guard
)
{
    auto& fs = *base;
    fs.writable_ = true;
    shora_fs::edit tx(fs);
    tx.next = space.next_inode;
    tx.put_root(nodes.at(root).info);
    auto live_bytes = fs.counters_.live;
    std::vector<decltype(fs.nodes_)::iterator> removed;
    std::vector<const file*> inserted;
    std::vector<std::pair<shora_fs::inode*, shora_fs::inode>> replacements;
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
        if (!nodes.contains(ino))
        {
            removed.push_back(it);
            fs.release_tree(old, tx);
            tx.release_name(old.names);
            tx.released.push_back(old.slot);
            if (auto higher = fs.nodes_.upper_bound(ino); higher != fs.nodes_.end() && !touched.contains(higher->first))
            {
                shadow(higher->first);
                touched.emplace(higher->first, 0);
            }
        }
    }

    byte_buffer bytes;
    bytes.reserve(packed * page);
    decltype(fs.nodes_) updates;
    std::vector<shora_fs::extent> placed;
    for (auto ino : std::views::keys(touched))
    {
        if (!nodes.contains(ino))
        {
            continue;
        }
        const auto& node = nodes.at(ino);
        const auto it = fs.nodes_.find(ino);
        const bool fresh = it == fs.nodes_.end();
        const bool renamed = !fresh && it->second.info.name != node.info.name;
        const bool new_key = fresh || renamed || it->second.info.parent != node.info.parent;
        auto& item = new_key ? updates[ino] : replacements.emplace_back(&it->second, shora_fs::inode{}).second;
        if (new_key)
        {
            inserted.push_back(&item.info);
            if (!fresh)
            {
                removed.push_back(it);
            }
        }
        const auto old_size = fresh ? 0 : it->second.info.size;
        if (!fresh)
        {
            item.slot = it->second.slot;
            item.names = it->second.names;
            item.tree_root = it->second.tree_root;
            item.version = it->second.version;
        }
        item.info = node.info;
        live_bytes += item.info.allocated;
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
        if (!node.pages.empty() || !node.holes.empty() || node.base_end < old_size)
        {
            std::vector<shora_fs::logged_append> plan;
            for (const auto& [offset, value] : node.pages)
            {
                if (value.direct)
                {
                    const auto& run = *value.direct;
                    for (auto at = offset; at < offset + value.length; at += page)
                    {
                        const auto pos = (at - run.offset) / page;
                        const auto lba = run.lba + pos * fs.sectors_;
                        if (plan.empty() || plan.back().states.empty()
                            || plan.back().logical + plan.back().visible != at
                            || plan.back().lba / fs.zone_length_ != lba / fs.zone_length_
                            || plan.back().lba + plan.back().states.size() * fs.sectors_ != lba
                            || plan.back().visible == 8_MiB)
                        {
                            plan.push_back({{lba, {}, at, 0}});
                        }
                        plan.back().states.push_back({run.prefixes[pos], run.prefixes[pos + 1]});
                        plan.back().visible += page;
                    }
                    continue;
                }
                const auto& image = std::get<byte_buffer>(value.data);
                valid(crc32c(image) == value.crc);
                const auto start = bytes.size();
                bytes.insert(bytes.end(), image.begin(), image.end());
                if (!plan.empty() && plan.back().visible == plan.back().bytes.size() && plan.back().bytes.size() < 8_MiB
                    && plan.back().logical + plan.back().bytes.size() == offset)
                {
                    auto& last = plan.back();
                    last.bytes = std::span(bytes).subspan(start - last.bytes.size());
                    last.visible += value.length;
                }
                else
                {
                    plan.push_back(
                        {{destination + start / array->block_size(),
                          std::span(bytes).subspan(start),
                          offset,
                          value.length}}
                    );
                }
            }
            result.timing.next(log_stage::tree);
            item.tree_root = fs.logged_tree(tx, item, node.base_end, node.holes, plan, placed);
            result.timing.next(log_stage::pack);
        }
    }
    // With no removals, existing links are stable. New inodes have
    // increasing numbers above the old head. Seal those links too,
    // so refusal is still possible before switching the namespace.
    result.timing.next(log_stage::seal);
    const bool stable = removed.empty() && (updates.empty() || (guard && foreground->speculative));
    if (stable)
    {
        for (const auto& [current, item] : replacements)
        {
            tx.put_inode(item, fs.next_slot(current->info.ino), item.tree_root);
        }
        auto link = fs.head_;
        for (const auto& item : std::views::values(updates))
        {
            tx.put_inode(item, link, item.tree_root);
            link = item.slot;
        }
        const bool wide = array->store_.install_.file;
        if (guard && !wide && tx.changes.size() > paged_index::max_deferred_changes)
        {
            ++result.refusals;
            result.refused_keys = std::max<std::uint64_t>(result.refused_keys, tx.changes.size());
            throw short_ticket{};
        }
        if (fs.delta_slots_
            || (guard && (wide || (tx.modified.size() >= 256 && std::ranges::any_of(records, &record::overwrite)))
                && fs.delta_room(paged_index::max_install_changes / 2)))
        {
            tx.pack_deltas();
        }
        if (guard && !array->index_batch_fits(fs.index_, tx.publication()))
        {
            ++result.refusals;
            result.refused_keys = std::max<std::uint64_t>(result.refused_keys, tx.changes.size());
            throw short_ticket{};
        }
    }
    // V already shadows each affected key (including deleted inodes).
    // Switch only the in-memory indexes under the guard. Link-only
    // successors have unchanged names, data and attributes.
    {
        std::unique_lock<std::mutex> lock;
        if (guard)
        {
            lock = std::unique_lock(*guard->mutex());
            // A trial cannot promise addresses until it fits. From
            // here on the pack is final, even on a large turn.
            if (foreground->speculative && foreground->request_mutex)
            {
                // A direct waiter may have cancelled the private edit
                // while we were reacquiring the request guard.
                array->store_.install_.check();
                foreground->reserve_queue(bytes.size() / page);
            }
        }
        fs.log_points_ = wl::recovery_points{applied, required};
        // The name index borrows file addresses. Keep them stable for
        // ordinary data and attribute edits. No index search under the
        // guard for those keys. Only the installer can erase a node.
        for (auto& [current, replacement] : replacements)
        {
            std::swap(*current, replacement);
        }
        for (auto it : removed)
        {
            fs.names_->erase(it->second.info);
            fs.nodes_.erase(it);
        }
        fs.nodes_.merge(updates);
        for (const auto* f : inserted)
        {
            valid(fs.names_->load(*f));
        }
    }
    for (auto ino : std::views::keys(touched))
    {
        if (!stable && nodes.contains(ino))
        {
            const auto& item = fs.nodes_.at(ino);
            tx.put_inode(item, fs.next_slot(ino), item.tree_root);
        }
    }
    if (!stable && fs.delta_slots_)
    {
        tx.pack_deltas();
    }
    tx.head = fs.next_slot(UINT64_MAX);
    valid(bytes.size() <= std::min(span_pages, ticket_pages) * page);
    // A stable worker edit has already checked these exact keys.
    if (!stable || !guard)
    {
        valid(array->index_batch_fits(fs.index_, tx.publication()));
    }
    array->store_.install_.check();
    result.keys += tx.changes.size();
    if (tx.encoded)
    {
        tx.seal_deltas();
    }
    fs.log_pack_ = {bytes.empty() ? 0 : destination, bytes.size(), crc32c(bytes)};
    valid(tx.remaining + tx.released.size() <= tx.high);
    const auto live_slots = static_cast<std::uint32_t>(tx.high - tx.remaining - tx.released.size());
    const auto context = fs.context(tx.version, tx.next, tx.head, tx.high - tx.trimmed, live_slots, tx.root_attributes);
    const auto before = array->store_.sequence();
    result.timing.next(log_stage::append);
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
    result.timing.next(log_stage::index_build);
    array->flush();
    valid(array->store_.sequence() > before);
    result.timing.next(log_stage::paths);
    if (result.timing.since)
    {
        split_checkpoint(result.timing, array->concurrency_stats());
    }
    if (tx.encoded)
    {
        result.deltas = true;
        if (!tx.deltas.empty() || tx.trimmed)
        {
            fs.load_deltas(tx.previous_delta);
        }
    }
    for (const auto& run : placed)
    {
        fs.account(run, true);
    }
    valid(fs.counters_.live == live_bytes && fs.high_ - fs.free_.size() == live_slots);
    const auto prior = array->index_stats(fs.index_);
    verify_edit(tx, context, bytes);
    const auto checked = array->index_stats(fs.index_);
    result.verification_probes += (checked.hits - prior.hits) + (checked.reads - prior.reads);
    result.timing.next(log_stage::pack_check);
    verify_pack();
    result.timing.next(log_stage::refresh);
    ++result.edits;
}

// Count the copies that fit after end, including a short first segment, PAD and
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
    const auto length = copy_bytes(config);
    const auto per = (segment - page) / length;
    // The largest PAD before a copy is one page. Include the next header too.
    return std::min((UINT64_MAX - end) / (length + 2 * page), rest / length + (config.segments - used - 1) * per);
}

void logged_session::state::fund(items frame) const
{
    const auto end = records.empty() ? writer->durable().committed.end : records.back().point.end;
    const auto next = wl::format_v5::frame_end(config, end, frame);
    const auto images = frame.size() - 1;
    const auto held = copies + (images ? images - 1 : 0);
    require(held < space.free_frames && held <= copy_slots(next), errc::no_space, "no room for logged copies");
}

void logged_session::state::retire(std::uint64_t ino, std::uint64_t offset, const dirty& value, bool replacing)
{
    if (value.direct)
    {
        return; // Pins and metadata credits follow the frame through H.
    }
    auto& entry = record_at(value.lsn);
    if (replacing && value.lsn > installing)
    {
        ++entry.transferred;
        valid(entry.image_slots >= value.slots);
        entry.image_slots -= value.slots;
    }
    auto& count = entry.survivors;
    valid(count != 0);
    --count;
    valid(!count || copies);
    if (count)
    {
        --copies;
        --nodes.at(ino).copies;
    }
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
    valid(d.u32() == 3);
    const auto source = d.u64();
    const auto last = d.u64();
    const auto rewrites = d.u32();
    const auto hot = d.u8();
    const auto length = d.u64();
    d.end();
    if (image.inode > root && !touched.contains(image.inode))
    {
        shadow(image.inode);
    }
    valid(hot <= 1 && image.user_lsn <= source && source <= space.visible && nodes.contains(image.inode));
    auto& node = nodes.at(image.inode);
    const auto offset = image.offset;
    valid(
        !node.info.directory && offset < node.info.size && length && length <= page && length <= node.info.size - offset
        && zero(image.bytes.subspan(length))
    );
    const dirty_set::key id{image.inode, offset};
    auto it = node.pages.find(offset);
    const bool fresh = it == node.pages.end();
    if (fresh)
    {
        valid(
            !node.has_image(offset) && source <= space.applied && base->log_points_
            && space.visible < base->log_points_->required.lsn
        );
        const bool existing = mapped(node, offset);
        if (!existing)
        {
            node.info.allocated += page;
            visible_bytes += page;
        }
        node.pages.emplace(
            offset,
            dirty{
                heat ? decltype(dirty::data){location{image.position}}
                     : decltype(dirty::data){byte_buffer(image.bytes.begin(), image.bytes.end())},
                image.checksum,
                image.dirty_since,
                space.visible + 1,
                image.user_lsn,
                length,
                existing ? rewrite_slots : new_slots
            }
        );
        if (heat)
        {
            last_ms = std::max(last_ms, last);
            auto slot = heat->restore(
                {id,
                 space.visible + 1,
                 image.user_lsn,
                 millis(std::bit_cast<std::int64_t>(image.dirty_since)),
                 last,
                 rewrites,
                 hot != 0}
            );
            by_slot[slot] = node.pages.find(offset);
        }
    }
    else
    {
        auto& prior = it->second;
        valid(
            !prior.direct && prior.length == length && prior.lsn == source && prior.since == image.dirty_since
            && prior.user_lsn == image.user_lsn && std::ranges::equal(load(prior), image.bytes)
        );
        retire(image.inode, offset, prior, true);
        prior.lsn = space.visible + 1;
        if (heat)
        {
            auto& ref = std::get<location>(prior.data);
            ref.current()->position = image.position;
            ref.position = image.position;
            valid(heat->carry(id, source, prior.lsn));
        }
    }
    touched[image.inode] = space.visible + 1;
    image_charge charge;
    charge.add(node.pages.at(offset).slots, !fresh);
    admit(op::carry, frame, 0, 2, &node.info, {source}, charge);
}

dirty_set::request logged_session::state::turn_request(std::size_t budget, bool force) const
{
    const auto available = std::min(space.free_frames, copy_slots(records.back().point.end));
    valid(available >= copies);
    dirty_set::request turn{};
    turn.now_ms = millis(now());
    turn.ring_percent = pressure_percent();
    turn.reserved_percent = available ? static_cast<unsigned>(copies * 100 / available) : 0;
    const auto stripe = array->stripe_bytes();
    const auto period = stripe / std::gcd(stripe, page);
    turn.tail_pages = destination % base->zone_length_ / base->sectors_ % period;
    turn.max_pages = std::min({budget, ticket_pages, span_pages, request_mutex ? group_pages : max_install_pages});
    // Replay builds the sorted file maps off-lock.
    turn.sort_writes = false;
    turn.wide = request_mutex && index.pages >= paged_index::max_install_nodes;
    turn.drain = force || pressure;
    turn.clock_uncertain = turn.now_ms < last_ms;
    // A run of creates with cold inline data can gather a full pack
    // on the worker. Empty files still need the namespace trigger.
    const bool gather = request_mutex && records.front().creation && heat->size() >= batch_pages && !referenced
                        && !bypass_pages && !index.orphans && index.pages >= paged_index::max_install_nodes;
    // A namespace burst can leave no images at all after unlink.
    // Give a following reference stream its normal idle interval.
    // Pressure, page deadlines and the separate commit clock still win.
    const bool streaming = request_mutex && referenced && !turn.clock_uncertain && turn.now_ms < idle_ms;
    // At most 128 MiB of references retire per turn, while the
    // foreground can queue another 16 MiB. Start sweeping before
    // that queue can consume the last zone needed to reach GC.
    const bool replenish =
        rewrite_ino && referenced >= 128_MiB / page && space.free_pages <= soft_reserve + zone_pages + referenced / 8;
    turn.sweep = replenish || (!heat->size() && (turn.drain || turn.clock_uncertain || turn.now_ms >= idle_ms))
                 || reference_units + reference_headroom >= reference_limit()
                 || (!streaming && !gather && !records.front().ino && records.size() >= step_frames);
    return turn;
}

// A hot or pinned image may outlive the pending log group. Later
// admissions cannot push its commit back. Treat clock rollback as due.
std::uint64_t logged_session::state::commit_wait_ms(std::uint64_t stamp) const
{
    if (space.visible == space.committed)
    {
        return UINT64_MAX;
    }
    // Starting at the cold deadline leaves no time for the body
    // and both heads. Allow a second for a running turn and log I/O.
    constexpr auto commit_ms = batch_ms - 1000;
    return commit_ms - std::min(commit_ms, stamp - pending_ms);
}

std::uint64_t logged_session::state::wait_ms(const dirty_set::request& turn, std::size_t cold_pages) const
{
    const auto status = heat->service(turn, cold_pages);
    // Let the foreground replace images in the next range. This only
    // postpones installation. The commit deadline is checked separately.
    if (!status.force && !status.cleaning && !turn.sweep && covering(turn.now_ms))
    {
        return rewrite_until - turn.now_ms;
    }
    if (turn.drain || status.force || status.due_ms <= turn.now_ms)
    {
        return 0;
    }
    if (!heat->size())
    {
        return status.ready ? 0 : idle_ms - turn.now_ms;
    }
    auto delay = status.due_ms == UINT64_MAX ? UINT64_MAX : status.due_ms - turn.now_ms;
    if (referenced && !records.front().ino && records.size() >= step_frames && turn.now_ms < idle_ms)
    {
        delay = std::min(delay, idle_ms - turn.now_ms);
    }
    if (!status.ready)
    {
        return delay;
    }
    if (blocked_at && status.cleaning == blocked_cleaning && turn.sweep == blocked_sweep)
    {
        // An unchanged, unfunded prefix cannot improve before a page
        // expires. Coalesce new arrivals, but never defer a pressure edge.
        if (blocked_at == space.visible)
        {
            return blocked_until ? std::min(delay, blocked_until - std::min(blocked_until, turn.now_ms)) : delay;
        }
        if (turn.now_ms < retry_ms)
        {
            return std::min(delay, retry_ms - turn.now_ms);
        }
    }
    return 0;
}

namespace
{
// One link per new file in the in-memory namespace switch. The
// private edit still has to fit in full before any name is visible.
constexpr std::size_t group_creates = 8192;
} // namespace

dirty_set::pack logged_session::state::select(std::size_t budget, bool force, bool trial)
{
    auto turn = turn_request(budget, force);
    if (wait_ms(turn))
    {
        return {};
    }
    const auto& head = writer->durable();
    const auto end = records.back().point.end;
    const auto segment = config.segment_bytes;
    const auto bytes = segment * config.segments;
    const auto available = std::min(space.free_frames, copy_slots(end));
    const auto spare = std::min<std::uint64_t>(available - copies, step_copies);
    blocked_until = 0;
    ++space.selection_scans;
    const auto defer = [&]
    {
        blocked_at = space.visible;
        blocked_cleaning = heat->service(turn).cleaning;
        blocked_sweep = turn.sweep;
        retry_ms = turn.now_ms + 10;
        return dirty_set::pack{};
    };
    // Look ahead for colder neighbours only while their copies are
    // funded. On a full ring a single indivisible frame may exceed the
    // budget. Its other survivors have their own reserved copy slots.
    auto through = space.applied;
    std::size_t pages = 0;
    // A wider ticket can take more single-page frames. Bound replay
    // even when replacements have killed most of the prefix.
    auto frames = std::max(turn.max_pages, step_frames);
    if (request_mutex && heat->size())
    {
        // An inline append burst shares the pack with waiting writers.
        const bool small = bypass_pages || heat->size() < inline_pages;
        if (!trial || budget <= inline_pages)
        {
            frames = std::min(frames, small ? small_turn_frames : inline_frames);
        }
    }
    // A long namespace or reference suffix can have no images left.
    // A group that rejects its first frame would select nothing.
    const bool wide = request_mutex && trial && budget > inline_pages && heat->size() && records.front().groupable();
    // The last few hundred create/write pairs need no larger ticket.
    // Keep the ordinary frame cap and require the conservative fit.
    const bool fresh = request_mutex && trial && records.size() > 1 && records.front().creation && records[1].appending
                       && records[1].ino == base->next_ && !referenced && !bypass_pages && !index.orphans;
    if (wide)
    {
        frames *= 2; // Allow an attribute frame after every page.
    }
    else if (fresh)
    {
        frames = std::min(2 * frames, small_turn_frames);
    }
    const bool grouping = wide || fresh;
    std::size_t images = 0;
    edit_size width;
    // Allow a wider prefix of small edits to release space sooner.
    bool names_only = true;
    bool references_only = true;
    std::uint64_t rewrites = 0;
    bool contiguous = index.high == index.slots - capacity_slots && !index.orphans;
    // New regular files only extend the inode chain. Exclude edits
    // which can remove existing links or clip an extent tree.
    bool can_try = trial && !index.orphans;
    speculative = false;
    // Remember both fallback cuts during the same walk. The
    // pessimistic cut stops before the first speculative edit.
    auto safe = through;
    auto narrow = through;
    bool within = true;
    const auto extra = turn.drain || turn.wide ? 0 : spare;
    std::array<std::uint64_t, step_frames> files{};
    std::size_t used = 0;
    std::size_t creates = 0;
    const auto limit = std::max(frames, segment_frames);
    for (const auto& entry : records | std::views::take(limit))
    {
        // Also bound the namespace switch under the guard.
        ++space.selection_records;
        // Only creates can introduce an inode above the old head in
        // a groupable prefix. Its data consumes the same namespace
        // entry. Keep the separate bound on changes to existing files.
        if (entry.ino && entry.ino != width.previous && (!grouping || entry.ino < base->next_))
        {
            auto* const last = files.data() + used;
            auto* const pos = std::lower_bound(files.data(), last, entry.ino);
            if (pos == last || *pos != entry.ino)
            {
                if (used == files.size())
                {
                    break;
                }
                std::move_backward(pos, last, last + 1);
                *pos = entry.ino;
                ++used;
            }
        }
        names_only &= !entry.ino;
        references_only &= entry.direct_pages && entry.previous.empty();
        // One direct frame can replay 256 pages and remove as many
        // fragmented mappings. Bound that work even for hidden versions
        // and for the turn crossing from inline data to references.
        if (request_mutex && !entry.appending)
        {
            rewrites += entry.direct_pages;
            if (rewrites > 128_MiB / page)
            {
                break;
            }
        }
        if (grouping
            && (!entry.groupable() || (entry.creation && ++creates > group_creates)
                || images + entry.previous.size() > budget))
        {
            break;
        }
        // An attribute edit at unchanged size, such as the access time
        // of a read between writes, only changes its inode's own pair.
        can_try &=
            (wide && entry.creation)
            || (entry.ino && (entry.attributes || (entry.previous.empty() ? entry.direct_pages != 0 : !entry.slots)));
        images += entry.previous.size();
        if (through - space.applied >= (names_only || references_only ? segment_frames : frames)
            || images > std::max(step_frames * (step_copies + 1), turn.max_pages + step_copies))
        {
            break;
        }
        const auto count = entry.survivors;
        if (pages && count && pages + count > turn.max_pages + extra)
        {
            break;
        }
        width.add(entry);
        // Without free slots, an uninterrupted prefix of creates
        // under root only appends consecutive pairs. All other
        // namespace operations change at least one existing pair.
        contiguous &= names_only && entry.metadata == entry.slots;
        const auto high = contiguous ? index.high + width.pairs : entry.after;
        const bool fits = index.fits(index.high, high, width.pairs, contiguous);
        // A trial cannot carry copies either, so end it at the ticket.
        if (speculative && (!can_try || pages + count > turn.max_pages))
        {
            break;
        }
        if (!can_try && !fits)
        {
            if (through == space.applied)
            {
                // Even an isolated frame can exceed the dirty
                // limit. Its other images have funded copies.
                valid(count > 1);
                turn.max_pages = 1;
                safe = narrow = ++through;
            }
            break;
        }
        speculative |= !fits;
        within &= !pages || !count || pages + count <= turn.max_pages;
        pages += count;
        ++through;
        if (!speculative)
        {
            safe = through;
            if (within)
            {
                narrow = through;
            }
        }
    }

    turn.through = through;
    auto select_prefix = [&]
    {
        auto plan = heat->select(turn);
        // Stop before a trailing run of deferred frames. Copying them
        // would burn space without reaching another selected page.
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
        return plan;
    };
    auto plan = select_prefix();
    if (wide && speculative && !plan.carry.empty() && !turn.drain && !turn.sweep && !plan.cleaning
        && heat->service(turn).due_ms > turn.now_ms && !heat->pinned_pages())
    {
        // Wait for active blockers to move to the tail or cool together.
        // Retry on a new arrival or after the promotion interval even
        // when the rest of the log has no earlier deadline.
        const auto last = std::ranges::max_element(plan.carry, {}, &dirty_set::page::last_ms);
        blocked_until = last->last_ms + dirty_set::policy{}.promote_ms;
        return defer();
    }
    if (speculative && !plan.carry.empty()
        && (wide || ((referenced || plan.cleaning) && plan.carry.size() <= plan.write.size() / 4)))
    {
        // A few hot pages must not shrink the whole trial to its
        // conservative cut. Place them along with their neighbours,
        // but leave the hot run behind the last selected page alone.
        turn.through = plan.through;
        const auto drain = std::exchange(turn.drain, true);
        plan = select_prefix();
        turn.drain = drain;
    }
    if (speculative && !plan.carry.empty())
    {
        speculative = false;
        if (safe == space.applied)
        {
            // Even the first whole frame needs its funded fallback.
            turn.max_pages = 1;
            safe = narrow = space.applied + 1;
        }
        turn.through = safe;
        plan = select_prefix();
    }
    if (!plan.through)
    {
        return defer();
    }
    const auto high = ceiling(0, 0, false);
    auto unfunded = [&](const dirty_set::page& p)
    {
        const auto mapped = info(p.id.ino).allocated / page;
        return !index.fits(high, high, 2 + std::min(mapped, image_pairs));
    };
    if (bytes >= 8_MiB && !turn.drain && !plan.cleaning && plan.carry.size() > spare
        && std::ranges::any_of(plan.carry, &dirty_set::page::hot))
    {
        // Lookahead can meet a whole cluster of recent rewrites. Move
        // only a funded prefix past it instead of forcing all hot data
        // to disk just because a cold batch is waiting behind it.
        turn.through = plan.carry[spare].lsn - 1;
        if (turn.through > space.applied)
        {
            plan = heat->select(turn);
        }
        if (plan.carry.size() > spare && heat->service(turn).due_ms > turn.now_ms)
        {
            return defer();
        }
    }
    if (plan.carry.size() > spare || std::ranges::any_of(plan.carry, unfunded))
    {
        // At most one frame can now exceed the budget. Placing at least
        // one of its survivors pays for every other copy before H moves.
        turn.through = narrow;
        turn.drain = true;
        plan = heat->select(turn);
    }
    if (!referenced && plan.write.empty() && !plan.carry.empty() && plan.through == space.visible
        && (plan.carry.size() == records.size() || end / segment == head.floor.end / segment))
    {
        return defer();
    }
    valid(plan.write.size() <= budget && plan.carry.size() <= step_copies && plan.carry.size() <= available);
    return plan;
}

// The logical prefix includes the new sizes, names and clipping points.
// Leave a hole or an old mapping for every skipped version. Its durable
// replacement, deletion or truncate is part of the required suffix.
void logged_session::state::filter(const std::function<bool(dirty_set::key, std::uint64_t)>& selected)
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
                if (entry.second.direct)
                {
                    return false;
                }
                if (selected({ino, offset}, entry.second.lsn))
                {
                    ++packed;
                    return false;
                }
                if (!mapped(node, offset))
                {
                    valid(node.info.allocated >= page);
                    node.info.allocated -= page;
                    visible_bytes -= page;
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

logged_session::drain_result logged_session::background_step(
    std::unique_lock<std::mutex>& guard,
    std::size_t max_pages,
    bool force,
    const std::function<void()>& between_slices,
    std::stop_token shutdown,
    std::uint64_t start_ns
)
{
    require(guard.owns_lock() && max_pages, errc::invalid, "invalid background step");
    state_->shutdown = std::move(shutdown);
    return state_->drain(max_pages, force, &guard, between_slices, start_ns);
}

logged_session::drain_result logged_session::drain()
{
    return state_->drain(0, true);
}

void logged_session::state::pause(std::unique_lock<std::mutex>& guard, const std::function<void()>& between)
{
    before_wait();
    guard.unlock();
    if (between)
    {
        between();
    }
    else
    {
        std::this_thread::yield();
    }
    guard.lock();
    live();
}

// Before selection every surviving image must be selectable. A
// deletion racing a frozen plan can instead finish at retirement,
// before the old page credits become available to new requests.
void logged_session::state::reap(
    std::uint64_t through,
    std::unique_lock<std::mutex>* guard,
    const std::function<void()>& between
)
{
    std::size_t slice = 0;
    while (!discarded.empty())
    {
        if (guard && slice == step_frames)
        {
            pause(*guard, between);
            slice = 0;
        }
        ++slice;
        auto& [ino, node] = *discarded.begin();
        if (!node.pages.empty())
        {
            auto it = node.pages.begin();
            ++space.removal_visits;
            const auto& image = it->second;
            if (!image.direct)
            {
                const auto hot = heat->hot_pages();
                valid(heat->erase({ino, it->first}, image.lsn));
                discarded_hot -= hot - heat->hot_pages();
                --discarded_pages;
                if (image.lsn > through)
                {
                    // A frame belongs to just one inode. All its
                    // copies were already returned at unlink.
                    record_at(image.lsn).survivors = 0;
                }
            }
            node.pages.erase(it);
        }
        else if (!node.holes.empty())
        {
            node.holes.erase(node.holes.begin());
        }
        else
        {
            discarded.erase(discarded.begin());
        }
    }
}

namespace
{
// Reserve the largest ordinary publication plus its directory pairs.
constexpr auto ordinary_pairs = paged_index::max_deferred_changes / 32 * 17;
} // namespace

// Count even superseded images. Bound new namespace links separately
// from the distinct file limit on the data part of the trial.
std::size_t logged_session::state::group_budget(std::size_t budget) const
{
    const auto ordinary = std::min(budget, inline_pages);
    // Near a full log or arena, a long first group can block every
    // writer before retirement catches up. Add at most one page per
    // distinct overwrite still funded while this prefix is frozen.
    const auto room = std::min(
        {space.free_slots / rewrite_slots,
         space.free_frames - copies,
         space.free_pages - std::min(space.free_pages, soft_reserve)}
    );
    const auto limit = std::min({budget, group_limit, ticket_pages, span_pages, inline_pages + room});
    // A covering stream can leave thousands of superseded images
    // before the first reference. Bound that prefix by images even
    // if very few survive. Never group the direct records themselves.
    const bool rewrite = referenced && rewrite_ino && records.front().overwrite && records.front().ino == rewrite_ino;
    if (limit <= inline_pages || (!rewrite && (referenced || heat->size() <= inline_pages)) || bypass_pages
        || index.orphans || index.pages < paged_index::max_install_nodes)
    {
        return ordinary;
    }
    std::size_t count = 0;
    std::size_t creates = 0;
    for (const auto& entry : records | std::views::take(2 * limit))
    {
        if ((rewrite && (!entry.overwrite || entry.ino != rewrite_ino)) || !entry.groupable()
            || (entry.creation && ++creates > group_creates) || count + entry.previous.size() > limit)
        {
            break;
        }
        count += entry.previous.size();
    }
    return count > inline_pages ? count : ordinary;
}

logged_session::drain_result logged_session::state::drain(
    std::size_t budget,
    bool force,
    std::unique_lock<std::mutex>* guard,
    const std::function<void()>& between_slices,
    std::uint64_t start_ns
)
{
    if (request_mutex)
    {
        await_submission([&] { return failed || !flushing; });
    }
    writable();
    // Any wait for a submission yields the request mutex, and a worker
    // can start a turn there. Only that worker may finish it. Repeat a
    // foreground request instead of installing beside the worker.
    const auto yield = [&]
    {
        if (busy || !queued.requests.empty())
        {
            throw retry("write-back in progress");
        }
    };
    if (guard)
    {
        require(!busy, errc::resource, "write-back in progress");
    }
    else
    {
        // Explicit drain_step promises a commit even if it cannot place
        // a batch. A worker can plan against V before issuing a barrier.
        yield();
        sync();
        yield();
    }
    drain_result result;
    result.timing.since = start_ns;
    try
    {
        if (!guard)
        {
            idle_ms = blocked_at = 0;
        }
        const bool backlog = space.applied != space.visible;
        const bool remap = budget && (folding || array->pending_remaps());
        bool trial = false;
        auto prepare = [&]
        {
            if (!discarded.empty())
            {
                busy = true;
                reap(space.applied, guard, between_slices);
                busy = false;
            }
            if (remap || !backlog || !budget)
            {
                return dirty_set::pack{};
            }
            if (guard && request_mutex && heat->size())
            {
                budget = group_budget(budget);
            }
            else if (guard && referenced && heat->size())
            {
                budget = std::min<std::size_t>(budget, 512);
            }
            // Only a prefix with stable links and no copies can try the exact edit.
            trial = guard && budget >= batch_pages;
            const bool flush = force || (guard && low_credits());
            auto plan = select(budget, flush, trial);
            if (guard && request_mutex && budget > inline_pages && !plan.carry.empty())
            {
                budget = inline_pages;
                return select(budget, flush, trial);
            }
            return plan;
        };
        auto plan = prepare();
        if (guard && (remap || plan.through || !commit_wait_ms(millis(now()))))
        {
            result.timing.next(log_stage::commit_before);
            const auto cut = space.visible;
            sync(guard);
            // The native flush releases the guard. New inline writes or
            // unlinks can invalidate both the budget and the chosen cut.
            if (space.visible != cut)
            {
                result.timing.next(log_stage::select);
                plan = prepare();
            }
        }
        const bool idle_fold =
            guard && !remap && !backlog && !force && !array->read_repair_pending() && idle_fold_due();
        if (remap || (!idle_fold && (!backlog || (budget && !plan.through))))
        {
            if (remap || (guard && !force && array->read_repair_pending()))
            {
                // Only between complete installs, including verification,
                // rebase and release. H, R and the log heads stay put.
                result.timing.next(log_stage::maintenance);
                busy = true;
                member_work(
                    guard,
                    [&]
                    {
                        const auto before = array->store_.sequence();
                        if (remap)
                        {
                            if (array->journal_layout().epoch != before)
                            {
                                array->recovery_checkpoint();
                            }
                            if (array->pending_remaps())
                            {
                                array->step_remap(1_MiB);
                            }
                            result.remap = true;
                        }
                        else
                        {
                            array->step_read_repair();
                        }
                        if (array->store_.sequence() != before)
                        {
                            write_log_fence::verify_checkpoint(*array);
                        }
                    }
                );
                folding = false;
                busy = false;
                limit_frames();
            }
            return result;
        }
        pressure = false;
        blocked_at = 0;
        if (budget)
        {
            busy = true;
            const auto reserve = guard && request_mutex && budget > inline_pages && plan.write.size() > inline_pages
                                     ? paged_index::max_install_changes / 2
                                     : ordinary_pairs;
            if (idle_fold || (guard && base->delta_slots_ && (base->fold_ || !base->delta_room(reserve))))
            {
                speculative = false;
                if (request_mutex)
                {
                    reserve_queue(0);
                }
                result.timing.next(log_stage::fold);
                member_work(guard, [&] { base->fold_deltas(true); });
                queued.room = 0;
                if (!queued.requests.empty())
                {
                    submit_queued(*guard);
                }
                busy = false;
                result.fold = true;
                limit_frames();
                return result;
            }
            for (;;)
            {
                try
                {
                    grouped = guard && request_mutex && budget > inline_pages && plan.write.size() > inline_pages;
                    if (grouped)
                    {
                        speculative = true;
                        group_stop = std::stop_source{};
                    }
                    result.timing.next(log_stage::freeze);
                    install_step(plan, result, guard, between_slices);
                    grouped = false;
                    break;
                }
                catch (const short_ticket&)
                {
                    // The rejected edit left H and F alone. Include all
                    // racing replacements in the new R before narrowing
                    // K, including any that named the rejected cut.
                    valid(guard && guard->owns_lock() && trial && plan.carry.empty() && queued.requests.empty());
                    installing = 0;
                    const bool waiter = grouped && group_stop.stop_requested();
                    grouped = false;
                    result.timing.next(log_stage::commit_before);
                    reap(space.applied, guard, between_slices);
                    sync();
                    // When a full run of scattered records misses the
                    // index bound, back off in 1 MiB steps. Keep the
                    // smaller cap to avoid repeating the failed trial.
                    if (waiter)
                    {
                        budget = inline_pages;
                    }
                    else if (request_mutex && budget > inline_pages)
                    {
                        group_limit = budget = std::max(inline_pages, budget / 2);
                    }
                    else if (
                        request_mutex && plan.through - space.applied == inline_frames
                        && plan.write.size() >= small_turn_frames && inline_frames > 2 * small_turn_frames
                    )
                    {
                        inline_frames -= 1_MiB / page;
                        budget = std::min(budget, inline_frames);
                    }
                    else
                    {
                        budget = std::min(budget, std::max(step_frames, plan.write.size() / 2));
                    }
                    trial = budget > step_frames;
                    result.timing.next(log_stage::select);
                    plan = select(budget, true, trial);
                }
            }
            busy = false;
        }
        else
        {
            installer.reset();
            if (array->journal_layout().epoch != array->store_.sequence())
            {
                array->recovery_checkpoint();
            }
            folding = false;
            while (array->pending_remaps())
            {
                array->step_remap(1_MiB);
            }
            // Use the same funded one-image turn for any indivisible
            // frame too wide to install whole. Its copies are singletons.
            auto wide = std::ranges::find_if(
                records | std::views::reverse,
                [&](const record& entry)
                { return !index.fits(entry.before, entry.after, entry.metadata + entry.tree_pairs(entry.survivors)); }
            );
            // Crossing a zone can also split one atomic frame. Use
            // funded steps until the suffix fits a single destination.
            const auto last = wide == records.rend() ? space.applied : wide->point.lsn;
            if (space.applied < last || capacity_pages - space.free_pages > span_pages)
            {
                while (space.applied < last || capacity_pages - space.free_pages > span_pages)
                {
                    install_step(select(ticket_pages, true), result, nullptr);
                }
                installer.reset();
            }
            // The actual pre-edit high water can be much lower than
            // the reservation. A forced turn can finish without copies.
            if (!records.empty())
            {
                auto media = std::move(writer);
                install_all(*media, result);
                writer = std::move(media);
            }
        }
        if (!heat->size())
        {
            last_ms = 0;
        }
        limit_frames();
    }
    catch (const checkpoint_store::interrupted&)
    {
        // Shutdown only interrupts a group without native dependencies.
        // Even if certification won the race, F protects both outcomes.
        // Commit just the outstanding log group and discard this array.
        valid(!failed);
        failed = true;
        submitted.notify_all();
        valid(
            grouped && guard && guard->owns_lock() && shutdown.stop_requested() && !pending_pages
            && queued.requests.empty() && writer
        );
        space.committed = writer->commit().lsn;
        valid(space.committed == space.visible);
        stopped = true;
        return {.stopped = true};
    }
    catch (...)
    {
        if (guard && !guard->owns_lock())
        {
            guard->lock();
        }
        failed = true;
        submitted.notify_all();
        throw;
    }
    return result;
}

void logged_session::state::copy_pages(wl::writer& media, const dirty_set::pack& plan)
{
    prefetch(plan);
    for (const auto& p : plan.carry)
    {
        const auto& value = nodes.at(p.id.ino).pages.at(p.id.offset);
        const auto& image = load(value);
        valid(p.lsn == value.lsn && p.user_lsn == value.user_lsn && crc32c(image) == value.crc);
        const auto original = require_value(heat->find(p.id, 0), errc::corrupt, "missing dirty page");
        encoder e;
        e.u32(3);
        e.u64(p.lsn);
        e.u64(p.last_ms);
        e.u32(original.rewrites);
        e.u8(p.hot);
        e.u64(value.length);
        std::array frame{
            wl::item{wl::item_type::metadata, e.bytes},
            wl::item{wl::item_type::page, image, p.id.ino, p.id.offset, p.user_lsn, value.since}
        };
        const auto point = media.append(op::carry, frame);
        frame[1].position = wl::format_v5::first_page(config, point.end, frame);
        apply(point.lsn, op::carry, frame);
        records.back().point = point;
    }
    space.committed = media.commit().lsn;
}

// Keep the visible graph throughout. A selected page can already
// have been removed, clipped or replaced by a request above the cut.
void logged_session::state::rebase(
    const dirty_set::pack& plan,
    drain_result& result,
    std::unique_lock<std::mutex>* guard,
    const std::function<void()>& between_slices
)
{
    const auto& work = *installer;
    // The new graph and subtree totals are now visible. Dirty entries
    // still shadow identical installed bytes. Keep K and the old credit
    // charges through every slice, so a racing replacement pays in full.
    // A new write after erasure starts from the verified HDD version.
    std::size_t slice = 0;
    auto yield_slice = [&](std::size_t count = 1)
    {
        if (guard && slice + count > step_frames)
        {
            pause(*guard, between_slices);
            slice = 0;
        }
        slice += count;
    };
    // Until all roots are switched, the old EOF and masks are still
    // valid: every byte added by this cut is shadowed at V. Rebuild a
    // mask only when a clip actually leaves. Keep the old one intact
    // across yields and follow any new clips appended during the walk.
    result.rewound = work.touched.size();
    for (auto ino : std::views::keys(work.touched))
    {
        yield_slice();
        auto it = nodes.find(ino);
        if (it == nodes.end())
        {
            continue;
        }
        ++result.rebased;
        auto lsn = it->second.first_clip;
        inode next{};
        if (lsn && lsn <= plan.through)
        {
            while (lsn)
            {
                yield_slice();
                const auto& entry = record_at(lsn);
                if (lsn > plan.through)
                {
                    if (!next.first_clip)
                    {
                        next.first_clip = lsn;
                    }
                    if (entry.hole_end)
                    {
                        next.mask(entry.clip, entry.hole_end, [&] { yield_slice(); });
                    }
                    else
                    {
                        next.clipped = std::min(next.clipped, entry.clip);
                    }
                }
                lsn = entry.next_clip;
            }
            it = nodes.find(ino);
            if (it != nodes.end())
            {
                auto& node = it->second;
                node.holes.swap(next.holes);
                node.clipped = next.clipped;
                node.first_clip = next.first_clip;
                if (!node.first_clip)
                {
                    node.last_clip = 0;
                }
            }
        }
        if (it != nodes.end())
        {
            auto& node = it->second;
            const auto old = base->nodes_.find(ino);
            node.base_end = old == base->nodes_.end() ? 0 : std::min(node.clipped, old->second.info.size);
            node.tree_root = old == base->nodes_.end() ? shora_fs::none : old->second.tree_root;
        }
        if (guard && next.holes.size() > step_frames)
        {
            before_wait();
            guard->unlock();
            next.holes.clear();
            guard->lock();
            live();
        }
    }
    for (const auto& p : plan.write)
    {
        yield_slice();
        if (!discarded.contains(p.id.ino) && heat->erase(p.id, p.lsn))
        {
            auto& pages = nodes.at(p.id.ino).pages;
            const auto it = pages.find(p.id.offset);
            valid(it != pages.end() && it->second.lsn == p.lsn);
            if (!recent.empty() && it->second.length == page)
            {
                remember(p.id, it->second);
            }
            pages.erase(it);
        }
    }
    // A charge lives at the last record in a replacement chain.
    // Even a killed image holds its charge until that record leaves.
    // No live predecessor or clip now points into the prefix. Return
    // the credits together only after the last slice, accounting for
    // any intervening admissions against the old capacity.
    std::uint64_t released_pages = 0;
    std::uint64_t released_slots = 0;
    std::uint64_t released_copies = 0;
    std::uint64_t released_references = 0;
    std::uint64_t released_units = 0;
    for (auto i = space.applied; i < plan.through; ++i)
    {
        yield_slice();
        const auto& entry = record_at(i + 1);
        valid(entry.point.lsn == i + 1 && entry.transferred <= entry.previous.size());
        // A deque append preserves the record, but no node or page
        // iterator may cross a yield. Retire only this version, even
        // when a replacement arrived during an earlier slice.
        // Match the window accounting for intact spans. Small rings
        // keep their page-based slices and opportunities to queue.
        // A fragmented or superseded span still needs bounded searches
        // across pieces of later writes. Never carry an iterator over a yield.
        const auto intact = [&]
        {
            if (!request_mutex || reference_limit() < 2_GiB / page || !entry.direct_pages)
            {
                return false;
            }
            const auto node = nodes.find(entry.ino);
            if (node == nodes.end())
            {
                return true;
            }
            auto& pages = node->second.pages;
            const auto pos = pages.find(entry.first);
            if (pos == pages.end() || pos->second.lsn != entry.point.lsn
                || pos->second.length != entry.direct_pages * page)
            {
                return false;
            }
            valid(pos->second.direct != nullptr);
            pages.erase(pos);
            return true;
        };
        const auto remaining = intact() ? 0 : entry.direct_pages;
        for (std::uint64_t k = 0; k < remaining; k += step_frames)
        {
            const auto count = std::min<std::uint64_t>(step_frames, entry.direct_pages - k);
            yield_slice(count);
            const auto first = entry.first + k * page;
            if (auto it = nodes.find(entry.ino); it != nodes.end())
            {
                auto& pages = it->second.pages;
                auto pos = pages.lower_bound(first);
                while (pos != pages.end() && pos->first < first + count * page)
                {
                    if (pos->second.lsn == entry.point.lsn)
                    {
                        valid(pos->second.direct != nullptr);
                        pos = pages.erase(pos);
                    }
                    else
                    {
                        ++pos;
                    }
                }
            }
        }
        released_units += reference_cost(entry.direct_pages, entry.pins.size());
        released_references += entry.direct_pages;
        released_pages += entry.previous.size() - entry.transferred;
        released_slots += entry.slots + entry.image_slots;
        if (entry.survivors > 1 && !discarded.contains(entry.ino))
        {
            const auto extra = entry.survivors - 1;
            released_copies += extra;
            if (auto it = nodes.find(entry.ino); it != nodes.end())
            {
                valid(it->second.copies >= extra);
                it->second.copies -= extra;
            }
        }
        records.pop_front();
    }
    for (auto ino : std::views::keys(work.touched))
    {
        yield_slice();
        if (auto it = touched.find(ino); it != touched.end() && it->second <= plan.through)
        {
            forget(ino);
            touched.erase(it);
        }
    }
    reap(plan.through, guard, between_slices);
    valid(space.free_pages <= capacity_pages && released_pages <= capacity_pages - space.free_pages);
    valid(space.free_slots <= capacity_slots && released_slots <= capacity_slots - space.free_slots);
    valid(released_copies <= copies && released_references <= referenced);
    valid(released_units <= reference_units);
    reference_units -= released_units;
    referenced -= released_references;
    if (!referenced)
    {
        rewrite_ino = rewrite_end = rewrite_until = 0;
    }
    const auto pages = capacity_pages - space.free_pages - released_pages;
    const auto slots = capacity_slots - space.free_slots - released_slots;
    copies -= released_copies;
    valid(work.capacity_pages >= queued.pages);
    capacity_pages = work.capacity_pages - queued.pages;
    capacity_slots = work.capacity_slots;
    const auto remaining = records.size();
    valid(work.space.free_frames >= remaining && capacity_pages >= pages && capacity_slots >= slots);
    space.free_frames = work.space.free_frames - remaining;
    space.free_pages = capacity_pages - pages;
    space.free_slots = capacity_slots - slots;
    disk_usage = work.disk_usage;
    index = work.index;
    destination = work.destination;
    span_pages = work.span_pages;
    soft_reserve = work.soft_reserve;

    space.applied = plan.through;
    if (space.applied >= inline_until)
    {
        bypass_pages = 0;
    }
}

// Never consult V, the live writer or its dirty index in this phase.
void logged_session::state::replay_step(
    std::uint64_t start,
    std::uint64_t span,
    wl::head prefix,
    const wl::anchor& required,
    const dirty_set::pack& plan,
    drain_result& result,
    std::unique_lock<std::mutex>* guard
)
{
    const auto points = reset();
    // Use the exact span frozen at selection even if another partial
    // zone has become larger since the last foreground append.
    destination = start;
    span_pages = span;
    const auto cut = prefix.committed;
    valid(points.applied == prefix.floor && cut.lsn == plan.through);
    std::map<dirty_set::key, std::uint64_t> chosen;
    for (const auto& p : plan.write)
    {
        chosen.emplace(p.id, p.lsn);
    }
    const auto stats = array->index_stats(base->index_);
    if (!base->delta_table_ && stats.cached_pages < stats.used_pages && chosen.size() >= batch_pages)
    {
        for (auto it = chosen.begin(); it != chosen.end();)
        {
            const auto ino = it->first.ino;
            std::vector<std::uint64_t> offsets;
            while (it != chosen.end() && it->first.ino == ino)
            {
                offsets.push_back(it->first.offset);
                ++it;
            }
            base->prefetch_mappings(ino, offsets);
        }
    }
    result.timing.next(log_stage::replay);
    for (unsigned leg = 0; leg < config.legs; ++leg)
    {
        wl::visitor replay;
        if (!leg)
        {
            replay = [&](const auto& point, op type, items frame)
            {
                array->store_.install_.check();
                apply(point.lsn, type, frame);
            };
        }
        wl::format_v5::scan(config, *logs[leg], prefix, prefix, {prefix.floor, cut}, replay);
    }
    filter(
        [&](auto id, auto lsn)
        {
            auto it = chosen.find(id);
            return it != chosen.end() && it->second == lsn;
        }
    );
    valid(packed == plan.write.size());
    result.timing.next(log_stage::pack);
    publish(cut, required, result, guard);
    const auto recovered = credits();
    valid(recovered.applied == cut && recovered.required == required);
}

// Build and retire the independent read path outside the request
// guard. Switch only between requests. A cold read may need both the
// old checksum tree and the old file tree until the very last barrier.
void logged_session::state::member_work(
    std::unique_lock<std::mutex>* guard,
    const std::function<void()>& run,
    const std::function<void()>& finish
)
{
    if (!guard)
    {
        run();
        if (finish)
        {
            finish();
        }
        return;
    }
    before_wait();
    guard->unlock();
    {
        stripe_array snapshot(*array, config.volume, base->delta_table_ ? std::string{} : base->index_);
        shora_fs view(snapshot, *base);
        std::vector<band_pin> pins;
        if (array->pending_remaps())
        {
            for (auto zone : array->remap_zones())
            {
                pins.emplace_back(array->bands_, array->mapping(zone).band);
            }
        }
        guard->lock();
        live();
        reader = &view;
        guard->unlock();
        // Neither retirement nor interrupted shutdown may use the
        // writer until a foreground publication has returned it.
        const auto retire = [&]
        {
            guard->lock();
            await_submission([&] { return !publishing; });
            reader = nullptr;
        };
        try
        {
            run();
        }
        catch (...)
        {
            retire();
            throw;
        }
        retire();
        live();
        if (finish)
        {
            finish();
        }
        // Unpin remap sources and destroy caches and zone tables off-lock.
        guard->unlock();
    }
    guard->lock();
    live();
}

void logged_session::state::install_step(
    const dirty_set::pack& plan,
    drain_result& result,
    std::unique_lock<std::mutex>* guard,
    const std::function<void()>& between_slices
)
{
    // Commit every dependency before freezing R. Until release, F
    // protects this exact prefix even when D advances on both legs.
    auto prefix = writer->durable();
    prefix.committed = record_at(plan.through).point;
    auto media = std::move(writer);
    copy_pages(*media, plan);
    writer = std::move(media);
    pressure_percent(watermarks);
    result.carried += plan.carry.size();
    installing = plan.through;
    const auto required = writer->durable().committed;
    const auto start = destination;
    const auto span = span_pages;
    if (guard && request_mutex && !speculative)
    {
        valid(guard->mutex() == request_mutex);
        reserve_queue(plan.write.size());
    }
    if (array->journal_layout().epoch != array->store_.sequence())
    {
        member_work(guard, [&] { array->recovery_checkpoint(); });
    }
    // The worker makes room before freezing the prefix. An exclusive
    // foreground step can finish the same job synchronously.
    if (!guard && base->delta_slots_ && (base->fold_ || !base->delta_room(ordinary_pairs)))
    {
        base->fold_deltas();
    }
    member_work(
        guard,
        [&]
        {
            if (!installer)
            {
                installer = std::make_unique<state>();
                installer->base = base;
                installer->array = array;
                installer->config = config;
                installer->logs = logs;
                installer->foreground = this;
            }
            auto& install = array->store_.install_;
            if (grouped)
            {
                valid(array->checkpoint_only_ && plan.carry.empty());
                install = {array->index(base->index_).tree.get(), group_stop.get_token()};
            }
            // The owner requests shutdown only after the last caller.
            // A queued reference still needs its promised native LBA.
            const std::stop_callback stop(
                shutdown,
                [&]
                {
                    if (grouped && queued.requests.empty())
                    {
                        group_stop.request_stop();
                    }
                }
            );
            try
            {
                installer->replay_step(start, span, prefix, required, plan, result, guard);
            }
            catch (const checkpoint_store::interrupted&)
            {
                install = {};
                if (!shutdown.stop_requested())
                {
                    valid(grouped && speculative);
                    throw short_ticket{};
                }
                throw;
            }
            catch (...)
            {
                install = {};
                throw;
            }
            install = {};
        },
        [&]
        {
            result.timing.next(log_stage::retire);
            base->counts_->commit();
            rebase(plan, result, guard, between_slices);
            installing = 0;
            queued.room = 0;
            if (queued.requests.empty())
            {
                result.timing.next(log_stage::commit_after);
                sync();
                result.timing.next(log_stage::floor);
                writer->release(prefix.committed);
            }
            else
            {
                // Recovery with F < H requires the pack to end at WP.
                // Keep the new group volatile until both heads release it.
                valid(guard != nullptr);
                result.timing.next(log_stage::floor);
                writer->release_committed(prefix.committed);
                result.timing.next(log_stage::append);
                submit_queued(*guard);
            }
            result.timing.next(log_stage::cleanup);
            limit_frames();
        }
    );
}

// Pack the remaining whole frames in one verification pass. A batch
// may share paths, but never needs that sharing to fit.
void logged_session::state::install_all(wl::writer& media, drain_result& result)
{
    std::vector<std::uint64_t> batches;
    auto through = space.applied;
    std::size_t pages = 0;
    edit_size width;
    auto before = index.high;
    for (const auto& entry : records)
    {
        pages += entry.fresh(through);
        width.add(entry);
        if (pages > ticket_pages || !index.fits(before, entry.after, width.pairs))
        {
            through = entry.point.lsn - 1;
            batches.push_back(through);
            pages = entry.previous.size();
            width = {};
            width.add(entry);
            before = entry.before;
        }
    }
    const auto start = media.durable();
    const auto target = start.committed;
    batches.push_back(target.lsn);
    auto next = batches.begin();
    auto latest = std::move(heat);
    // Keep all original pins through the last release. The replay
    // interpreter clears its own records after each verified edit.
    const auto held = std::move(records);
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
                filter(
                    [&](auto id, auto lsn)
                    {
                        auto current = latest->find(id, 0);
                        if (!current || current->lsn > point.lsn)
                        {
                            return false;
                        }
                        valid(current->lsn == lsn);
                        return true;
                    }
                );
                if (base->delta_slots_ && (base->fold_ || !base->delta_room(ordinary_pairs)))
                {
                    base->fold_deltas();
                }
                publish(point, target, result);
                base->counts_->commit();
                for (auto ino : std::views::keys(touched))
                {
                    if (nodes.contains(ino))
                    {
                        for (const auto& [offset, value] : nodes.at(ino).pages)
                        {
                            valid(value.direct || latest->erase({ino, offset}, value.lsn));
                        }
                    }
                }
                const auto recovered = reset(point == target);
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
void logged_session::state::admit(
    op type,
    items frame,
    std::uint64_t slots,
    std::uint64_t metadata,
    const file* data,
    std::vector<std::uint64_t> previous,
    image_charge charge,
    const transaction* direct
)
{
    const auto count = static_cast<unsigned>(previous.size());
    record entry{{}, std::move(previous), slots, 0, 0, count};
    // A submitted page and its first replacement need separate
    // destinations. All other versions still inherit their charge.
    const auto pages = entry.fresh(std::max(space.applied, installing));
    entry.image_slots = charge.total;
    slots += charge.fresh;
    entry.metadata = metadata + (records.empty() ? 2 * index.orphans : 0);
    entry.creation = type == op::create;
    if (data)
    {
        entry.ino = data->ino;
        entry.mapped_pages = data->allocated / page;
        entry.appending =
            type == op::write && (direct ? aligned(direct->offset) : frame[1].offset) >= nodes.at(entry.ino).info.size;
    }
    if (direct)
    {
        entry.first = direct->direct.front().offset;
        entry.direct_pages = (aligned(direct->offset + direct->length) - entry.first) / page;
        entry.pins.resize(direct->direct.size());
        if (!writer)
        {
            pin_direct(entry, *direct);
        }
    }
    entry.before = ceiling(0, 0, false);
    entry.after = ceiling(slots, pages + entry.direct_pages, type == op::create || type == op::mkdir);
    // A mandatory copy can land after every previous frame. Until the
    // last multi-image frame leaves, keep its one-page fallback funded
    // even if later writes grow the file or consume more arena space.
    auto tail = copies ? carry_pairs : 0;
    if (count)
    {
        tail = std::max(tail, 2 + std::min(image_pairs, entry.mapped_pages));
    }
    require(
        index.fits(entry.before, entry.after, entry.metadata + entry.tree_pairs(count ? 1 : 0))
            && ((!copies && count <= 1) || index.fits(entry.after, entry.after, tail)),
        writer ? errc::no_space : errc::corrupt,
        "shoraFS log edit exceeds checkpoint budget"
    );
    require(
        space.free_frames && slots <= space.free_slots && pages <= space.free_pages && count <= ticket_pages,
        writer ? errc::no_space : errc::corrupt,
        "shoraFS log credits exhausted"
    );
    if (writer)
    {
        require(
            reference_units + reference_cost(entry.direct_pages, entry.pins.size()) <= reference_limit(),
            errc::no_space,
            "reference window full"
        );
        const auto needed = pages + entry.direct_pages;
        require(!needed || space.free_pages >= needed + soft_reserve, errc::no_space, "reserved GC space");
        fund(frame);
        // The log group bounds encoded bytes, not the native checksum
        // tree. Cap the latter too. A full 16 MiB group of references
        // can otherwise checkpoint over 10 GiB on a single request.
        if (request_mutex && entry.direct_pages && pending_pages >= 4_GiB / page && !busy && queued.requests.empty())
        {
            sync();
        }
    }
    records.push_back(std::move(entry));
    try
    {
        if (writer)
        {
            try
            {
                records.back().point = writer->append(type, frame);
            }
            catch (const error& e)
            {
                if (e.code != errc::resource)
                {
                    throw;
                }
                // Never wait with a provisional record on the deque.
                require(!flushing && queued.requests.empty(), errc::no_space, "queued group full");
                sync();
                records.back().point = writer->append(type, frame);
            }
        }
    }
    catch (...)
    {
        records.pop_back();
        throw;
    }
    if (records.back().direct_pages)
    {
        reference_tail = space.visible + 1;
        reference_depth = std::max(referenced ? reference_depth : 0, reference_tail - space.applied);
        reference_units += reference_cost(records.back().direct_pages, records.back().pins.size());
        referenced += records.back().direct_pages;
    }
    carry_pairs = tail;
    if (count > 1)
    {
        copies += count - 1;
        nodes.at(records.back().ino).copies += count - 1;
    }
    --space.free_frames;
    space.free_slots -= slots;
    space.free_pages -= pages;
    ++space.visible;
}

void logged_session::state::submit(
    transaction tx,
    std::span<byte_buffer> images,
    std::span<const std::uint64_t> offsets,
    std::span<const std::uint8_t> payload,
    const wl::prepared_page* prepared
)
{
    const auto count = prepared ? 1 : images.size();
    const wl::item metadata{wl::item_type::metadata, {}};
    std::array local{metadata, metadata};
    std::vector<wl::item> large;
    std::span<wl::item> frame = local;
    if (count > 1)
    {
        large.resize(count + 1, metadata);
        frame = large;
    }
    frame = frame.first(count + 1);
    std::uint32_t slot = 0;
    tx.previous.reserve(count);
    if (count)
    {
        const auto existing = nodes.find(tx.result.ino);
        const decltype(inode::pages) empty_pages;
        const auto& pages = existing == nodes.end() ? empty_pages : existing->second.pages;
        auto offset = aligned(tx.type == op::write ? tx.offset : tx.result.size);

        for (std::size_t i = 0; i < count; ++i)
        {
            const auto& image = prepared ? *prepared->bytes : images[i];
            if (!offsets.empty())
            {
                offset = offsets.front();
                offsets = offsets.subspan(1);
            }
            if (prepared)
            {
                slot = heat->slot_for({tx.result.ino, offset});
            }
            const auto it = prepared ? (slot ? by_slot[slot] : pages.end()) : pages.find(offset);
            const bool clean = it == pages.end() || it->second.direct;
            tx.previous.push_back(clean ? 0 : it->second.lsn);
            if (tx.previous.back() && tx.previous.back() <= installing)
            {
                tx.installing = installing;
            }
            const auto since = clean ? std::bit_cast<std::uint64_t>(tx.result.attrs.ctime_ns) : it->second.since;
            frame[i + 1] = {wl::item_type::page, image, tx.result.ino, offset, space.visible + 1, since};
            frame[i + 1].prepared = prepared;
            offset += page;
        }
    }
    const auto bytes = tx.encode(base->zone_length_);
    frame.front().bytes = bytes;
    const auto before = space.visible;
    const auto stamp = millis(tx.time);
    const bool direct = !tx.direct.empty();
    try
    {
        // A local full-page replacement on an existing shadow has no
        // namespace work. Keep the same content checks and admission,
        // without decoding the metadata we just encoded.
        const auto known = prepared ? touched.find(tx.result.ino) : touched.end();
        if (known != touched.end())
        {
            content(std::move(tx), frame, images, payload, slot);
            known->second = space.visible;
        }
        else
        {
            const auto dirty_before = direct ? heat->size() : 0;
            apply(space.visible + 1, tx.type, frame, images, payload);
            if (request_mutex && direct && count == 0 && tx.result.size == tx.old_size
                && reference_cost(records.back().direct_pages, tx.direct.size()) < records.back().direct_pages
                && heat->size() < dirty_before)
            {
                const auto end = tx.offset + tx.length;
                if (rewrite_ino != tx.result.ino || stamp >= rewrite_until || end > rewrite_end)
                {
                    rewrite_ino = tx.result.ino;
                    rewrite_end = end;
                    rewrite_until = stamp + 200;
                }
            }
        }
        // Smooth the body transfer for mounted overwrite bursts only.
        // No part of a group containing an unflushed native reference
        // may reach the log. The commit still flushes every leg.
        if (request_mutex && prepared && !direct && !pending_pages && !flushing && queued.requests.empty())
        {
            writer->stage_body();
        }
        pressure_percent(watermarks);
        if (space.visible == space.committed + 1)
        {
            pending_ms = stamp;
        }
        // With no dirty images there is no page deadline. Coalesce
        // metadata for 10 ms or a reference stream for its idle window.
        // The first name behind a frozen prefix starts its own window.
        // Inheriting the expired one can trigger a turn on every arrival.
        if (records.size() == 1 || (before == installing && !records.back().ino) || direct)
        {
            idle_ms = stamp + (direct ? 200 : 10);
        }
    }
    catch (const error& e)
    {
        // A tree lookup for allocation accounting also reads media.
        // Only a clean pre-admission refusal may leave the view usable.
        if (e.code == errc::no_space && space.visible == before)
        {
            pressure = true;
            throw retry(e.what());
        }
        if (space.visible != before)
        {
            failed = true;
            progress_direct();
            throw error(errc::io, e.what());
        }
        if (e.code != errc::invalid)
        {
            failed = true;
        }
        throw;
    }
    catch (...)
    {
        if (space.visible != before)
        {
            failed = true;
            progress_direct();
        }
        throw;
    }
}

void logged_session::state::apply(
    std::uint64_t lsn,
    op type,
    items frame,
    std::span<byte_buffer> images,
    std::span<const std::uint8_t> payload
)
{
    valid(lsn == space.visible + 1);
    if (type == op::carry)
    {
        carry(frame);
        return;
    }
    auto tx = transaction::decode(type, frame, base->zone_length_);
    if (tx.installing)
    {
        valid(
            tx.installing < lsn
            && std::ranges::any_of(tx.previous, [&](auto source) { return source && source <= tx.installing; })
        );
    }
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
    try
    {
        for (auto ino : std::views::keys(changes))
        {
            shadow(ino);
        }
        if (data)
        {
            content(std::move(tx), frame, images, payload);
        }
        else
        {
            namespace_edit(std::move(tx), frame);
        }
    }
    catch (...)
    {
        for (auto ino : std::views::keys(changes))
        {
            forget(ino);
        }
        throw;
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

void logged_session::state::remove(bool directory, const key& name, bool keep)
{
    writable();
    const auto& f = info(find(name));
    require(f.directory == directory && (!directory || empty(f.ino)), errc::invalid, "invalid removal");
    transaction tx{directory ? op::rmdir : op::unlink, f};
    tx.time = now();
    tx.keep = keep;
    submit(tx);
}

void logged_session::unlink(const std::string& name, std::uint64_t parent, bool keep)
{
    state_->remove(false, {parent, name}, keep);
}

void logged_session::rmdir(const std::string& name, std::uint64_t parent)
{
    state_->remove(true, {parent, name});
}

void logged_session::rename(
    const std::string& from,
    const std::string& to,
    std::uint64_t parent,
    std::uint64_t dest,
    bool keep
)
{
    auto& s = *state_;
    s.writable();
    state::transaction tx{op::rename, s.info(s.find({parent, from}))};
    if (parent == dest && from == to)
    {
        return;
    }
    require(shora_fs::valid_name(to), errc::invalid, "invalid rename target");
    tx.source = parent;
    tx.from = from;
    tx.victim = s.find({dest, to});
    tx.keep = keep;
    tx.result.parent = dest;
    tx.result.name = to;
    tx.result.attrs.ctime_ns = tx.time = s.now();
    s.submit(tx);
}

void logged_session::state::namespace_edit(transaction tx, items frame)
{
    auto& f = tx.result;
    const key target{f.parent, f.name};
    const bool reclaiming = !f.parent && tx.type == op::unlink;
    if (reclaiming)
    {
        valid(names.find(target) && f.name == shora_fs::orphan_name(f.ino));
    }
    const auto found = reclaiming ? names.find(target)->ino : find(target);
    const bool creating = tx.type == op::create || tx.type == op::mkdir;
    const bool moving = tx.type == op::rename;
    const key source{tx.source, tx.from};
    const auto ino = f.ino;
    const auto parent = f.parent;
    decltype(nodes) added;
    std::uint64_t slots = 0;
    std::optional<file> retained;
    const auto code = writer ? errc::invalid : errc::corrupt;
    const auto check_parent = [&](const file& entry, std::uint64_t dest)
    {
        if (entry.directory)
        {
            for (auto p = dest; p != root; p = info(p).parent)
            {
                require(p != entry.ino, code, "directory cycle");
            }
        }
    };
    const auto name_slots = [](const std::string& name) -> std::uint64_t
    {
        return name.size() <= shora_fs::inline_name
                   ? 0
                   : (name.size() - shora_fs::inline_name + shora_fs::more_name - 1) / shora_fs::more_name;
    };
    if (creating || moving)
    {
        slots = name_slots(f.name);
    }
    if (tx.keep || tx.exchange)
    {
        require(found && !reclaiming, code, "missing victim");
        retained = info(found);
        auto& other = *retained;
        require(tx.exchange || !other.directory, code, "cannot keep directory");
        if (tx.exchange)
        {
            check_parent(other, tx.source);
            slots += name_slots(tx.from);
        }
        other.parent = tx.exchange ? tx.source : shora_fs::unlinked;
        other.name = tx.exchange ? tx.from : shora_fs::orphan_name(found);
        other.attrs.ctime_ns = tx.time;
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
        const auto& old = info(ino);
        valid(old.directory == f.directory && old.size == f.size);
        if (moving)
        {
            auto attrs = old.attrs;
            attrs.ctime_ns = tx.time;
            valid(find(source) == ino && found == tx.victim && found != ino && f.attrs == attrs);
            f.allocated = old.allocated;
            if (found && !tx.exchange)
            {
                require(info(found).directory == f.directory && empty(found), code, "incompatible rename victim");
            }
            check_parent(f, parent);
        }
        else
        {
            valid(found == ino && f.attrs == old.attrs && f.directory == (tx.type == op::rmdir) && empty(ino));
        }
    }
    // A removed inode pays for the next surviving link instead.
    // Root attributes and the free counts are in the context.
    const std::uint64_t changed = 1U + (parent > root) + (tx.source > root) + (tx.victim != 0);
    // Reserve possible leaf splits before admission. Preserving a gap
    // early is harmless even on refusal: it describes the unchanged view.
    auto link = creating || moving ? names.prepare(f, moving) : shora_fs::name_index::spare{};
    auto other = retained ? names.prepare(*retained, true) : shora_fs::name_index::spare{};
    const auto preserve = [&](const key& name)
    {
        auto it = directories.lower_bound({name.first, 0});
        const auto* next = names.lower_bound(name).get();
        for (; it != directories.end() && it->first.first == name.first; ++it)
        {
            it->second.preserve(name.second, next && next->parent == name.first ? next : nullptr);
        }
    };
    if (writer && !directories.empty())
    {
        preserve(target);
        if (moving)
        {
            preserve(source);
        }
    }
    admit(tx.type, frame, slots, 2 * changed + slots - (creating ? 2 : 0));
    auto stamp = [&](std::uint64_t dir)
    {
        auto& attrs = nodes.at(dir).info.attrs;
        attrs.mtime_ns = attrs.ctime_ns = tx.time;
    };
    if (!reclaiming)
    {
        stamp(parent);
    }
    if (found)
    {
        names.erase(nodes.at(found).info);
    }
    if (retained)
    {
        nodes.at(found).info = std::move(*retained);
    }
    else if (found)
    {
        auto& victim = nodes.at(found);
        visible_bytes -= victim.info.allocated;
        --visible_files;
        if (writer && victim.pages.size() + victim.holes.size() > step_frames)
        {
            const auto [dirty, hot] = heat->counts(found);
            discarded_pages += dirty;
            discarded_hot += hot;
            valid(copies >= victim.copies);
            copies -= victim.copies;
            discarded.insert(nodes.extract(found));
        }
        else
        {
            for (const auto& [offset, value] : victim.pages)
            {
                ++space.removal_visits;
                retire(found, offset, value, false);
            }
            nodes.erase(found);
        }
    }
    if (moving)
    {
        stamp(tx.source);
        names.erase(nodes.at(ino).info);
        nodes.at(ino).info = std::move(f);
    }
    if (creating)
    {
        ++visible_files;
        ++space.next_inode;
        nodes.merge(added);
    }
    if (creating || moving)
    {
        names.insert(nodes.at(ino).info, std::move(link));
    }
    if (retained)
    {
        names.insert(nodes.at(found).info, std::move(other));
    }
}

byte_buffer logged_session::state::read(
    const inode& node,
    std::uint64_t offset,
    std::size_t length,
    stripe_array::read_plan* plan
) const
{
    require(!node.info.directory, errc::invalid, "not a regular file");
    if (offset >= node.info.size || !length)
    {
        return {};
    }
    const auto size = std::min<std::uint64_t>(node.info.size - offset, length);
    byte_buffer out(size);
    const auto end = offset + size;
    auto it = node.lower_image(aligned(offset));
    try
    {
        auto dest = std::span(out);
        while (offset < end)
        {
            bool hole = false;
            const auto boundary = node.next_boundary(offset, hole);
            const auto next = std::min(boundary, it == node.pages.end() ? end : std::min(it->first, end));
            if (offset < next)
            {
                if (!hole && offset < node.base_end)
                {
                    const auto n = std::min(next, node.base_end) - offset;
                    const auto& fs = physical(node);
                    const auto bytes =
                        plan ? fs.read_tree(fs.nodes_.at(node.info.ino), offset, offset + n, nullptr, plan)
                             : fs.read(node.info.ino, offset, n);
                    require(bytes.size() == n, errc::io, "short shoraFS base read");
                    std::ranges::copy(bytes, dest.begin());
                }
                dest = dest.subspan(next - offset);
                offset = next;
                continue;
            }
            const auto& value = it->second;
            if (value.direct)
            {
                const auto& run = *value.direct;
                const auto first = aligned(offset);
                const auto stop = std::min(it->first + value.length, aligned(end + page - 1));
                ++it;
                const auto n = std::min(stop, end) - offset;
                if (auto pending = queued.requests.find(value.lsn); pending != queued.requests.end())
                {
                    std::ranges::copy(std::span(pending->second).subspan(offset - run.offset, n), dest.begin());
                }
                else
                {
                    try
                    {
                        const auto bytes = physical(node).fetch_range(run, first - run.offset, stop - first, plan);
                        std::ranges::copy(std::span(bytes).subspan(offset - first, n), dest.begin());
                    }
                    catch (const stripe_array::page_probe::miss&)
                    {
                        // Collect the other direct spans before handing off.
                        valid(plan != nullptr);
                    }
                }
                dest = dest.subspan(n);
                offset += n;
                continue;
            }
            const auto& image = load(value);
            require(crc32c(image) == value.crc, errc::io, "damaged logged page");
            const auto n = std::min(page - offset % page, end - offset);
            std::ranges::copy(std::span(image).subspan(offset % page, n), dest.begin());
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
    if (plan)
    {
        plan->check(end - size);
    }
    return out;
}

std::function<void()> logged_session::state::hint(
    std::uint64_t ino,
    std::uint64_t offset,
    stripe_array::page_probe* probe
) const
{
    state::inode clean{};
    const auto& node = view(ino, clean);
    bool hole = false;
    node.next_boundary(offset, hole);
    if (node.info.directory || offset >= node.info.size)
    {
        return {};
    }
    if (const auto it = node.lower_image(offset); it != node.pages.end() && it->first <= offset)
    {
        if (!it->second.direct || queued.requests.contains(it->second.lsn))
        {
            return {};
        }
        const auto& run = *it->second.direct;
        const auto lba = run.lba + (offset - run.offset) / array->block_size();
        return array->prepare_shard_hint(config.volume, run.generation, lba, page, &physical(node).array_, probe);
    }
    if (offset >= node.base_end || hole)
    {
        return {};
    }
    // Only consult the current physical view under the guard. Neither
    // its tree nor the installer's temporary reader may escape.
    const auto& fs = physical(node);
    return fs.tree_read_hint(fs.nodes_.at(ino), offset, array.get(), probe);
}

// The caller runs this without the guard. A cold path carries only a
// device request, never an inode or a transient index. Restart from the
// current roots after each page. Churn or a tiny LRU can prevent progress,
// so limit speculative work and leave the authoritative read to demand.
void logged_session::state::fill_hint(std::uint64_t ino, std::uint64_t offset, stripe_array::page_probe& pages) const
try
{
    for (unsigned round = 0; round < 16; ++round)
    {
        pages.pending->fetch();
        std::function<void()> fill;
        try
        {
            const std::scoped_lock guard(*request_mutex);
            fill = hint(ino, offset, &pages);
        }
        catch (const stripe_array::page_probe::miss&)
        {
            continue;
        }
        if (fill)
        {
            fill();
        }
        return;
    }
}
catch (const error&)
{
    // Demand retries failed replicas and reports any persistent error.
    return;
}
catch (const std::bad_alloc&)
{
    return;
}

std::function<void()> logged_session::prepare_read_hint(
    std::uint64_t ino,
    std::uint64_t offset,
    std::size_t length
) const
try
{
    auto& s = *state_;
    if (s.writer && s.request_mutex)
    {
        if (length >= 128_KiB)
        {
            if (auto hint = s.scan_hint(ino, offset, length))
            {
                // The worker pool normally joins first. Keep the array,
                // band allocator and caches alive through the last pin.
                return [keep = state_, fill = std::move(hint)] { fill(); };
            }
            return {};
        }
        if (length == page && ++s.scan_tick % 1024 == 0)
        {
            s.trim_scans();
        }
    }
    if (!s.writer || length != page || offset % page)
    {
        return {};
    }
    if (!s.request_mutex)
    {
        return s.hint(ino, offset, nullptr);
    }

    using probe = stripe_array::page_probe;
    probe pages{s.loading};
    try
    {
        return s.hint(ino, offset, &pages);
    }
    catch (const probe::miss&)
    {
        return [&s, ino, offset, pages = std::move(pages)]() mutable { s.fill_hint(ino, offset, pages); };
    }
}
catch (const error&)
{
    return {};
}
catch (const std::bad_alloc&)
{
    return {};
}

stripe_array::read_plan* logged_session::plan(demand* work) const
{
    if (!work || work->exhausted_ || !state_->request_mutex)
    {
        return nullptr;
    }
    if (!work->plan_)
    {
        work->plan_ = std::make_shared<stripe_array::read_plan>(state_->array, state_->loading);
    }
    return work->plan_.get();
}

void logged_session::demand::fetch()
{
    if (plan_ && !plan_->fetch())
    {
        exhausted_ = true;
        plan_->give_up();
        plan_.reset();
    }
}

byte_buffer logged_session::read(std::uint64_t ino, std::uint64_t offset, std::size_t length, demand* work) const
{
    state::inode clean{};
    return state_->read(state_->view(ino, clean), offset, length, plan(work));
}

void logged_session::write(
    std::uint64_t ino,
    std::uint64_t offset,
    std::span<const std::uint8_t> bytes,
    bool buffered,
    const wl::prepared_page* prepared,
    demand* work
)
{
    auto& s = *state_;
    s.writable();
    state::inode clean{};
    const auto& node = s.view(ino, clean);
    require(!node.info.directory, errc::invalid, "not a regular file");
    require(bytes.size() <= direct_limit, errc::unsupported, "write exceeds direct request limit");
    const auto end = checked_add(offset, bytes.size());
    require(end <= INT64_MAX, errc::bounds, "file offset overflow");
    if (bytes.empty())
    {
        return;
    }
    // No checkpoint or collection can fund growth beyond the hard
    // limit, even if it reclaims every dead page. Keep overwrites and
    // growth within a partial last page eligible.
    if (aligned(offset) >= node.info.size)
    {
        const auto limit = s.disk_usage.capacity / page - s.zone_pages;
        const auto growth = (end - 1) / page - offset / page + 1;
        require(s.visible_bytes / page + growth <= limit, errc::no_space, "shoraFS data full");
    }
    state::transaction tx{op::write, node.info, node.info.size, offset, bytes.size()};
    auto& f = tx.result;
    f.size = std::max(f.size, end);
    f.attrs.ctime_ns = f.attrs.mtime_ns = tx.time = s.now();
    f.attrs.mode &= ~06000U;
    std::vector<byte_buffer> images;
    std::vector<std::uint64_t> offsets;
    if (bytes.size() > inline_limit && offset == node.info.size && !(offset % page) && !(bytes.size() % page)
        && s.inline_append(bytes.size()))
    {
        const auto before = s.space.visible;
        try
        {
            for (std::size_t i = 0; i < bytes.size(); i += inline_limit)
            {
                write(ino, offset + i, bytes.subspan(i, std::min(inline_limit, bytes.size() - i)));
            }
        }
        catch (...)
        {
            if (s.space.visible != before)
            {
                s.failed = true;
                throw error(errc::io, "incomplete inline append");
            }
            throw;
        }
        s.bypass_pages += bytes.size() / page;
        s.inline_until = s.space.visible;
        return;
    }
    const bool continuation = buffered && s.stream_ino == ino && s.stream_end == offset && offset == node.info.size
                              && aligned(offset + page - 1) < aligned(end);
    const bool burst = continuation && !(offset % page) && !(bytes.size() % page) && s.inline_append(bytes.size());
    if (bytes.size() > inline_limit || (continuation && !burst))
    {
        for (auto at = aligned(offset); at < end && !s.heat->pins().empty(); at += page)
        {
            require(!s.heat->pinned({ino, at}), errc::resource, "direct write overlaps dirty pin");
        }
        s.plan_direct(tx, bytes);
    }
    if (prepared && tx.direct.empty() && offset % page == 0 && bytes.size() == page
        && bytes.data() == prepared->bytes->data())
    {
        s.submit(std::move(tx), {}, {}, bytes, prepared);
    }
    else
    {
        images.reserve(tx.direct.empty() ? 1 + (end - 1 - aligned(offset)) / page : 2);
        for (auto at = aligned(offset); at < end; at += page)
        {
            const auto start = std::max(offset, at);
            const auto n = std::min(at + page, end) - start;
            if (!tx.direct.empty() && n == page)
            {
                continue;
            }
            offsets.push_back(at);
            const auto part = bytes.subspan(start - offset, n);
            if (n == page)
            {
                images.emplace_back(part.begin(), part.end());
            }
            else
            {
                auto& image = images.emplace_back(s.read(node, at, page, plan(work)));
                image.resize(page);
                std::ranges::copy(part, image.data() + (start - at));
            }
        }
        s.submit(std::move(tx), images, offsets, bytes);
    }
    if (burst)
    {
        s.bypass_pages += bytes.size() / page;
        s.inline_until = s.space.visible;
    }
    if (buffered || s.stream_ino == ino)
    {
        s.stream_ino = buffered && bytes.size() >= page ? ino : 0;
        s.stream_end = end;
    }
    s.progress_direct();
}

std::uint64_t logged_session::append(std::uint64_t ino, std::span<const std::uint8_t> bytes)
{
    const auto offset = state_->info(ino).size;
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
    state::inode clean{};
    const auto& node = s.view(ino, clean);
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
        if (f.size < tx.old_size && f.size != at && node.has_image(at))
        {
            auto& boundary = images.emplace_back(s.read(node, at, f.size - at));
            boundary.resize(page);
        }
    }
    shora_fs::apply_attributes(f, update);
    f.attrs.ctime_ns = tx.time = time;
    s.submit(tx, images);
}

void logged_session::state::content(
    transaction tx,
    items frame,
    std::span<byte_buffer> images,
    std::span<const std::uint8_t> payload,
    std::uint32_t slot
)
{
    auto& f = tx.result;
    valid(nodes.contains(f.ino));
    auto& node = nodes.at(f.ino);
    const auto& old = node.info;
    valid(old.parent == f.parent && old.name == f.name && old.directory == f.directory && old.size == tx.old_size);
    const bool shrink = f.size < old.size;
    const bool writing = tx.type == op::write;
    const bool punching = !writing && tx.length;
    auto at = aligned(writing || punching ? tx.offset : f.size);
    std::uint64_t first_hole = 0;
    std::uint64_t end_hole = 0;
    if (writing || punching)
    {
        auto expected = old.attrs;
        expected.mtime_ns = expected.ctime_ns = f.attrs.ctime_ns;
        expected.mode &= ~06000U;
        valid(
            !f.directory && tx.length && tx.length <= INT64_MAX && tx.offset <= INT64_MAX - tx.length
            && f.size == std::max(old.size, tx.offset + tx.length) && f.attrs == expected
        );
        if (punching)
        {
            valid(f.size == old.size && frame.size() <= 3);
            first_hole = aligned(tx.offset + page - 1);
            const auto end = tx.offset + tx.length;
            end_hole = aligned(end == f.size ? end + page - 1 : end);
        }
        else if (!tx.direct.empty())
        {
            valid(frame.size() == 1U + (tx.offset % page != 0) + ((tx.offset + tx.length) % page != 0));
        }
        else
        {
            valid(tx.length <= inline_limit && frame.size() == 2 + (tx.offset + tx.length - 1 - at) / page);
        }
    }
    else
    {
        // A dirty boundary always has a complete after-image, even
        // when the predecessor is now below H.
        const bool boundary = shrink && at != f.size;
        valid(
            frame.size() == 1
                ? !boundary || !node.has_image(at)
                : frame.size() == 2 && boundary && (tx.previous.front() || mapped(node, at) || node.has_image(at))
        );
    }
    f.allocated = old.allocated;
    if (shrink)
    {
        f.allocated -= allocated(node, aligned(f.size + page - 1), UINT64_MAX);
    }
    if (first_hole < end_hole)
    {
        f.allocated -= allocated(node, first_hole, end_hole);
    }
    // The visible allocation counts whole pages. A dense file has
    // no holes to distinguish from rewrites, even during placement.
    const bool dense = old.allocated == aligned(old.size + page - 1);
    image_charge charge;
    decltype(node.pages) replacement;
    // A single inline write cannot clip or move another key. Reuse
    // the predecessor search after admission to splice in its node.
    bool single = writing && tx.direct.empty() && frame.size() == 2;
    auto hint = node.pages.end();
    std::optional<dirty> update;
    for (const auto& item : frame.subspan(1))
    {
        if (!tx.direct.empty() && at >= tx.offset)
        {
            at = aligned(tx.offset + tx.length);
        }
        if (punching)
        {
            valid(
                item.offset >= at && item.offset < tx.offset + tx.length
                && (item.offset < tx.offset || item.offset + page > tx.offset + tx.length)
            );
            at = item.offset;
        }
        valid(
            item.type == wl::item_type::page && item.inode == f.ino && item.offset == at
            && item.user_lsn == space.visible + 1 && item.bytes.size() == page
        );
        hint = slot ? by_slot[slot] : node.pages.lower_bound(at);
        auto it = hint != node.pages.end() && hint->first == at ? hint : node.pages.end();
        if (it == node.pages.end() && hint != node.pages.begin())
        {
            const auto before = std::prev(hint);
            if (before->second.direct && at < before->first + before->second.length)
            {
                it = before;
            }
        }
        if (it != node.pages.end() && it->second.direct)
        {
            single = false;
        }
        const bool inherited = it != node.pages.end() && !it->second.direct && it->second.lsn > installing;
        const bool existing = it != node.pages.end() || (dense && at < old.size) || mapped(node, at);
        const auto cost = inherited ? it->second.slots : existing ? rewrite_slots : new_slots;
        charge.add(cost, inherited);
        if (!existing)
        {
            f.allocated += page;
        }
        const auto source = tx.previous.at(replacement.size());
        const bool consumed = source && source <= space.applied;
        bool hidden = false;
        if (consumed)
        {
            valid(!writer && it == node.pages.end() && base->log_points_);
            hidden = space.visible < base->log_points_->required.lsn;
            // Above R only an explicit overlap with this exact cut
            // can name a consumed source. It was installed, so verify
            // the preserved bytes below against the real mapping.
            valid(hidden || (tx.installing == space.applied && mapped(node, at)));
        }
        else if (it == node.pages.end() || it->second.direct)
        {
            valid(!source && item.dirty_since == std::bit_cast<std::uint64_t>(f.attrs.ctime_ns));
        }
        else
        {
            valid(source == it->second.lsn && item.dirty_since == it->second.since);
        }
        // Check preserved bytes too. Neither a page with another file's
        // prefix nor stale padding at EOF may enter the composed view.
        const auto first = writing || punching ? std::max(at, tx.offset) - at : f.size - at;
        const auto last = writing || punching ? std::min(page, tx.offset + tx.length - at) : page;
        if (!writer && !hidden && (first || last < page))
        {
            auto previous = read(node, at, page);
            previous.resize(page);
            valid(
                std::ranges::equal(item.bytes.first(first), std::span(previous).first(first))
                && std::ranges::equal(item.bytes.subspan(last), std::span(previous).subspan(last))
            );
        }
        valid(!punching || zero(item.bytes.subspan(first, last - first)));
        const bool clipped = punching && (last == page || tx.offset + tx.length == f.size);
        const auto length = clipped ? first : std::min(page, f.size - at);
        valid(length && zero(item.bytes.subspan(length)));
        decltype(dirty::data) data = location{item.position};
        if (!heat)
        {
            data = byte_buffer(item.bytes.begin(), item.bytes.end());
        }
        dirty next{
            std::move(data),
            item.prepared ? item.prepared->checksum
            : writer      ? crc32c(item.bytes)
                          : item.checksum,
            item.dirty_since,
            space.visible + 1,
            space.visible + 1,
            length,
            cost
        };
        if (single && it != node.pages.end())
        {
            update = std::move(next);
        }
        else
        {
            replacement.emplace_hint(replacement.end(), at, std::move(next));
        }
        at += page;
    }
    // Two retained slices with proofs and one incoming node. Retain
    // charges after deletion. No future free is needed for admission.
    inode masked{};
    if (first_hole < end_hole)
    {
        masked.holes = node.holes;
        masked.mask(first_hole, end_hole);
    }
    auto slots = shrink || punching ? rewrite_slots : 0;
    if (!tx.direct.empty())
    {
        // A direct overwrite can retain two fragments of the old
        // range. Each incoming span needs a node and at most two
        // proof slots. Inline edges keep their normal image charges.
        slots = (tx.direct.front().offset < old.size ? rewrite_slots : 0)
                + static_cast<unsigned>(tx.direct.size()) * new_slots;
        for (const auto& run : tx.direct)
        {
            const auto zone = run.lba / base->zone_length_;
            valid(zone < base->streams_.size());
            if (!writer)
            {
                base->validate_extent(run, array->report_volume_zone(config.volume, zone));
                if (base->replay_ownership_)
                {
                    base->replay_ownership_->claim(run.lba / base->sectors_, run.length / page);
                }
            }
            const auto source = std::make_shared<shora_fs::extent>(run);
            f.allocated += run.length;
            if (run.offset < old.size)
            {
                f.allocated -=
                    dense ? std::min(old.allocated, run.end()) - run.offset : allocated(node, run.offset, run.end());
            }
            replacement.emplace_hint(
                replacement.end(),
                run.offset,
                dirty{{}, 0, 0, space.visible + 1, space.visible + 1, run.length, 0, source}
            );
        }
    }
    // The edit covers one interval, including any inline edges. Cut
    // only the outer boundaries. Allocate the right fragment before
    // admission and leave the old view intact across submission.
    const auto start = aligned(shrink ? f.size : tx.offset);
    const auto stop = shrink ? UINT64_MAX : aligned(tx.offset + tx.length + page - 1);
    const bool clip = !single && (writing || punching || shrink) && start < old.size;
    if (clip && !shrink)
    {
        const auto it = node.lower_image(stop);
        if (it != node.pages.end() && it->first < stop)
        {
            auto right = it->second;
            right.length -= stop - it->first;
            masked.pages.emplace(stop, std::move(right));
        }
    }
    const auto* prepared = frame.size() == 2 ? frame[1].prepared : nullptr;
    const auto count = prepared ? 1 : images.size();
    std::vector<std::shared_ptr<byte_buffer>> buffers;
    if (count)
    {
        prepare_images(count);
        buffers.reserve(images.size());
        for (std::size_t i = 0; i < images.size(); ++i)
        {
            buffers.push_back(std::make_shared<byte_buffer>());
        }
    }
    admit(tx.type, frame, slots, 2, &f, std::move(tx.previous), charge, tx.direct.empty() ? nullptr : &tx);
    records.back().overwrite =
        writing && tx.offset % page == 0 && tx.length % page == 0 && f.size == old.size && tx.direct.empty();
    records.back().attributes = !writing && !punching && f.size == old.size;
    if (count)
    {
        // Append may have committed an earlier group. Only now are
        // the new absolute positions and the pending list final.
        auto pos = wl::format_v5::first_page(config, records.back().point.end, frame);
        for (std::size_t i = 0; i < count; ++i)
        {
            const auto slot = std::prev(this->images.end());
            if (!prepared)
            {
                *buffers[i] = std::move(images[i]);
            }
            *slot = image{pos, prepared ? prepared->bytes : std::move(buffers[i])};
            auto& target = update ? *update : replacement.at(frame[i + 1].offset);
            target.data = location{pos, slot};
            pending.splice(pending.begin(), this->images, slot);
            pos += wl::format_v5::page_stride;
        }
    }
    if (writer && !tx.direct.empty())
    {
        append_direct(tx, payload);
    }
    if (clip)
    {
        const auto after = node.pages.lower_bound(start);
        if (after != node.pages.begin())
        {
            const auto left = std::prev(after);
            if (left->second.direct && left->first + left->second.length > start)
            {
                left->second.length = start - left->first;
            }
        }
        node.pages.merge(masked.pages);
    }
    if (shrink || first_hole < end_hole)
    {
        if (node.first_clip)
        {
            record_at(node.last_clip).next_clip = space.visible;
        }
        else
        {
            node.first_clip = space.visible;
        }
        node.last_clip = space.visible;
    }
    if (first_hole < end_hole)
    {
        records.back().clip = first_hole;
        records.back().hole_end = end_hole;
        node.holes.swap(masked.holes);
        auto it = node.pages.lower_bound(first_hole);
        while (it != node.pages.end() && it->first < end_hole)
        {
            retire(f.ino, it->first, it->second, false);
            it = node.pages.erase(it);
        }
    }
    if (shrink)
    {
        records.back().clip = f.size;
        node.clipped = std::min(node.clipped, f.size);
        node.base_end = std::min(node.base_end, f.size);
        const auto first = node.pages.lower_bound(f.size);
        for (auto it = first; it != node.pages.end(); ++it)
        {
            retire(f.ino, it->first, it->second, false);
        }
        node.pages.erase(first, node.pages.end());
    }
    const auto install = [&](std::uint64_t offset, const dirty& value) -> std::uint32_t
    {
        const auto end = offset + std::max(value.length, page);
        auto it = single ? hint : node.pages.lower_bound(offset);
        while (it != node.pages.end() && it->first < end)
        {
            retire(f.ino, it->first, it->second, !value.direct);
            if (single)
            {
                break;
            }
            it = node.pages.erase(it);
        }
        if (heat && !value.direct)
        {
            last_ms = std::max(last_ms, millis(f.attrs.ctime_ns));
            return heat->write(
                {f.ino, offset},
                space.visible,
                millis(f.attrs.ctime_ns),
                millis(std::bit_cast<std::int64_t>(value.since)),
                slot
            );
        }
        return 0;
    };
    if (update)
    {
        if (auto i = install(hint->first, *update))
        {
            by_slot[i] = hint;
        }
        hint->second = std::move(*update);
    }
    else if (single)
    {
        auto i = install(replacement.begin()->first, replacement.begin()->second);
        auto inserted = node.pages.insert(hint, replacement.extract(replacement.begin()));
        if (i)
        {
            by_slot[i] = inserted;
        }
    }
    else
    {
        // map::merge preserves iterators into transferred nodes.
        for (auto it = replacement.begin(); it != replacement.end(); ++it)
        {
            if (auto i = install(it->first, it->second))
            {
                by_slot[i] = it;
            }
        }
        node.pages.merge(replacement);
    }
    // A single inline replacement shadows the old key immediately,
    // including at image_read::finish. Replace its hint at retirement
    // without a second hash walk on the foreground write path.
    if (!single && !recent.empty() && (writing || punching || shrink))
    {
        invalidate(f.ino, start, shrink ? aligned(old.size + page - 1) : stop);
    }
    visible_bytes = visible_bytes - old.allocated + f.allocated;
    node.info = std::move(f);
}
} // namespace tau::shora
