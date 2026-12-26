#include <tau/shora/fs/shora_fs.hpp>
#include "../support/cases.hpp"
#include "../support/v9.hpp"

namespace tau::shora::test
{
namespace
{
using mode = shora_fs::mode;

void cache_lines()
{
    using cache = detail::split_cache;
    cache hints;
    const byte_buffer zeros(4_KiB);
    const auto advance = [&](std::uint32_t crc, std::size_t n)
    {
        check(n == zeros.size(), "page stride changed");
        return extend_crc32c(crc, zeros) ^ crc32c(zeros);
    };
    std::array<std::uint32_t, 17> states{0x5a5a5a5a};
    byte_buffer data(64_KiB, 0xb3);
    const auto fold = [&](std::uint64_t gen)
    { return hints.resolve(15, gen, states, extend_crc32c(states.front(), data), advance); };
    check(fold(7) == cache::result::miss, "cache enabled by default");
    hints.configure(4_KiB);
    hints.remember(15, 7, std::span(data).first(60_KiB));
    check(fold(7) == cache::result::miss, "incomplete physical coverage accepted");
    hints.remember(30, 7, std::span(data).last(4_KiB));
    check(
        fold(7) == cache::result::hit && states[5] == extend_crc32c(states.front(), std::span(data).first(20_KiB)),
        "unaligned interval or nonzero seed"
    );
    check(fold(8) == cache::result::miss, "zone generation ignored");
    auto bad = data;
    bad.at(64_KiB - 1) ^= 1;
    hints.remember(15, 7, bad);
    check(fold(7) == cache::result::rejected, "first pages accepted before end-to-end CRC validation");
    hints.configure(128);
    hints.remember(15, 7, data);
    check(fold(7) == cache::result::miss, "collision accepted stale data");
    check(hints.configure(0) == 0 && !hints.enabled(), "disable failed to discard hints");
}

void lifecycle(raid_layout layout, std::uint32_t block)
{
    v9_rig rig(
        {layout, 4},
        16,
        64_MiB,
        {block, static_cast<std::uint32_t>(1_MiB / block), static_cast<std::uint32_t>(1_MiB / block), 0, 0}
    );
    byte_buffer expected(512_KiB);
    for (std::size_t i = 0; i < expected.size(); ++i)
    {
        expected[i] = static_cast<std::uint8_t>((i * 5 + i / 4096) % 251);
    }
    std::uint64_t ino;
    {
        auto array = rig.create(10, 64_KiB);
        array->create_volume("files", 6);
        shora_fs fs(*array, "files", mode::format, 384, 3);
        check(fs.tree_stats().split_cache_bytes == 0, "volatile split proofs must be opt-in");
        rejects([&] { fs.configure_split_cache(1); });
        rejects([&] { fs.configure_split_cache(1024_MiB + 1); });
        fs.configure_split_cache(4_KiB);
        check(fs.tree_stats().split_cache_bytes && fs.tree_stats().split_cache_bytes <= 4_KiB, "cache exceeded budget");
        // Shift the physical location relative to logical proof boundaries.
        fs.write(fs.create("padding").ino, 0, byte_buffer(4_KiB, 0x12));
        ino = fs.create("file").ino;
        fs.write(ino, 0, std::span(expected).first(68_KiB));
        fs.write(ino, 68_KiB, std::span(expected).subspan(68_KiB));
        fs.sync();
        fs.grow(8, 512);
        const auto write = [&](std::size_t off, std::uint8_t value)
        {
            fs.write(ino, off, byte_buffer(4_KiB, value));
            std::fill_n(expected.begin() + off, 4_KiB, value);
        };
        auto prior = fs.tree_stats();
        write(72_KiB, 0x13);
        write(84_KiB, 0x14);
        write(244_KiB, 0x17);
        auto fast = fs.tree_stats();
        check(
            fast.split_cache_hits == prior.split_cache_hits + 3 && fast.payload_read == prior.payload_read
                && !fast.split_cache_misses && !fast.split_cache_rejects,
            "warm split performed unnecessary payload reads"
        );
        fs.configure_split_cache(128);
        write(140_KiB, 0x57);
        auto cold = fs.tree_stats();
        check(
            cold.split_cache_misses == 1 && cold.payload_read == fast.payload_read + 64_KiB,
            "missing hint bypassed verification"
        );
        fs.configure_split_cache(4_KiB);
        check(fs.read(ino, 0, expected.size()) == expected, "split changed retained pages");
        prior = fs.tree_stats();
        write(300_KiB, 0x6c);
        check(
            fs.tree_stats().split_cache_hits == prior.split_cache_hits + 1
                && fs.tree_stats().payload_read == prior.payload_read,
            "verified file reads did not warm split hints"
        );
        fs.configure_split_cache(0);
        write(400_KiB, 0x39);
        check(fs.tree_stats().payload_read == prior.payload_read + 64_KiB, "disabled cache still served a proof");
        fs.sync();
    }
    rig.restart();
    auto array = rig.open(false);
    shora_fs fs(*array, "files", mode::check);
    rejects([&] { fs.configure_split_cache(4_KiB); });
    check(
        fs.read(ino, 0, expected.size()) == expected && fs.tree_stats().payload_read >= expected.size(),
        "cacheless verification after growth or splitting failed"
    );
}

void retained_damage()
{
    v9_rig rig({raid_layout::stripe, 4}, 10, 64_MiB, {4096, 256, 256, 0, 0});
    array_options options;
    options.stripe_cache_bytes = 0;
    auto array = rig.create(6, 64_KiB, options);
    array->create_volume("files", 6);
    shora_fs fs(*array, "files", mode::format, 384, 3);
    fs.configure_cache(0, false);
    fs.configure_split_cache(4_KiB);
    auto ino = fs.create("damaged").ino;
    byte_buffer data(512_KiB, 0x65);
    fs.write(ino, 0, data);
    fs.sync();
    const auto bands = array->zone_bands();
    const auto first = std::ranges::find_if(bands, [](auto b) { return b != UINT32_MAX; });
    check(first != bands.end(), "missing sealed band");
    // Flip an old, retained byte in the same 64 KiB as the split.
    // The warm edit need not read it, but must preserve its original CRC.
    const auto offset = static_cast<std::uint64_t>(*first) * 1_MiB + 21;
    rig.media[0]->corrupt(offset);
    fs.write(ino, 4_KiB, byte_buffer(4_KiB, 0x29));
    fs.sync();
    check(fs.tree_stats().split_cache_hits == 1 && !fs.tree_stats().payload_read, "corruption test did not hit a hint");
    rejects([&] { fs.read(ino, 0, 4_KiB); });
    auto copy = rig.fork(power_cut_policy::drop_all);
    auto cold = copy.open(false, options);
    rejects([&] { shora_fs verify(*cold, "files", mode::check); });
    rig.media[0]->corrupt(offset);
    auto repaired = rig.fork(power_cut_policy::drop_all);
    auto restored = repaired.open(false, options);
    shora_fs verify(*restored, "files", mode::check);
    std::fill_n(data.begin() + 4_KiB, 4_KiB, 0x29);
    check(verify.read(ino, 0, data.size()) == data, "metadata blessed a bad retained page");
}
} // namespace

void shorafs_split_cache_tests()
{
    cache_lines();
    for (auto layout : {raid_layout::stripe, raid_layout::raid10, raid_layout::raid5, raid_layout::raid6})
    {
        lifecycle(layout, 512);
        lifecycle(layout, 4096);
    }
    retained_damage();
}
} // namespace tau::shora::test
