#include <tau/shora/array/stripe_array.hpp>
#include <tau/shora/array/translated_volume.hpp>
#include <tau/shora/device/member_phase.hpp>
#include "stripe_internal.hpp"

#include <algorithm>
#include <bit>
#include <set>

namespace tau::shora
{
std::uint32_t stripe_array::read_member(const zone_mapping& zone, std::size_t stripe, std::uint32_t logical) const
{
    if (store_.config().layout == raid_layout::raid10)
    {
        return read_copy(zone, stripe, logical);
    }
    return physical_slot(stripe, logical);
}

std::uint64_t stripe_array::stripe_bytes() const
{
    return checked_mul(unit_, store_.config().data_members());
}

std::size_t stripe_array::indexed_write_limit(std::uint64_t stripe)
{
    return std::max<std::size_t>(
        max_io,
        std::min<std::uint64_t>(
            paged_index::max_contiguous_changes * translated_block_size,
            stripe * paged_index::max_changes
        )
    );
}

std::size_t stripe_array::stripe_io_limit() const
{
    // One physical operation per member and one checksum-tree transaction.
    if (store_.config().layout != raid_layout::stripe)
    {
        return max_io;
    }
    return std::max<std::size_t>(
        max_io,
        std::min<std::uint64_t>(member_transfer * devices_.size(), stripe_bytes() * paged_index::max_changes)
    );
}

std::size_t stripe_array::stripe_write_limit(stripe_verification verification) const
{
    if (store_.config().layout != raid_layout::stripe)
    {
        return max_io;
    }
    // Each Linux member accepts at most 64 MiB in one verified zone run.
    const auto members = verification == stripe_verification::on_read ? std::min<std::size_t>(devices_.size(), 4) : 1;
    return std::max<std::size_t>(
        max_io,
        std::min<std::uint64_t>(members * max_member_run, stripe_bytes() * paged_index::max_contiguous_changes)
    );
}

std::uint64_t stripe_array::capacity_blocks() const
{
    return checked_mul(checked_mul(geometry_.capacity_blocks, geometry_.block_size) / unit_, stripe_bytes())
           / geometry_.block_size;
}

std::uint64_t stripe_array::zone_blocks() const
{
    return std::bit_ceil(checked_mul(geometry_.zone_blocks, store_.config().data_members()));
}

std::uint64_t stripe_array::valid_bytes(const zone_mapping& z) const
{
    return checked_add(checked_mul(stripe_count(z), stripe_bytes()), z.tail().size());
}

std::uint64_t stripe_array::write_pointer(const zone_mapping& z) const
{
    return z.state == zone_state::full ? capacity_blocks() : valid_bytes(z) / geometry_.block_size;
}

bool stripe_array::can_write() const
{
    return !poisoned_ && !closed_ && !journal_loss_ && store_.writable()
           && std::all_of(
               store_.members().begin(),
               store_.members().end(),
               [&](const auto& id) { return leases_.contains(id); }
           );
}

void stripe_array::require_live() const
{
    require(!poisoned_, errc::io, "native array needs reassembly after a failed mutation");
}

void stripe_array::require_mutable() const
{
    require_live();
    require(!closed_, errc::read_only, "native array is closed");
}

bool stripe_array::writable() const
{
    const std::shared_lock state(sync_->state);
    return can_write() && checksum_ready();
}

stripe_group_info stripe_array::group_info() const
{
    const std::shared_lock state(sync_->state);
    auto members = store_.members();
    for (const auto& id : store_.proposed_members())
    {
        if (std::find(members.begin(), members.end(), id) == members.end())
        {
            members.push_back(id);
        }
    }
    return {store_.config(), std::move(members)};
}

void stripe_array::attach(std::vector<std::shared_ptr<zoned_device>> devices, bool require_leases)
{
    if (options_.stripe_stage)
    {
        const auto& id = options_.stripe_stage->identity();
        const auto proposed = store_.proposed_members();
        require(
            !store_.knows_device(id) && std::ranges::find(store_.members(), id) == store_.members().end()
                && std::ranges::find(proposed, id) == proposed.end(),
            errc::invalid,
            "native stripe staging aliases a member"
        );
        if (!spool_)
        {
            spool_ = std::make_unique<stripe_spool>(options_.stripe_stage);
        }
    }
    std::map<std::string, std::shared_ptr<zoned_device>> by_id;
    for (auto& d : devices)
    {
        require(d && by_id.emplace(d->identity(), d).second, errc::invalid, "duplicate or missing physical adapter");
        require(store_.knows_device(d->identity()), errc::invalid, "unclaimed physical member");
        const auto count = d->report_zones().size();
        // Creation fixes the addressable prefix. Replacement and reassembly
        // use that same persisted prefix even when a member has extra zones.
        require(
            same_geometry(geometry_, d->geometry()) && count >= physical_zones_ && count <= 65536
                && (store_.sequence() != 0 || count == physical_zones_),
            errc::invalid,
            "physical geometry does not match native metadata"
        );
    }
    all_devices_ = std::move(devices);
    // Members change: nothing cached survives (S1-15). Reads are drained here, or none exists yet.
    if (!reads_)
    {
        // Choose the default once, before admitting I/O. A logical batch
        // consumes one run per physical member, including mirrors and parity.
        // Leave room for at least four batches within the write-back budget.
        if (!options_.zone_batch_bytes && !all_devices_.empty())
        {
            const auto members = store_.config().members;
            auto run = std::min<std::uint64_t>(16_MiB, options_.writeback_bytes / (4ULL * members));
            for (const auto& d : all_devices_)
            {
                run = std::min<std::uint64_t>(run, d->queued_write_bytes());
            }
            if (run > member_transfer)
            {
                options_.zone_batch_bytes = run * store_.config().data_members();
            }
        }
        reads_ = std::make_shared<read_state>(*this);
    }
    reads_->clear();
    (void)store_.io(); // created now: const reads only look it up
    sync_->reset_io.reset();
    // Sharing a synchronous device worker would serialize unrelated I/O
    // behind both fsyncs of a file-backed reset. Preserve simulated ordering
    // and use separate issuers only on explicitly concurrent adapters.
    if (options_.deferred_reset_limit && store_.io().kind() == io::backend::threads
        && std::ranges::all_of(all_devices_, [](const auto& d) { return d->concurrent_reset(); }))
    {
        sync_->reset_io = std::make_unique<io::engine>(io::backend::threads);
    }
    auto detached = std::move(devices_);
    devices_.clear();
    for (const auto& id : store_.members())
    {
        auto it = by_id.find(id);
        devices_.push_back(it == by_id.end() ? nullptr : it->second);
    }
    // A member that left the roster no longer needs its queue (S1-9): no batch is in flight here.
    for (const auto& d : detached)
    {
        if (d && std::ranges::find(devices_, d) == devices_.end())
        {
            store_.release_io(d.get());
        }
    }
    // A roster change follows a full commit (J5a), so no slot holds unflushed data here.
    {
        const std::scoped_lock lock(sync_->pending);
        sync_->data_dirty.assign(devices_.size(), false);
    }
    if (require_leases || store_.writable() || store_.maintenance_writable())
    {
        auto needed = store_.proposed_members();
        for (const auto& id : needed)
        {
            if (leases_.contains(id))
            {
                continue;
            }
            auto it = by_id.find(id);
            auto lease = it != by_id.end() ? it->second->try_acquire_writer() : nullptr;
            if (!lease)
            {
                leases_.clear();
                break;
            }
            leases_.emplace(id, std::move(lease));
        }
        std::erase_if(
            leases_,
            [&](const auto& item) { return std::find(needed.begin(), needed.end(), item.first) == needed.end(); }
        );
    }
}

std::uint64_t stripe_array::metadata_bytes() const
{
    const std::shared_lock state(sync_->state);
    return checked_add(checkpoint_store::media_size, metadata_end());
}

std::uint32_t stripe_array::logical_zone_limit() const
{
    const bool paged = format_version_ == native_format_version_v9;
    const auto reserve = paged && physical_zones_ > 1024 ? 4U : 1U;
    return physical_zones_ > reserve ? std::min(physical_zones_ - reserve, paged ? 65535U : 1024U) : 0U;
}

stripe_array::stripe_array(
    checkpoint_store store,
    std::vector<std::shared_ptr<zoned_device>> devices,
    std::uint32_t logical_zones,
    std::uint32_t stripe_unit,
    bool rotate,
    array_options options
)
    : store_(std::move(store))
    , unit_(stripe_unit)
    , sync_(std::make_unique<concurrency>())
    , format_version_(options.format_version)
    , options_(std::move(options))
{
    if (options_.io)
    {
        store_.set_io(options_.io);
    }
    require(
        store_.sequence() == 0 && !devices.empty() && devices.front(),
        errc::invalid,
        "native creation requires an empty metadata store"
    );
    require(
        format_version_ == native_format_version || format_version_ == native_format_version_v9,
        errc::unsupported,
        "unsupported native creation version"
    );
    geometry_ = devices.front()->geometry();
    geometry_.validate();
    auto count = devices.front()->report_zones().size();
    require(count <= 65536, errc::bounds, "too many physical zones");
    physical_zones_ = static_cast<std::uint32_t>(count);
    require(logical_zones && logical_zones <= logical_zone_limit(), errc::bounds, "invalid native logical zone count");
    require(
        !rotate || store_.config().layout == raid_layout::raid5,
        errc::invalid,
        "rotating placement requires RAID5"
    );
    rotate_ = rotate;
    compact_tails_ = count > 1024;
    resize_zones(logical_zones);
    if (!unit_)
    {
        unit_ = 64_KiB;
    }
    validate();
    create_journal_layout();
    bands_.reset(physical_zones_, journal_.reserved_spares);
    attach(std::move(devices));
    require(can_write(), errc::read_only, "native creation needs every physical member exclusively writable");
    // A new metadata pool must not silently adopt unrelated physical data.
    for (const auto& d : devices_)
    {
        for (const auto& z : d->report_zones())
        {
            require(
                z.wp == 0 && z.state == zone_state::empty,
                errc::invalid,
                "native creation requires reset physical zones"
            );
        }
    }
    create_checksum_index();
    if (options_.threads != 0)
    {
        sync_->threaded = true;
        sync_->committer = std::thread([this] { commit_loop(); });
    }
}

stripe_array::stripe_array(
    checkpoint_store store,
    std::vector<std::shared_ptr<zoned_device>> devices,
    array_options options
)
    : store_(std::move(store))
    , sync_(std::make_unique<concurrency>())
    , options_(std::move(options))
{
    if (options_.io)
    {
        store_.set_io(options_.io);
    }
    decode();
    attach(std::move(devices));
    replay_journal();
    // J4: a writable assembly starts a new epoch before anything else; a read-only or degraded one
    // keeps the replayed state in RAM and writes nothing (J8).
    if (can_write())
    {
        recovery_checkpoint();
        // 4.6 step 6: zones with stripes submitted but not committed wait for the remap job (5.4, S1-13).
        find_remaps();
    }
    // Started whatever the assembly found: an array that becomes writable later (a completed
    // enrollment) commits on it too, and a read-only one never wakes it.
    if (options_.threads != 0)
    {
        sync_->threaded = true;
        sync_->committer = std::thread([this] { commit_loop(); });
    }
}

// A private reader for one logged append. The volume graph and
// checksum roots are immutable until checkpoint, and no old band can
// be recycled by an append. The caller pins remap sources separately.
// In particular do not share an issuer queue with the writer's flush.
stripe_array::stripe_array(const stripe_array& source, const std::string& volume, const std::string& index)
    : devices_(source.devices_)
    , all_devices_(source.all_devices_)
    , geometry_(source.geometry_)
    , physical_zones_(source.physical_zones_)
    , unit_(source.unit_)
    , sync_(std::make_unique<concurrency>())
    , rotate_(source.rotate_)
    , format_version_(source.format_version_)
{
    source.require_live();
    require(source.checkpoint_only_ && !source.rebuild_ && !source.maintenance_, errc::invalid, "unstable read view");
    sync_->repair_target = &source.sync_->repairs;
    store_.allow_writes_ = false;
    store_.config_ = source.store_.config_;
    store_.devices_ = source.store_.devices_;
    store_.members_ = source.store_.members_;
    store_.incarnation_ = source.store_.incarnation_;
    store_.sequence_ = source.store_.sequence_;
    (void)store_.io();
    // Same roster and cache keys on both sides of a logged checkpoint.
    // Keep verified shards and the scan cursors across reader switches.
    reads_ = source.reads_;
    options_.retain_single_shards = source.options_.retain_single_shards;
    resize_zones(source.zone_count_);
    bands_.reset(physical_zones_, 0);
    const auto& zones = volumes_[volume] = source.volume(volume);
    for (auto i : zones)
    {
        const auto& z = mapping(i) = source.snapshot(i);
        if (z.band != no_band)
        {
            value_or_throw(bands_.adopt(z.band, i));
        }
    }
    for (const auto& key : {std::string(checksum_index), index})
    {
        // A reader with a complete slot table only needs checksums.
        if (!key.empty())
        {
            indexes_[key].tree.reset(new paged_index(store_, *source.index(key).tree));
        }
    }
}

// Issues no I/O (7.4): the commit thread finishes the commit it is in, if any, and exits. A shared
// array_options::io engine outlives the array, so the array drops its devices' queues: the engine must
// not pin closed members (their worker threads and file locks).
stripe_array::~stripe_array()
{
    if (reads_ && &reads_->owner == this)
    {
        reads_->shutdown();
    }
    stop_commit_thread();
    stop_resets();
    // Staged batches belong to their zones; every other ticket has ended with its thread's requests.
    for (std::uint32_t i = 0; i < zone_count_; ++i)
    {
        if (auto* b = zones_[i].staged_batch())
        {
            free_batch(b);
        }
    }
    for (const auto& device : all_devices_)
    {
        store_.release_io(device.get());
    }
    store_.release_io();
}

stripe_zone_limits stripe_array::default_zone_limits(
    const physical_geometry& geometry,
    std::uint32_t physical_zones,
    std::uint32_t logical_zones
)
{
    auto headroom = [](std::uint32_t x) { return std::min(3U, x / 4); };
    const auto open = geometry.max_open;
    const auto active = geometry.max_active;
    return {
        .max_open = open ? open - headroom(open) : unlimited_logical_cap,
        .max_active = active ? active - std::min(active, std::max(1U, headroom(active))) : unlimited_logical_cap,
        .reserved_spares = physical_zones > logical_zones ? std::min(2U, physical_zones - logical_zones) : 0,
    };
}

std::uint64_t stripe_array::zone_table_copies() const
{
    const std::shared_lock state(sync_->state);
    return zone_table_copies_;
}

std::vector<std::uint32_t> stripe_array::zone_bands() const
{
    const std::shared_lock state(sync_->state);
    require_live();
    std::vector<std::uint32_t> bands(zone_count_);
    for (std::uint32_t i = 0; i < zone_count_; ++i)
    {
        const std::scoped_lock zone(*zones_[i].lock);
        bands[i] = zones_[i].current.band;
    }
    return bands;
}

io::queue_counts stripe_array::queues_created()
{
    const std::shared_lock state(sync_->state);
    return store_.io().queues_created();
}

stripe_concurrency_stats stripe_array::concurrency_stats() const
{
    stripe_concurrency_stats stats;
    {
        const std::scoped_lock lock(sync_->pending);
        stats = sync_->stats;
    }
    if (spool_)
    {
        spool_->sample(stats);
    }
    return stats;
}

stripe_array::zone_mapping stripe_array::snapshot(std::uint32_t index) const
{
    const auto& r = zones_[index];
    const std::scoped_lock zone(*r.lock);
    auto copy = band_view(r.current, r.current.band);
    copy.tail_value = r.current.tail_value;
    return copy;
}

stripe_array::read_view stripe_array::view(
    std::uint32_t index,
    std::uint64_t from,
    std::uint64_t length,
    band_pin* pin
) const
{
    const auto& r = zones_[index];
    const auto stripe_size = stripe_bytes();
    const std::scoped_lock zone(*r.lock);
    if (pin != nullptr)
    {
        *pin = band_pin(bands_, r.current.band);
    }
    read_view v;
    v.zone = band_view(r.current, r.current.band);
    const auto base = checked_mul(r.current.sealed, stripe_size);
    // Completed requests reach as far as the FIFO's last batch: a later entry is a request in flight.
    const write_ticket* last = nullptr;
    for (const auto* t = r.first; t != nullptr; t = t->next)
    {
        last = t->batch ? t : last;
    }
    v.valid = last ? checked_add(checked_mul(last->first + last->sums.size(), stripe_size), last->tail.size())
                   : checked_add(base, r.current.tail().size());
    v.zone.state = last ? last->state_after : r.current.state;
    v.from = std::max(from, base);
    const auto end = std::min(checked_add(from, length), v.valid);
    if (v.from >= end)
    {
        return v;
    }
    v.bytes.resize(end - v.from);
    // Copies the part of zone bytes [at, at + bytes.size()) within the view.
    auto copy = [&](std::uint64_t at, std::span<const std::uint8_t> bytes)
    {
        const auto begin = std::max(at, v.from);
        const auto stop = std::min(at + bytes.size(), end);
        if (begin < stop)
        {
            std::copy_n(
                bytes.begin() + static_cast<std::ptrdiff_t>(begin - at),
                stop - begin,
                v.bytes.begin() + static_cast<std::ptrdiff_t>(begin - v.from)
            );
        }
    };
    copy(base, r.current.tail());
    for (const auto* t = r.first; t != nullptr; t = t->next)
    {
        // A data shard of stripe `s` is the run of member physical_slot(s, shard), unchanged (raid/layout).
        for (std::size_t i = 0; i < t->sums.size(); ++i)
        {
            const auto s = t->first + i;
            for (std::uint32_t shard = 0; shard < store_.config().data_members(); ++shard)
            {
                const auto at = s * stripe_size + std::uint64_t{shard} * unit_;
                if (at < end && at + unit_ > v.from)
                {
                    copy(at, t->runs[physical_slot(s, shard)].span().subspan(i * unit_, unit_));
                }
            }
        }
        copy((t->first + t->sums.size()) * stripe_size, t->tail);
        if (t == last)
        {
            break;
        }
    }
    return v;
}

stripe_zone_report stripe_array::report_zone(std::uint32_t index, std::uint64_t start) const
{
    const auto v = view(index, 0, 0);
    const auto wp = v.zone.state == zone_state::full ? capacity_blocks() : v.valid / geometry_.block_size;
    return {v.zone.generation, start, zone_blocks(), capacity_blocks(), checked_add(start, wp), v.zone.state, index};
}

bool stripe_array::unchanged(std::uint32_t index, const zone_mapping& zone) const
{
    const auto& r = zones_[index];
    const std::scoped_lock lock(*r.lock);
    return r.current.generation == zone.generation && r.current.band == zone.band;
}

void stripe_array::wait_idle(
    std::shared_lock<ranked_shared_mutex>& state,
    std::unique_lock<ranked_mutex>& zone,
    std::uint32_t index
)
{
    auto& r = zones_[index];
    // A zone waiting for its remap is the caller's to handle (await_remap), outside its operation.
    while (r.busy && !r.needs_remap)
    {
        // Never wait with L4: the busy zone's owner may need a capture to finish (R1). A thread with
        // writes in flight completes them meanwhile: the busy zone's owner may be draining them.
        state.unlock();
        if (owns_tickets())
        {
            zone.unlock();
            (void)progress(true);
        }
        else
        {
            r.idle->wait(zone, [&] { return !r.busy || r.needs_remap || poisoned_; });
            zone.unlock();
        }
        state.lock();
        zone.lock();
        require_live();
    }
}

void stripe_array::clear_busy(std::uint32_t index) noexcept
{
    auto& r = zones_[index];
    bool marked = false;
    {
        const std::scoped_lock lock(*r.lock);
        r.busy = false;
        marked = r.needs_remap;
    }
    r.idle->notify_all();
    if (marked)
    {
        rearm_remap(false); // the job may take the zone now (S1-13)
    }
}

stripe_array::zone_mapping& stripe_array::mapping(std::uint32_t index)
{
    require(index < zone_count_, errc::bounds, "native zone out of bounds");
    return zones_[index].current;
}

const stripe_array::zone_mapping& stripe_array::mapping(std::uint32_t index) const
{
    require(index < zone_count_, errc::bounds, "native zone out of bounds");
    return zones_[index].current;
}

stripe_array::zone_mapping stripe_array::band_view(const zone_mapping& zone, std::uint32_t band)
{
    zone_mapping view;
    view.logical = zone.logical;
    view.sealed = zone.sealed;
    view.generation = zone.generation;
    view.state = zone.state;
    view.band = band;
    view.tail_version = zone.tail_version;
    return view;
}

void stripe_array::resize_zones(std::uint32_t count)
{
    auto table = std::make_unique<zone_runtime[]>(count);
    for (std::uint32_t i = 0; i < count; ++i)
    {
        if (i < zone_count_)
        {
            table[i] = std::move(zones_[i]);
        }
        table[i].current.logical = i;
    }
    zones_ = std::move(table);
    zone_count_ = count;
    ++zone_table_copies_;
}

void stripe_array::count_zones()
{
    std::uint32_t open = 0;
    std::uint32_t active = 0;
    for (std::uint32_t i = 0; i < zone_count_; ++i)
    {
        const auto state = zones_[i].current.state;
        open += state == zone_state::implicit_open || state == zone_state::explicit_open;
        active += state != zone_state::empty && state != zone_state::full;
    }
    const std::scoped_lock lock(sync_->pending);
    sync_->open_zones = open;
    sync_->active_zones = active;
}

std::uint64_t stripe_array::complete(std::uint64_t journal_bytes, bool staged)
{
    const std::scoped_lock lock(sync_->pending);
    auto& s = *sync_;
    if (!staged && s.changes++ == 0 && s.threaded)
    {
        s.changed.notify_all(); // the commit thread's timer starts now, not at its next wakeup
    }
    if (s.completed == s.durable)
    {
        s.dirty_since = std::chrono::steady_clock::now();
    }
    s.journal_bytes += journal_bytes;
    return ++s.completed;
}

std::uint64_t stripe_array::mark_dirty(std::uint32_t index, bool completes)
{
    auto& r = zones_[index];
    // A seal consumes the old patch. Charge exactly what a capture
    // would take from this zone, including a patch on scratch storage.
    const auto patch = r.staged_patch ? r.staged_patch->length : r.journal_tail.size();
    const auto bytes = patch + r.pending_sums.size() * sizeof(std::uint32_t);
    const std::scoped_lock lock(sync_->pending);
    auto& s = *sync_;
    if (!r.dirty)
    {
        r.dirty = true;
        s.dirty_zones.push_back(index);
    }
    if (s.changes++ == 0 && s.threaded)
    {
        s.changed.notify_all(); // a batch installed by any thread starts the commit timer (S1-12b review)
    }
    if (s.completed == s.durable)
    {
        s.dirty_since = std::chrono::steady_clock::now();
    }
    s.journal_bytes -= r.charged_bytes;
    s.journal_bytes += bytes;
    r.charged_bytes = bytes;
    return completes ? ++s.completed : s.completed;
}

std::uint64_t stripe_array::covered_cut(std::uint64_t cut) const
{
    // Coverage (4.4, N1): below the oldest completion a batch still holds, whichever zone holds it.
    // L4 exclusive here prevents admissions, resets and installations.
    if (format_version_ == native_format_version_v9)
    {
        for (const auto i : sync_->batch_zones)
        {
            const auto& r = zones_[i];
            const std::scoped_lock zone(*r.lock);
            const auto oldest = r.oldest_unrepresented();
            cut = oldest <= cut ? oldest - 1 : cut;
        }
        return cut;
    }
    for (std::uint32_t i = 0; i < zone_count_; ++i)
    {
        const auto& r = zones_[i];
        const std::scoped_lock zone(*r.lock);
        const auto oldest = r.oldest_unrepresented();
        cut = oldest <= cut ? oldest - 1 : cut;
    }
    return cut;
}

std::uint64_t stripe_array::batch_bytes() const
{
    if (per_request_durability || !options_.staging || options_.writeback_bytes == 0)
    {
        return 0;
    }
    return options_.zone_batch_bytes != 0
               ? options_.zone_batch_bytes
               : std::min<std::uint64_t>(8_MiB * store_.config().data_members(), options_.writeback_bytes / 16);
}

void stripe_array::set_state(std::uint32_t index, zone_state state)
{
    mapping(index).state = state;
    mark_dirty(index);
}

void stripe_array::admit_state(zone_state from, zone_state to)
{
    auto open = [](zone_state s) { return s == zone_state::implicit_open || s == zone_state::explicit_open; };
    auto active = [](zone_state s) { return s != zone_state::empty && s != zone_state::full; };
    const std::scoped_lock lock(sync_->pending);
    auto& s = *sync_;
    // Only a growing count is checked, so a zone already counted never fails here.
    require(
        open(from) || !open(to) || s.open_zones < journal_.logical_max_open,
        errc::resource,
        "native open zone limit"
    );
    // A rebuild keeps one more active zone in reserve, as validate() does.
    require(
        active(from) || !active(to)
            || (s.active_zones < journal_.logical_max_active
                && (!rebuild_ || !geometry_.max_active || s.active_zones + 2 < geometry_.max_active)),
        errc::resource,
        "native active zone reserve exhausted"
    );
    s.open_zones = s.open_zones - static_cast<std::uint32_t>(open(from)) + static_cast<std::uint32_t>(open(to));
    s.active_zones = s.active_zones - static_cast<std::uint32_t>(active(from)) + static_cast<std::uint32_t>(active(to));
    // The S1-11 acceptance counter: admissions while a captured transaction is being committed.
    ++s.stats.admissions;
    s.stats.overlapped += s.committing ? 1 : 0;
}

void stripe_array::install_band(std::uint32_t index, std::uint32_t band, std::uint32_t from)
{
    auto& r = zones_[index];
    const std::scoped_lock zone(*r.lock);
    auto& z = r.current;
    if (z.band != no_band)
    {
        value_or_throw(bands_.transfer(z.band, index, band_allocator::no_owner));
    }
    if (from != index)
    {
        value_or_throw(bands_.transfer(band, from, index));
    }
    z.band = band;
    reads_->forget(index); // a band change misses them anyway; this frees them now (S1-15)
    mark_dirty(index);
}

void stripe_array::drop_scratch()
{
    if (maintenance_scan_ && maintenance_scan_->scratch != no_band)
    {
        value_or_throw(
            bands_.transfer(maintenance_scan_->scratch, band_allocator::scratch_owner, band_allocator::no_owner)
        );
    }
    maintenance_scan_.reset();
}
} // namespace tau::shora
