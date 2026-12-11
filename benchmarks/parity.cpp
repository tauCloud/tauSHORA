// Parity throughput on one core (RFC 0023 S1-14; acceptance: RAID6 encode at least 1.5 GiB/s).
//
//   shora_parity [UNIT_KIB] [--minimum GIBPS]
//
// For RAID5 and RAID6 at several widths, with UNIT_KIB-sized shards (default 64, the S1 stripe unit),
// it times on the calling thread, in GiB of payload per second:
//   encode    encode_shards of one full stripe (the write path);
//   crc-read  CRC32C of every data shard, what a normal read checks (8, 5.5);
//   verify    decode_shards with every shard present: the parity re-encode a scrub runs, and what every
//             read cost before reads became CRC-only;
//   lose-1/2  decode_shards with the first one or two data shards missing (degraded reads, rebuild);
//   L5 us     microseconds per full stripe of what a write does under the zone's lock L5 (5.2, as
//             delivered in S1-12a): encode, CRC32C every shard and copy it into its member run.
// It fails when any RAID6 encode is below --minimum (default 1.5; 0 disables the check).
#include <tau/shora/raid/layout.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string_view>

using namespace tau::shora;

namespace
{
// GiB of `bytes` per second for `step`, repeated for at least a quarter of a second.
double rate(std::size_t bytes, const std::function<void()>& step)
{
    using clock = std::chrono::steady_clock;
    step();
    std::size_t rounds = 0;
    const auto start = clock::now();
    auto elapsed = clock::duration{};
    while (elapsed < std::chrono::milliseconds(250))
    {
        step();
        ++rounds;
        elapsed = clock::now() - start;
    }
    const auto seconds = std::chrono::duration<double>(elapsed).count();
    return static_cast<double>(bytes) * static_cast<double>(rounds) / seconds / static_cast<double>(1_GiB);
}
} // namespace

int main(int argc, char** argv)
{
    std::size_t unit = 64_KiB;
    double minimum = 1.5;
    for (int i = 1; i < argc; ++i)
    {
        const std::string_view arg = argv[i];
        if (arg == "--minimum" && i + 1 < argc)
        {
            minimum = std::strtod(argv[++i], nullptr);
        }
        else
        {
            unit = std::strtoull(argv[i], nullptr, 10) * 1_KiB;
        }
    }
    if (!unit)
    {
        std::fprintf(stderr, "usage: shora_parity [UNIT_KIB] [--minimum GIBPS]\n");
        return 2;
    }
    std::printf("unit %zu KiB, GiB/s of payload on one core\n", unit / 1_KiB);
    std::printf(
        "%-8s %7s %8s %9s %8s %8s %8s %8s\n",
        "layout",
        "members",
        "encode",
        "crc-read",
        "verify",
        "lose-1",
        "lose-2",
        "L5 us"
    );
    bool met = true;
    volatile std::uint32_t sink = 0;
    for (const auto layout : {raid_layout::raid5, raid_layout::raid6})
    {
        for (const std::uint32_t members : {4U, 6U, 8U, 10U})
        {
            const raid_config config{layout, members};
            const auto k = config.data_members();
            byte_buffer payload(unit * k);
            for (std::size_t i = 0; i < payload.size(); ++i)
            {
                payload[i] = static_cast<std::uint8_t>(i * 131 + (i >> 9));
            }
            const auto shards = encode_shards(config, payload);
            std::vector<std::optional<byte_buffer>> present(shards.begin(), shards.end());
            auto lose = [&](std::uint32_t count)
            {
                auto missing = present;
                for (std::uint32_t i = 0; i < count; ++i)
                {
                    missing[i].reset();
                }
                return missing;
            };
            const auto one = lose(1);
            const auto two = lose(config.parity());
            const auto encode = rate(payload.size(), [&] { sink = sink + encode_shards(config, payload)[k][0]; });
            const auto crc = rate(
                payload.size(),
                [&]
                {
                    for (std::uint32_t i = 0; i < k; ++i)
                    {
                        sink = sink + crc32c(shards[i]);
                    }
                }
            );
            auto decode = [&](const std::vector<std::optional<byte_buffer>>& input)
            { return rate(payload.size(), [&] { sink = sink + decode_shards(config, input, payload.size())[0]; }); };
            const auto verify = decode(present);
            const auto single = decode(one);
            const auto pair = config.parity() == 2 ? decode(two) : 0.0;
            std::vector<byte_buffer> runs(members, byte_buffer(unit));
            const auto admit = rate(
                payload.size(),
                [&]
                {
                    const auto encoded = encode_shards(config, payload);
                    for (std::uint32_t m = 0; m < members; ++m)
                    {
                        sink = sink + crc32c(encoded[m]);
                        std::ranges::copy(encoded[m], runs[m].begin());
                    }
                }
            );
            std::printf(
                "%-8s %7u %8.2f %9.2f %8.2f %8.2f %8.2f %8.1f\n",
                config.name(),
                members,
                encode,
                crc,
                verify,
                single,
                pair,
                static_cast<double>(payload.size()) / (admit * static_cast<double>(1_GiB)) * 1e6
            );
            met = met && (layout != raid_layout::raid6 || encode >= minimum);
        }
    }
    if (!met)
    {
        std::printf("FAIL: RAID6 encode below %.2f GiB/s\n", minimum);
        return 1;
    }
    return 0;
}
