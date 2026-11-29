#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

namespace tau::shora::test
{
void raid_tests()
{
    std::mt19937 rng(1537); // NOLINT(bugprone-random-generator-seed): fixed seeds reproduce failures
    for (raid_config config : {raid_config{raid_layout::stripe, 1}, {raid_layout::stripe, 4}, {raid_layout::raid10, 4}})
    {
        byte_buffer bytes(1027);
        for (auto& byte : bytes)
        {
            byte = static_cast<std::uint8_t>(rng());
        }
        auto encoded = encode_shards(config, bytes);
        for (unsigned mask = 0; mask < (1U << config.members); ++mask)
        {
            std::vector<std::optional<byte_buffer>> shards(encoded.begin(), encoded.end());
            for (unsigned i = 0; i < config.members; ++i)
            {
                if (mask & (1U << i))
                {
                    shards[i].reset();
                }
            }
            const bool sufficient = config.layout == raid_layout::raid10 ? (mask & (mask >> 2)) == 0 : mask == 0;
            if (sufficient)
            {
                check(decode_shards(config, shards, bytes.size()) == bytes, "stripe or mirror-pair reconstruction");
            }
            else
            {
                rejects([&] { decode_shards(config, shards, bytes.size()); });
            }
        }
        if (config.layout == raid_layout::raid10)
        {
            std::vector<std::optional<byte_buffer>> shards(encoded.begin(), encoded.end());
            (*shards[2])[0] ^= 1;
            rejects([&] { decode_shards(config, shards, bytes.size()); });
        }
    }
    for (std::size_t size : {512U, 8192U})
    {
        test_rig rig({raid_layout::raid10, 4});
        byte_buffer payload(size);
        for (auto& byte : payload)
        {
            byte = static_cast<std::uint8_t>(rng());
        }
        {
            auto store = rig.create();
            store.commit(payload);
        }
        rig.restart({0, 3});
        check(
            checkpoint_store::assemble(rig.devices, false).payload() == payload,
            "RAID10 checkpoint survives one loss in each pair"
        );
        rig.restart({1, 3});
        rejects([&] { checkpoint_store::assemble(rig.devices, false); });
    }
    for (auto layout : {raid_layout::mirror, raid_layout::raid5, raid_layout::raid6})
    {
        for (std::uint32_t n = layout == raid_layout::mirror  ? 2
                               : layout == raid_layout::raid5 ? 3
                                                              : 4;
             n <= (layout == raid_layout::mirror ? 2U : 8U);
             ++n)
        {
            raid_config config{layout, n};
            byte_buffer payload(1027);
            for (auto& b : payload)
            {
                b = static_cast<std::uint8_t>(rng());
            }
            auto encoded = encode_shards(config, payload);
            for (std::uint32_t a = 0; a < n; ++a)
            {
                for (std::uint32_t b = a; b < n; ++b)
                {
                    if (a != b && config.parity() < 2)
                    {
                        continue;
                    }
                    std::vector<std::optional<byte_buffer>> shards;
                    shards.reserve(encoded.size());
                    for (auto& shard : encoded)
                    {
                        shards.emplace_back(shard);
                    }
                    shards[a].reset();
                    shards[b].reset();
                    check(decode_shards(config, shards, payload.size()) == payload, "erasure reconstruction");
                }
            }
            std::vector<std::optional<byte_buffer>> bad;
            bad.reserve(encoded.size());
            for (auto& shard : encoded)
            {
                bad.emplace_back(shard);
            }
            (*bad[0])[0] ^= 1;
            rejects([&] { decode_shards(config, bad, payload.size()); });
            for (std::uint32_t i = 0; i <= config.parity(); ++i)
            {
                bad[i].reset();
            }
            rejects([&] { decode_shards(config, bad, payload.size()); });
        }
    }
}
} // namespace tau::shora::test
