#include <tau/shora/array/stripe_array.hpp>
#include <tau/shora/array/translated_volume.hpp>
#include <tau/shora/device/member_phase.hpp>
#include "stripe_internal.hpp"

#include <algorithm>
#include <bit>
#include <set>

namespace tau::shora
{
std::uint64_t stripe_array::tail_region_size() const
{
    // Tail pairs are addressed by logical zone number. V3–V5 reserved one
    // pair for every physical band. Preserve their persisted arena geometry.
    const auto slots = compact_tails_ ? std::min(physical_zones_, 1024U) : physical_zones_;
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

std::uint64_t stripe_array::tail_offset(std::uint32_t index, std::uint64_t version) const
{
    return checked_mul(checked_add(checked_mul(index, 2), version % 2), tail_record_size());
}

void stripe_array::persist_tail(std::uint32_t index, const zone_mapping& z)
{
    auto record = encode_tail(index, z.generation, z.tail_version, z.tail);
    if (!record.empty())
    {
        store_.write_auxiliary(tail_offset(index, z.tail_version), record);
    }
}

byte_buffer stripe_array::recover_tail(
    std::uint32_t index,
    const zone_mapping& z,
    std::uint32_t length,
    std::uint32_t checksum,
    bool require_all
) const
{
    require(
        length && length < stripe_bytes() && length % geometry_.block_size == 0 && z.tail_version,
        errc::corrupt,
        "invalid partial-stripe reference"
    );
    auto offset = checked_mul(checked_add(checked_mul(index, 2), z.tail_version % 2), tail_record_size());
    std::optional<byte_buffer> recovered;
    for (std::uint32_t member = 0; member < store_.config().members; ++member)
    {
        if (!require_all && pending_target(index, member))
        {
            continue;
        }
        std::optional<byte_buffer> candidate;
        try
        {
            auto payload = unframe(store_.read_auxiliary(member, offset, static_cast<std::size_t>(tail_record_size())));
            decoder d{payload};
            require(
                d.string() == "tauSHORA-tail" && d.u32() == 1 && d.u32() == index && d.u64() == z.generation
                    && d.u64() == z.tail_version,
                errc::corrupt,
                "partial-stripe record identity mismatch"
            );
            auto bytes = d.blob(512_KiB);
            d.end();
            require(
                bytes.size() == length && crc32c(bytes) == checksum,
                errc::corrupt,
                "partial-stripe record checksum mismatch"
            );
            candidate = std::move(bytes);
        }
        catch (const error&)
        {
            if (require_all)
            {
                throw;
            }
        }
        if (candidate)
        {
            require(!recovered || *recovered == *candidate, errc::corrupt, "conflicting partial-stripe replicas");
            recovered = std::move(candidate);
        }
    }
    return std::move(require_value(recovered, errc::unavailable, "no valid referenced partial-stripe replica"));
}

bool stripe_array::pending_target(std::uint32_t zone, std::uint32_t member) const
{
    return rebuild_ && zone < rebuild_->done.size() && !rebuild_->done[zone] && rebuild_->targets.contains(member)
           && store_.members()[member] == rebuild_->targets.at(member);
}
} // namespace tau::shora
