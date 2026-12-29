// RFC 0023 S1-14: normal reads check shard CRCs only; scrub and degraded reads still check parity.
#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

namespace tau::shora::test
{
namespace
{
template <class F>
std::optional<errc> failure(F&& f)
{
    try
    {
        f();
    }
    catch (const error& e)
    {
        return e.code;
    }
    return std::nullopt;
}

// Flips bits among the first 33 of `bytes` without changing its CRC32C. The CRC is affine in the bytes, so
// the changes of 33 single bits are linearly dependent in its 32-bit image and a nonempty subset cancels.
void flip_keeping_crc(std::span<std::uint8_t> bytes)
{
    const auto before = crc32c(bytes);
    const byte_buffer zero(bytes.size());
    const auto base = crc32c(zero);
    std::array<std::uint32_t, 32> pivot{};
    std::array<std::uint64_t, 32> pivot_bits{};
    for (unsigned b = 0; b < 33; ++b)
    {
        auto e = zero;
        e[b / 8] ^= static_cast<std::uint8_t>(1U << (b % 8));
        auto value = crc32c(e) ^ base;
        auto bits = std::uint64_t{1} << b;
        while (value && pivot.at(31 - std::countl_zero(value)))
        {
            const auto top = 31 - std::countl_zero(value);
            value ^= pivot.at(top);
            bits ^= pivot_bits.at(top);
        }
        if (value)
        {
            pivot.at(31 - std::countl_zero(value)) = value;
            pivot_bits.at(31 - std::countl_zero(value)) = bits;
            continue;
        }
        for (unsigned i = 0; i < 33; ++i)
        {
            if ((bits >> i) & 1)
            {
                bytes[i / 8] ^= static_cast<std::uint8_t>(1U << (i % 8));
            }
        }
        check(crc32c(bytes) == before, "the damage keeps the shard's CRC32C");
        return;
    }
    check(false, "33 single-bit changes are dependent in a 32-bit CRC");
}
} // namespace

void native_parity_verification(unsigned layout)
{
    const auto config = layout == 0 ? raid_config{raid_layout::raid5, 4} : raid_config{raid_layout::raid6, 4};
    constexpr std::size_t unit = 1024;
    const auto k = config.data_members();
    native_rig rig(config);
    auto io = std::make_shared<native_io_counts>();
    for (auto& dev : rig.devices)
    {
        dev = std::make_shared<counted_zoned_device>(dev, io);
    }
    stripe_array array(rig.metadata.create(), rig.devices, 3, unit);
    byte_buffer data(std::size_t{4} * k * unit);
    for (std::size_t i = 0; i < data.size(); ++i)
    {
        data[i] = static_cast<std::uint8_t>(i * 13 + (i >> 10));
    }
    array.write(0, data);
    array.flush(); // the damage below edits the durable images
    const auto stripe_blocks = static_cast<std::uint32_t>(k * unit / 512);
    const byte_buffer first(data.begin(), data.begin() + static_cast<std::ptrdiff_t>(k * unit));
    auto normal_read = [&]
    {
        io->read = 0;
        const auto bytes = array.read(0, stripe_blocks);
        check(io->read == k * unit, "a normal read reads and checks only the data shards");
        return bytes;
    };
    check(normal_read() == first, "an intact stripe reads back");
    const auto active = std::ranges::find_if(rig.media[0]->zones, [](const auto& zone) { return zone.wp != 0; });
    check(active != rig.media[0]->zones.end(), "sealed stripes have a physical band");
    const auto band = static_cast<std::size_t>(active - rig.media[0]->zones.begin()) * 32 * 512;
    // Stripe 0 is not rotated: data shards on members 0..k-1, parity on the rest.
    auto shard = [&](std::uint32_t member) { return std::span(rig.media[member]->data->bytes).subspan(band, unit); };
    auto damage = [&](std::uint32_t member, bool keep_crc)
    {
        const auto s = shard(member);
        byte_buffer saved(s.begin(), s.end());
        if (keep_crc)
        {
            flip_keeping_crc(s);
        }
        else
        {
            s[7] ^= 0x20;
        }
        return saved;
    };
    auto restore = [&](std::uint32_t member, const byte_buffer& saved)
    { std::ranges::copy(saved, shard(member).begin()); };
    const auto parity_member = config.members - 1;
    // What the CRC catches: a normal read of a damaged data shard reconstructs it from parity; a damaged
    // parity shard is never read. Scrub reports both.
    for (const auto member : {0U, parity_member})
    {
        const auto saved = damage(member, false);
        check(array.read(0, stripe_blocks) == first, "a read survives a shard that fails its CRC");
        check(failure([&] { array.scrub(); }) == errc::unavailable, "scrub reports a shard that fails its CRC");
        restore(member, saved);
    }
    // What only parity catches: damage with a matching CRC, which the old per-read re-encode found.
    {
        const auto saved = damage(parity_member, true);
        check(normal_read() == first, "a normal read never reads parity");
        check(failure([&] { array.scrub(); }) == errc::corrupt, "scrub re-encodes and finds inconsistent parity");
        if (config.parity() == 2)
        {
            const auto refuse_repair = [&]
            {
                const auto before = array.zone_bands();
                array.begin_maintenance(stripe_maintenance_kind::scrub, 65536);
                while (!array.step_maintenance(unit))
                {
                }
                const auto report = array.maintenance_report();
                check(
                    report.unrepairable && !report.repaired_zones && array.zone_bands() == before,
                    "inconsistent reconstruction cannot authorize a repair"
                );
            };
            // A degraded read reconstructs from k shards and checks the parity shard left over.
            const auto lost = damage(0, false);
            check(
                failure([&] { (void)array.read(0, stripe_blocks); }) == errc::corrupt,
                "a degraded read checks parity"
            );
            refuse_repair();
            restore(0, lost);

            // With only k survivors there is no spare parity check. The CRC
            // of the missing second data shard must reject the reconstruction.
            const auto second = damage(1, false);
            const auto p = damage(2, false);
            refuse_repair();
            restore(1, second);
            restore(2, p);
        }
        restore(parity_member, saved);
    }
    {
        const auto saved = damage(0, true);
        check(normal_read() != first, "a normal read trusts a data shard whose CRC matches (5.5)");
        check(failure([&] { array.scrub(); }) == errc::corrupt, "scrub catches a data shard whose CRC collides");
        restore(0, saved);
    }
    array.scrub();
    check(normal_read() == first, "the restored stripe reads back and scrubs clean");
}
} // namespace tau::shora::test
