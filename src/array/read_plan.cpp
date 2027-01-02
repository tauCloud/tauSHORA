#include "read_plan.hpp"

#include "stripe_internal.hpp"

namespace tau::shora
{
stripe_array::read_plan::~read_plan()
{
    owner->reads_->inflight -= held;
}

// A sealed stripe never changes within a generation of its zone.
bool stripe_array::read_plan::range::covers(
    const zone_mapping& now,
    std::uint64_t from,
    std::size_t length,
    std::span<const std::uint32_t> crcs
) const
{
    return start == from && size == length && zone.logical == now.logical && zone.band == now.band
           && zone.generation == now.generation && std::ranges::equal(sums, crcs);
}

byte_buffer stripe_array::read_plan::read(
    const stripe_array& source,
    const std::string& id,
    std::uint64_t lba,
    std::size_t size
)
{
    // validate_extent already checked that the entire proof is in this zone.
    const auto index = [&]
    {
        const std::shared_lock state(source.sync_->state);
        return source.volume(id).at(lba / source.zone_blocks());
    }();
    byte_buffer bytes(size);
    // Preserve the native run size and the short final proof interval.
    const auto offset = lba % source.zone_blocks() * source.block_size();
    for (std::size_t at = 0; at < size; at += max_io)
    {
        auto part = std::span(bytes).subspan(at, std::min(max_io, size - at));
        source.read_segment(index, offset + at, part, false, this);
    }
    return bytes;
}

void stripe_array::read_plan::probe(
    const zone_mapping& zone,
    std::uint64_t start,
    std::span<std::uint8_t> out,
    std::vector<std::uint32_t> sums
)
{
    auto& reads = *owner->reads_;
    const auto width = owner->stripe_bytes();
    const auto unit = owner->unit_;
    const auto members = owner->devices_.size();
    // A refill can publish one member before another. Do not consume
    // the first half only to read it again after joining the second.
    const auto miss = [&]
    {
        // Fragments of one checksum interval ask for the same range.
        if (!cold.empty() && cold.back().covers(zone, start, out.size(), sums))
        {
            throw page_probe::miss{};
        }
        cold.push_back({band_pin(owner->bands_, zone.band), zone, start, out.size(), std::move(sums)});
        throw page_probe::miss{};
    };
    // A retry asks in the same order, so the next entry usually fits.
    for (std::size_t i = 0; i < ready.size(); ++i)
    {
        const auto at = (next + i) % ready.size();
        if (ready[at].covers(zone, start, out.size(), sums))
        {
            std::ranges::copy(ready[at].bytes, out.begin());
            next = at;
            return;
        }
    }
    if (out.size() == max_io && reads.pending)
    {
        const bool busy = [&]
        {
            const std::scoped_lock lock(reads.mutex);
            return std::ranges::any_of(
                reads.issuers,
                [&](const auto& slot) { return slot.job && slot.job->overlaps(zone, start, start + out.size(), width); }
            );
        }();
        if (busy)
        {
            miss();
        }
    }
    for (auto at = start; at < start + out.size();)
    {
        const auto stripe = at / width;
        const auto d = static_cast<std::uint32_t>(at % width / unit);
        const auto crc = sums[(stripe - start / width) * members + owner->physical_slot(stripe, d)];
        const auto part = out.subspan(at - start, std::min(unit - at % unit, out.size() - (at - start)));
        // Retire consumed scan shards, except the shared leading edge.
        const bool keep = out.size() < max_io || (at == start && reads.split_scan);
        const read_state::key key{zone.logical, zone.band, d, zone.generation, stripe};
        if (!reads.lookup(key, crc, at % unit, part, keep))
        {
            miss();
        }
        ++reads.hits;
        at += part.size();
    }
}

// No guard, index or temporary reader. Release all pins before a retry.
bool stripe_array::read_plan::fetch()
try
{
    auto work = std::exchange(cold, {});
    auto& reads = *owner->reads_;
    const bool metadata = !mappings.missing.empty() || !checksums.missing.empty();
    // Allow a full cold tree descent, but only four data retries
    // without forward progress through the file cache.
    constexpr auto round_limit = max_io / 4_KiB + 64;
    if (++rounds > round_limit || (!metadata && ++attempts > 4))
    {
        return false;
    }

    std::size_t reserve = 0;
    std::size_t keep = 0;
    for (auto* group : {&mappings, &checksums})
    {
        auto& pages = group->missing;
        if (pages.empty())
        {
            continue;
        }
        std::ranges::sort(pages, {}, [](const auto& p) { return p.ref.slot; });
        const auto same = [](const auto& a, const auto& b) { return a.ref.slot == b.ref.slot; };
        pages.erase(std::unique(pages.begin(), pages.end(), same), pages.end());
        if (pages.size() + group->fetched.size() > page_probe::batch::limit)
        {
            return restart();
        }
        keep += pages.size() * 4_KiB;
        const auto span = (1ULL + pages.back().ref.slot - pages.front().ref.slot) * 4_KiB;
        reserve = std::max(reserve, std::min<std::size_t>(4_MiB, span));
    }
    for (const auto& part : work)
    {
        const auto unit = owner->unit_;
        const auto bytes = (part.start % unit + part.size + unit - 1) / unit * unit;
        // Allow for verified survivors and one full-stripe recovery
        // alongside the rounded member buffers and demand scratch.
        const auto recovery = 3 * owner->devices_.size() * unit;
        reserve = std::max(reserve, 2 * bytes + part.size + recovery);
    }
    if (keep + reserve > reads.inflight_limit)
    {
        return restart();
    }
    if (!reads.charge(keep + reserve))
    {
        // Never wait with other reservations. A later walk can fetch
        // any discarded ancestors again from the current root.
        mappings.fetched.clear();
        checksums.fetched.clear();
        while (kept > ready_limit)
        {
            kept -= ready.back().size;
            ready.pop_back();
        }
        next = 0;
        reads.inflight -= std::exchange(held, 0);
        while (!reads.charge(keep + reserve))
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    held += keep + reserve;
    const std::atomic<bool> cancelled{};
    for (auto* group : {&mappings, &checksums})
    {
        if (!group->missing.empty())
        {
            group->fetch(cancelled);
            group->missing.clear();
        }
    }
    if (!work.empty())
    {
        const std::scoped_lock lock(reads.mutex);
        if (!reads.logged_fills)
        {
            reads.logged_fills = std::make_unique<io::engine>(io::backend::threads);
        }
    }
    for (auto& part : work)
    {
        reads.join(part.zone, part.start, part.start + part.size);
        part.bytes.resize(part.size);
        owner->read_sealed(part.zone, part.start, part.bytes, 0, 0, 0, part.sums, {}, nullptr, true);
        part.pin.reset();
        if (kept + part.size > ready_limit)
        {
            if (!reads.charge(part.size))
            {
                continue;
            }
            held += part.size;
        }
        kept += part.size;
        ready.push_back(std::move(part));
    }
    reads.inflight -= reserve;
    held -= reserve;
    return true;
}
catch (const error&)
{
    // Rewalk even after an I/O error. The failed page may now be stale.
    return restart();
}
catch (const std::bad_alloc&)
{
    return restart();
}

void stripe_array::read_plan::give_up() const
{
    ++owner->reads_->guarded;
}

bool stripe_array::read_plan::restart()
{
    ahead.reset();
    for (auto* group : {&mappings, &checksums})
    {
        group->missing.clear();
        group->fetched.clear();
    }
    ready.clear();
    kept = 0;
    owner->reads_->inflight -= std::exchange(held, 0);
    return ++errors < 4;
}
} // namespace tau::shora
