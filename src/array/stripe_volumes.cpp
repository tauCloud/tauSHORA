#include <tau/shora/array/stripe_array.hpp>
#include <tau/shora/array/translated_volume.hpp>
#include <tau/shora/device/member_phase.hpp>
#include <tau/shora/io/path_timing.hpp>
#include "stripe_internal.hpp"

#include <algorithm>
#include <bit>
#include <set>

namespace tau::shora
{
const std::vector<std::uint32_t>& stripe_array::volume(const std::string& id) const
{
    auto it = volumes_.find(id);
    require(it != volumes_.end(), errc::invalid, "unknown native volume");
    return it->second;
}

std::shared_ptr<void> stripe_array::acquire_volume(const std::string& id)
{
    // Requests read the leases without L4; none is in progress while the map changes.
    const exclusive_section section(*this, false, exclusive_section::staged_batches::keep);
    (void)volume(id);
    auto& owner = volume_leases_[id];
    require(owner.expired(), errc::resource, "native volume already has an active view");
    auto token = std::make_shared<int>(0);
    owner = token;
    return token;
}

void stripe_array::authorize_zone(std::uint32_t zone, const std::shared_ptr<void>& lease) const
{
    for (const auto& [id, owner] : volume_leases_)
    {
        if (auto active = owner.lock())
        {
            const auto& extents = volume(id);
            if (std::find(extents.begin(), extents.end(), zone) != extents.end())
            {
                require(
                    active == lease && !active.owner_before(lease) && !lease.owner_before(active),
                    errc::resource,
                    "mutation requires the owning volume lease"
                );
                return;
            }
        }
    }
    require(!lease, errc::invalid, "volume lease does not own this zone");
}

std::vector<std::string> stripe_array::volume_ids() const
{
    const std::shared_lock state(sync_->state);
    std::vector<std::string> ids;
    for (const auto& [id, extents] : volumes_)
    {
        (void)extents;
        ids.push_back(id);
    }
    return ids;
}

std::vector<std::uint32_t> stripe_array::allocate(std::uint32_t count) const
{
    require(count && count <= zone_count_, errc::invalid, "invalid native volume zone count");
    std::set<std::uint32_t> owned;
    for (const auto& [id, extents] : volumes_)
    {
        (void)id;
        owned.insert(extents.begin(), extents.end());
    }
    std::vector<std::uint32_t> chosen;
    for (std::uint32_t i = 0; i < zone_count_ && chosen.size() < count; ++i)
    {
        if (!owned.contains(i) && zones_[i].current.state == zone_state::empty)
        {
            chosen.push_back(i);
        }
    }
    require(chosen.size() == count, errc::no_space, "not enough unowned empty native zones");
    return chosen;
}

void stripe_array::publish_volumes(std::map<std::string, std::vector<std::uint32_t>> volumes)
{
    auto previous = std::move(volumes_);
    volumes_ = std::move(volumes);
    try
    {
        publish();
    }
    catch (...)
    {
        volumes_ = std::move(previous);
        throw;
    }
}

void stripe_array::create_volume(const std::string& id, std::uint32_t count)
{
    const exclusive_section section(*this);
    require_mutable();
    require(
        !id.empty() && id.size() <= 128 && !volumes_.contains(id),
        errc::invalid,
        "invalid or duplicate native volume"
    );
    auto next = volumes_;
    next.emplace(id, allocate(count));
    publish_volumes(std::move(next));
}

void stripe_array::initialize_volumes(const std::map<std::string, std::uint32_t>& volumes)
{
    const exclusive_section section(*this);
    require_mutable();
    require(
        volumes_.empty() && !volumes.empty() && !rebuild_ && !maintenance_,
        errc::invalid,
        "native group is already owned or busy"
    );
    for (std::uint32_t i = 0; i < zone_count_; ++i)
    {
        const auto& z = zones_[i].current;
        require(z.state == zone_state::empty && !valid_bytes(z), errc::invalid, "native group contains data");
    }
    std::map<std::string, std::vector<std::uint32_t>> next;
    std::uint32_t cursor = 0;
    for (const auto& [id, count] : volumes)
    {
        require(
            !id.empty() && id.size() <= 128 && count && count <= zone_count_ - cursor,
            errc::bounds,
            "invalid initial native volume allocation"
        );
        auto& extents = next[id];
        for (std::uint32_t i = 0; i < count; ++i)
        {
            extents.push_back(cursor++);
        }
    }
    publish_volumes(std::move(next));
}

void stripe_array::grow_pool(std::uint32_t count)
{
    const exclusive_section section(*this);
    require_mutable();
    require(!rebuild_ && !maintenance_, errc::resource, "finish native jobs before extending the zone map");
    require(
        count && count <= logical_zone_limit() - zone_count_,
        errc::bounds,
        "native growth exceeds the logical zone limit or spare band reserve"
    );
    {
        const std::scoped_lock lock(sync_->pending);
        check_checkpoint_budget(zone_count_ + count);
    }
    // New zones are empty and own no band; a refused publication shrinks the table again.
    const auto zones = zone_count_;
    resize_zones(zones + count);
    // Growth may take reserved spares; at least one always remains.
    const auto spares = journal_.reserved_spares;
    journal_.reserved_spares = std::min<std::uint32_t>(spares, physical_zones_ - zone_count_);
    bands_.set_reserved_spares(journal_.reserved_spares);
    try
    {
        publish();
    }
    catch (...)
    {
        if (!poisoned_)
        {
            resize_zones(zones);
            journal_.reserved_spares = spares;
            bands_.set_reserved_spares(spares);
        }
        throw;
    }
}

void stripe_array::grow_volume(const std::string& id, std::uint32_t count)
{
    const exclusive_section section(*this);
    require_mutable();
    const auto& owned = volume(id);
    require(
        !volume_leases_.contains(id) || volume_leases_.at(id).expired(),
        errc::resource,
        "cannot grow a leased native volume"
    );
    if (owned.size() >= 4)
    {
        const auto map = indexes_.find("block/" + id);
        require(
            map == indexes_.end() || map->second.owner != id,
            errc::unsupported,
            "cannot grow a translated backing volume"
        );
        auto sector = read_locked(checked_mul(owned.front(), zone_blocks()), 1, true);
        require(!has_translated_header(sector, id), errc::unsupported, "cannot grow a translated backing volume");
    }
    auto extents = allocate(count);
    auto next = volumes_;
    next.at(id).insert(next.at(id).end(), extents.begin(), extents.end());
    publish_volumes(std::move(next));
}

stripe_zone_report stripe_array::volume_zone_report(const std::vector<std::uint32_t>& extents, std::size_t zone) const
{
    require_live();
    return report_zone(extents[zone], checked_mul(zone, zone_blocks()));
}

std::vector<std::uint32_t> stripe_array::offline_volume_bands(const std::string& id) const
{
    const std::shared_lock state(sync_->state);
    require_live();
    require(
        !store_.allow_writes_ && store_.healthy() && !journal_loss_ && !store_.maintenance() && !maintenance_
            && !rebuild_ && std::ranges::all_of(devices_, [](const auto& d) { return d && !d->write_enabled(); }),
        errc::read_only,
        "offline verification needs healthy read-only members"
    );
    const auto& extents = volume(id);
    std::vector<std::uint32_t> bands;
    bands.reserve(extents.size());
    for (auto index : extents)
    {
        const std::scoped_lock zone(*zones_[index].lock);
        bands.push_back(zones_[index].current.band);
    }
    return bands;
}

stripe_zone_report stripe_array::report_volume_zone(const std::string& id, std::uint64_t zone) const
{
    const std::shared_lock state(sync_->state);
    const auto& extents = volume(id);
    require(zone < extents.size(), errc::bounds, "volume zone out of range");
    return volume_zone_report(extents, zone);
}

std::vector<stripe_zone_report> stripe_array::report_volume(const std::string& id) const
{
    const std::shared_lock state(sync_->state);
    const auto& extents = volume(id);
    std::vector<stripe_zone_report> report;
    report.reserve(extents.size());
    for (std::size_t i = 0; i < extents.size(); ++i)
    {
        report.push_back(volume_zone_report(extents, i));
    }
    return report;
}

std::function<byte_buffer()> stripe_array::prepare_stripe_read(
    const std::string& id,
    std::uint64_t lba,
    std::uint32_t sectors,
    stripe_read_batch* batch
) const
{
    auto fetch = record_read(id, lba, sectors, true, batch);
    if (!fetch)
    {
        return {};
    }
    return [this, id, lba, sectors, fetch = std::move(fetch)]
    {
        try
        {
            return fetch();
        }
        catch (const error& e)
        {
            if (e.code != errc::unavailable && e.code != errc::io && e.code != errc::corrupt)
            {
                throw;
            }
        }
        return read_volume(id, lba, sectors);
    };
}

std::function<byte_buffer()> stripe_array::record_read(
    const std::string& id,
    std::uint64_t lba,
    std::uint32_t sectors,
    bool verify_shard,
    stripe_read_batch* batch
) const
{
    const operation op(*this);
    const std::shared_lock state(sync_->state);
    require_live();
    const auto& extents = volume(id);
    const auto logical = lba / zone_blocks();
    if (logical >= extents.size())
    {
        return {};
    }
    const auto zone = snapshot(extents[logical]);
    const auto position = (lba % zone_blocks()) * geometry_.block_size;
    const auto bytes = static_cast<std::uint64_t>(sectors) * geometry_.block_size;
    const auto stripe = position / stripe_bytes();
    const auto within = position % unit_;
    if (stripe >= stripe_count(zone) || bytes > unit_ - within)
    {
        return {};
    }
    const auto shard_index = static_cast<std::uint32_t>((position % stripe_bytes()) / unit_);
    const bool balance = batch && verify_shard && store_.config().layout == raid_layout::raid10;
    const auto member = balance ? read_copy(zone, stripe, shard_index, batch) : read_member(zone, stripe, shard_index);
    const auto dev = devices_[member];
    if (!dev || !dev->concurrent_reads() || pending_target(zone.logical, member))
    {
        return {};
    }
    const auto base = zone.band * checked_mul(geometry_.zone_blocks, geometry_.block_size) + stripe * unit_;
    if (verify_shard)
    {
        if (!sectors)
        {
            return {};
        }
        const auto expected = stripe_checksums(zone, stripe).at(member);
        auto verified = [this, dev, base, expected, zone, stripe, member]
        {
            const operation request(*this);
            require(unchanged(zone.logical, zone), errc::unavailable, "prepared read moved");
            try
            {
                auto shard = dev->read(base, unit_);
                require(shard.size() == unit_ && crc32c(shard) == expected, errc::corrupt, "invalid native data shard");
                return shard;
            }
            catch (const error& e)
            {
                if (e.code == errc::io || e.code == errc::corrupt || e.code == errc::unavailable)
                {
                    read_damage(zone, stripe, 1U << member, !store_.config().parity());
                }
                throw;
            }
        };
        if (reads_->limit >= unit_ && bytes < unit_)
        {
            // Through the stripe cache, keyed and checked like any read's (S1-15).
            const read_state::key key{zone.logical, zone.band, shard_index, zone.generation, stripe};
            // This probe only informs placement. The callback still performs
            // the original generation/CRC-checked lookup and member verification.
            if (balance && !reads_->contains(key, expected))
            {
                ++batch->planned.at(member);
            }
            return [reads = reads_, verified, key, expected, within, bytes]
            {
                byte_buffer out(bytes);
                if (!reads->lookup(key, expected, within, out))
                {
                    auto shard = verified();
                    reads->insert(key, expected, shard);
                    std::copy_n(shard.begin() + static_cast<std::ptrdiff_t>(within), bytes, out.begin());
                }
                return out;
            };
        }
        if (balance)
        {
            ++batch->planned.at(member);
        }
        return [verified, within, bytes]
        {
            auto shard = verified();
            const auto part = std::span(shard).subspan(within, bytes);
            return byte_buffer(part.begin(), part.end());
        };
    }
    const auto offset = base + within;
    return [dev, offset, bytes] { return dev->read(offset, bytes); };
}

byte_buffer stripe_array::read_volume(const std::string& id, std::uint64_t lba, std::uint32_t blocks) const
{
    const io::path_timing::scope timing(io::path_timing::phase::read);
    const operation op(*this);
    // The volume map changes only in drained exclusive sections, which wait for this operation (6.2).
    const auto& extents = [&]() -> const std::vector<std::uint32_t>&
    {
        const std::shared_lock state(sync_->state);
        return volume(id);
    }();
    auto total = checked_mul(extents.size(), zone_blocks());
    require(
        lba <= total && blocks <= total - lba && checked_mul(blocks, geometry_.block_size) <= stripe_io_limit(),
        errc::bounds,
        "native volume read out of bounds"
    );
    if (blocks && blocks <= zone_blocks() - lba % zone_blocks())
    {
        return read_locked(checked_mul(extents[lba / zone_blocks()], zone_blocks()) + lba % zone_blocks(), blocks);
    }
    byte_buffer out;
    out.reserve(static_cast<std::size_t>(checked_mul(blocks, geometry_.block_size)));
    while (blocks)
    {
        auto relative = lba % zone_blocks();
        auto count = static_cast<std::uint32_t>(std::min<std::uint64_t>(blocks, zone_blocks() - relative));
        auto data = read_locked(checked_add(checked_mul(extents[lba / zone_blocks()], zone_blocks()), relative), count);
        out.insert(out.end(), data.begin(), data.end());
        lba += count;
        blocks -= count;
    }
    return out;
}

// Bound publications checkpoint directly. There is no translated map
// entry per payload block, nor a journal transaction to pack. Charge
// the actual queue and buffer footprint and a contiguous checksum range
// starting at the last key of a leaf (and of each parent).
std::size_t stripe_array::logged_write_limit() const
{
    const auto stripe = stripe_bytes();
    const auto& sums = *index(checksum_index).tree;
    for (std::size_t bytes = 64_MiB; bytes >= 4_KiB; bytes /= 2)
    {
        const auto cost = ticket_budget(bytes, stripe, unit_, devices_.size());
        const auto keys = cost.run / unit_ * checksum_slots();
        if (cost.held > options_.writeback_bytes || cost.slots > options_.queue_depth
            || keys > paged_index::max_deferred_changes)
        {
            continue;
        }
        std::size_t pages = 0;
        auto last = keys - 1;
        for (unsigned i = 0; i <= sums.height_; ++i)
        {
            last = (last + 63) / 64;
            pages += 1 + last;
        }
        if (pages <= sums.dirty_limit_)
        {
            return bytes;
        }
    }
    return 0;
}

// The normal indexed limit reserves one map entry per translated 4 KiB
// block. A preflighted shoraFS extent edit is independent of that ratio.
// Bound the actual edit and the worst case (including a carried tail) for
// the checksum tree, queued pieces and physical buffers. If any budget
// would be exceeded, keep the existing data-prefix pipeline.
bool stripe_array::single_append_ticket(const index_update& update, std::size_t size) const
{
    if (checkpoint_only_ && size <= logged_write_limit())
    {
        return true;
    }
    if (!update.append_group || !update.pipeline || format_version_ != native_format_version_v9 || size > 8_MiB
        || update.changes.size() > paged_index::max_contiguous_changes)
    {
        return false;
    }
    const auto cost = ticket_budget(size, stripe_bytes(), unit_, devices_.size());
    return cost.run / unit_ * checksum_slots() <= paged_index::max_changes && cost.slots <= options_.queue_depth
           && cost.held <= options_.writeback_bytes;
}

void stripe_array::write_volume(
    const std::string& id,
    std::uint64_t lba,
    std::span<const std::uint8_t> bytes,
    const std::shared_ptr<void>& lease,
    const index_update* update,
    stripe_verification verification,
    bool fua
)
{
    std::uint32_t zone = 0;
    std::optional<root_reservation> reserve;
    {
        // The volume map changes only in exclusive sections, which drain requests (write_zone holds one).
        const std::shared_lock state(sync_->state);
        const auto& extents = volume(id);
        auto index = lba / zone_blocks();
        require(index < extents.size(), errc::bounds, "native volume write out of bounds");
        if (update)
        {
            require(this->index(update->id).owner == id && !id.empty(), errc::invalid, "unexpected embedded map owner");
            reserve.emplace(*this, update->id, update->context.size());
        }
        zone = extents[index];
    }
    auto relative = lba % zone_blocks();
    const auto limit = indexed_write_limit(stripe_bytes());
    if (!update || !update->pipeline || bytes.size() <= limit)
    {
        write_zone(zone, relative, bytes, lease, update, verification, fua);
        return;
    }

    // An installed prefix is unreachable until the last ticket installs
    // the new root. Never extend this optimization across a zone FIFO.
    require(
        lease && !fua && !per_request_durability && bytes.size() <= 8_MiB && bytes.size() % block_size() == 0
            && relative < capacity_blocks() && bytes.size() / block_size() <= capacity_blocks() - relative,
        errc::invalid,
        "invalid indexed pipeline"
    );
    if (verification == stripe_verification::on_read && single_append_ticket(*update, bytes.size()))
    {
        write_zone(zone, relative, bytes, lease, update, verification, false);
        return;
    }
    std::array<volume_request, 8> prefix{};
    std::size_t count = 0;
    try
    {
        while (bytes.size() > limit)
        {
            const auto chunk = bytes.first(max_io);
            submit_write(zone, relative, chunk, lease, nullptr, verification, false, 0, prefix.at(count++), false);
            relative += chunk.size() / block_size();
            bytes = bytes.subspan(chunk.size());
        }
        // An indexed write forces any open data batch ahead of it. Its
        // synchronous wrapper also drains this thread's earlier tickets.
        write_zone(zone, relative, bytes, lease, update, verification, false);
    }
    catch (...)
    {
        // Rejection before admission can leave older requests outstanding.
        // Their owners must stay alive until progress has retired them.
        while (progress(true))
        {
        }
        throw;
    }
    for (const auto& request : std::span(prefix).first(count))
    {
        require(request.completed && request.result, errc::io, "indexed prefix failed");
    }
}

std::uint64_t stripe_array::append_volume(
    const std::string& id,
    std::uint32_t index,
    std::span<const std::uint8_t> bytes,
    const std::shared_ptr<void>& lease,
    bool fua
)
{
    std::uint32_t zone = 0;
    {
        const std::shared_lock state(sync_->state);
        require_live();
        const auto& extents = volume(id);
        require(index < extents.size(), errc::bounds, "native volume append out of bounds");
        zone = extents[index];
    }
    const auto relative = write_zone(zone, UINT64_MAX, bytes, lease, nullptr, default_stripe_verification, fua);
    return checked_add(checked_mul(index, zone_blocks()), relative);
}

void stripe_array::manage_volume(
    const std::string& id,
    std::uint32_t index,
    zone_op operation,
    const std::shared_ptr<void>& lease
)
{
    std::uint32_t zone = 0;
    {
        const std::shared_lock state(sync_->state);
        const auto& extents = volume(id);
        require(index < extents.size(), errc::bounds, "native volume management out of bounds");
        zone = extents[index];
    }
    manage_zone_op(zone, operation, lease);
}
} // namespace tau::shora

