#include <tau/shora/array/stripe_array.hpp>
#include <tau/shora/array/translated_volume.hpp>
#include <tau/shora/device/member_phase.hpp>
#include "stripe_internal.hpp"

#include <algorithm>
#include <bit>
#include <set>

namespace tau::shora
{
std::uint32_t stripe_array::tail_limit() const
{
    return std::min(physical_zones_, 1024U);
}

std::uint64_t stripe_array::tail_region_size() const
{
    // V8 pairs are addressed by logical zone number. V9 pools the same
    // space and keeps enough slots to replace every live record at once.
    const auto slots = format_version_ == native_format_version_v9 || compact_tails_ ? tail_limit() : physical_zones_;
    return checked_mul(checked_mul(slots, 2), tail_record_size());
}

std::uint64_t stripe_array::tail_record_size() const
{
    return ((stripe_bytes() + 512 + 4095) / 4096) * 4096;
}

byte_buffer stripe_array::encode_tail(
    std::uint32_t index,
    std::uint64_t generation,
    std::uint64_t version,
    std::span<const std::uint8_t> tail
) const
{
    if (tail.empty())
    {
        return {};
    }
    encoder e;
    e.string("tauSHORA-tail");
    e.u32(1);
    e.u32(index);
    e.u64(generation);
    e.u64(version);
    e.blob(tail);
    auto record = frame(e.bytes);
    require(record.size() <= tail_record_size(), errc::bounds, "partial-stripe record exceeds slot");
    record.resize(
        (record.size() + checkpoint_store::page_size - 1) / checkpoint_store::page_size * checkpoint_store::page_size
    );
    return record;
}

std::uint64_t stripe_array::tail_offset(std::uint32_t index, std::uint64_t version, std::uint32_t slot) const
{
    if (format_version_ == native_format_version_v9)
    {
        require(slot < 2 * tail_limit(), errc::corrupt, "invalid native tail slot");
        return checked_mul(slot, tail_record_size());
    }
    return checked_mul(checked_add(checked_mul(index, 2), version % 2), tail_record_size());
}

bool stripe_array::reserve_tail(zone_runtime& zone)
{
    if (format_version_ != native_format_version_v9 || zone.tail_reserved)
    {
        return false;
    }
    const std::scoped_lock lock(sync_->pending);
    require(active_tails_ < tail_limit(), errc::resource, "seal a native partial stripe or reset its zone");
    ++active_tails_;
    zone.tail_reserved = true;
    return true;
}

void stripe_array::release_tail(zone_runtime& zone)
{
    if (!zone.tail_reserved)
    {
        return;
    }
    {
        const std::scoped_lock lock(sync_->pending);
        --active_tails_;
        zone.tail_reserved = false;
    }
    // A previously journaled large patch must not leave capacity behind
    // in every sealed zone across a full-volume pass.
    byte_buffer().swap(zone.journal_tail);
}

void stripe_array::validate_tail_slots() const
{
    if (format_version_ != native_format_version_v9)
    {
        return;
    }
    std::vector<bool> used(std::size_t{2} * tail_limit());
    std::size_t count = 0;
    for (std::uint32_t i = 0; i < zone_count_; ++i)
    {
        const auto& tail = zones_[i].referenced;
        if (!tail.length)
        {
            require(tail.slot == no_band, errc::corrupt, "empty native tail owns a slot");
            continue;
        }
        ++count;
        require(
            tail.slot < used.size() && !used[tail.slot] && tail.version && tail.length < stripe_bytes()
                && tail.length % geometry_.block_size == 0 && count <= tail_limit(),
            errc::corrupt,
            "invalid or duplicate native tail reference"
        );
        used[tail.slot] = true;
    }
}

void stripe_array::prepare_tail_slots()
{
    if (format_version_ != native_format_version_v9)
    {
        return;
    }
    // A failed checkpoint can leave some candidate records on disk.
    // Only the previous committed references exclude slots from reuse,
    // including references to tails already sealed or reset in RAM.
    std::vector<bool> used(std::size_t{2} * tail_limit());
    for (std::uint32_t i = 0; i < zone_count_; ++i)
    {
        const auto& ref = zones_[i].referenced;
        if (ref.length)
        {
            require(ref.slot < used.size() && !used[ref.slot], errc::corrupt, "invalid protected tail slot");
            used[ref.slot] = true;
        }
    }
    std::size_t next = 0;
    std::size_t count = 0;
    for (std::uint32_t i = 0; i < zone_count_; ++i)
    {
        auto& r = zones_[i];
        if (r.current.tail().empty())
        {
            r.current.tail_slot = no_band;
            continue;
        }
        ++count;
        require(r.tail_reserved && count <= tail_limit(), errc::corrupt, "unreserved native partial stripe");
        if (!r.tail_changed)
        {
            require(r.referenced.length, errc::corrupt, "untracked partial stripe");
            r.current.tail_slot = r.referenced.slot;
        }
        else
        {
            while (next < used.size() && used[next])
            {
                ++next;
            }
            require(next < used.size(), errc::corrupt, "partial stripe reservation mismatch");
            r.current.tail_slot = static_cast<std::uint32_t>(next++);
        }
    }
}

byte_buffer stripe_array::recover_tail(
    std::uint32_t index,
    const tail_reference& tail,
    bool require_all,
    scrub_report* report
) const
{
    require(
        tail.length && tail.length < stripe_bytes() && tail.length % geometry_.block_size == 0 && tail.version,
        errc::corrupt,
        "invalid partial-stripe reference"
    );
    const auto offset = tail_offset(index, tail.version, tail.slot);
    std::optional<byte_buffer> recovered;
    std::vector<std::uint32_t> bad;
    bool conflict = false;
    for (std::uint32_t member = 0; member < store_.config().members; ++member)
    {
        if (!require_all && pending_target(index, member))
        {
            continue;
        }
        std::optional<byte_buffer> candidate;
        try
        {
            const auto record = store_.read_auxiliary(member, offset, static_cast<std::size_t>(tail_record_size()));
            auto payload = unframe(record);
            decoder d{payload};
            require(
                d.string() == "tauSHORA-tail" && d.u32() == 1 && d.u32() == index && d.u64() == tail.generation
                    && d.u64() == tail.version,
                errc::corrupt,
                "partial-stripe record identity mismatch"
            );
            auto bytes = d.blob(512_KiB);
            d.end();
            require(
                bytes.size() == tail.length && crc32c(bytes) == tail.checksum,
                errc::corrupt,
                "partial-stripe record checksum mismatch"
            );
            if (report)
            {
                // The offline media audit also compares the zero padding
                // through the last written page. Ignore the unused slot suffix.
                const auto expected = encode_tail(index, tail.generation, tail.version, bytes);
                require(
                    record.size() >= expected.size()
                        && std::ranges::equal(expected, std::span(record).first(expected.size())),
                    errc::corrupt,
                    "bad partial-stripe record padding"
                );
            }
            candidate = std::move(bytes);
        }
        catch (const error&)
        {
            if (report)
            {
                bad.push_back(member);
            }
            else if (require_all)
            {
                throw;
            }
        }
        if (candidate)
        {
            conflict |= recovered && *recovered != *candidate;
            recovered = std::move(candidate);
        }
    }
    if (report)
    {
        if (conflict)
        {
            bad.push_back(UINT32_MAX);
        }
        for (auto member : bad)
        {
            report->add(
                {damage_kind::tail_copy,
                 member,
                 recovered && !conflict,
                 offset,
                 index,
                 tail.stripe,
                 tail.generation,
                 tail.stripe * stripe_bytes(),
                 tail.length}
            );
        }
        if (!recovered || conflict)
        {
            return {};
        }
    }
    require(!conflict, errc::corrupt, "conflicting partial-stripe replicas");
    return std::move(require_value(recovered, errc::unavailable, "no valid referenced partial-stripe replica"));
}

bool stripe_array::pending_target(std::uint32_t zone, std::uint32_t member) const
{
    return rebuild_ && zone < rebuild_->done.size() && !rebuild_->done[zone] && rebuild_->targets.contains(member)
           && store_.members()[member] == rebuild_->targets.at(member);
}
} // namespace tau::shora