namespace tau::shora
{
std::unique_ptr<volume_view> stripe_array::open_view(const std::string& id)
{
    auto lease = id.empty() ? std::shared_ptr<void>{} : acquire_volume(id);
    return std::unique_ptr<volume_view>(new volume_view(*this, id, std::move(lease)));
}

volume_view::volume_view(stripe_array& array, std::string id, std::shared_ptr<void> lease)
    : array_(array)
    , id_(std::move(id))
    , lease_(std::move(lease))
{
}

volume_view::~volume_view()
{
    try
    {
        while (array_.progress(true))
        {
        }
    }
    catch (...)
    {
        // A cut or a poison: the thread's requests were completed with errors or abandoned.
        return;
    }
}

std::pair<std::uint32_t, std::uint64_t> volume_view::zone_of(std::uint64_t lba) const
{
    const auto blocks = array_.zone_blocks();
    const auto index = lba / blocks;
    if (id_.empty())
    {
        require(index < UINT32_MAX, errc::bounds, "native request out of bounds");
        return {static_cast<std::uint32_t>(index), index * blocks};
    }
    // The volume map changes only in drained exclusive sections.
    const std::shared_lock state(array_.sync_->state);
    const auto& extents = array_.volume(id_);
    require(index < extents.size(), errc::bounds, "native volume request out of bounds");
    return {extents[index], index * blocks};
}

void volume_view::submit(volume_request& r)
{
    r.completed = false;
    r.result = {};
    auto complete = [&r](status result)
    {
        r.result = result;
        r.completed = true;
        if (r.done != nullptr)
        {
            r.done(r);
        }
    };
    try
    {
        switch (r.op)
        {
            case volume_op::write:
            case volume_op::append:
            {
                const auto [zone, base] = zone_of(r.lba);
                const auto relative = r.op == volume_op::append ? UINT64_MAX : r.lba - base;
                // D8: every write is FUA (2.5).
                array_.submit_write(
                    zone,
                    relative,
                    r.data,
                    lease_,
                    nullptr,
                    default_stripe_verification,
                    r.fua || per_request_durability,
                    base,
                    r,
                    true
                );
                return;
            }
            case volume_op::read:
            {
                require(r.data.size() / array_.block_size() >= r.blocks, errc::invalid, "native read buffer too small");
                const auto bytes =
                    id_.empty() ? array_.read(r.lba, r.blocks) : array_.read_volume(id_, r.lba, r.blocks);
                std::ranges::copy(bytes, r.data.begin());
                r.result_lba = r.lba;
                break;
            }
            case volume_op::flush:
                array_.flush();
                break;
            case volume_op::write_zeroes:
                throw error(errc::unsupported, "native write_zeroes is not supported");
            default:
            {
                const auto [zone, base] = zone_of(r.lba);
                const auto kind = r.op == volume_op::open     ? zone_op::open
                                  : r.op == volume_op::close  ? zone_op::close
                                  : r.op == volume_op::finish ? zone_op::finish
                                                              : zone_op::reset;
                array_.manage_zone_op(zone, kind, lease_);
                r.result_lba = base;
                break;
            }
        }
    }
    catch (const error& e)
    {
        if (!r.completed)
        {
            complete(fail(e.code, "native volume request failed"));
        }
        return;
    }
    complete({});
}

status volume_view::run(volume_request& r)
{
    submit(r);
    while (!r.completed)
    {
        require(array_.progress(true) || r.completed, errc::invalid, "a native request was lost");
    }
    // A batch the request closed is the thread's to complete, as after write() (7.1).
    while (array_.progress(true))
    {
    }
    return r.result;
}

bool volume_view::poll(bool wait)
{
    (void)array_.progress(wait);
    return array_.owns_tickets();
}
} // namespace tau::shora
