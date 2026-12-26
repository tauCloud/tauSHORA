#include "../support/cases.hpp"
#include "../support/v9.hpp"

namespace tau::shora::test
{
// Keep the aggregate limit after adding an index, extending the last arena
// and rebuilding all overlays from the HDD journal in a new process.
void native_v9_overlay_tests()
{
    v9_rig rig({raid_layout::raid10, 4}, 8, 256_MiB, {4096, 64, 64, 0, 0});
    array_options options;
    options.journal_bytes = 4_MiB;
    auto array = rig.create(4, 4096, options);
    array->create_volume("v", 4);
    auto lease = array->acquire_volume("v");
    constexpr auto keys = 1ULL << 18;
    std::vector<paged_index::index_change> batch;
    batch.reserve(3000);
    for (std::uint64_t i = 0; i < 3000; ++i)
    {
        batch.push_back({i * 64, paged_index::index_payload{41}});
    }
    array->create_index("v", "map0", keys, 4096, lease);
    array->index_apply("v", "map0", batch, byte_buffer{8}, lease);
    for (int i = 1; i < 6; ++i)
    {
        array->create_index("v", "map" + std::to_string(i), keys, 4096, lease);
    }
    array->grow_index("v", "map5", 2 * keys, 8192, lease);
    auto check_limits = [&]
    {
        check(array->index_context("map0") == byte_buffer{8}, "v9 quota change preserves existing context");
        check(array->index_stats("map0").entries == batch.size(), "v9 quota change keeps all committed entries");
        for (const auto* id : {"map1", "map5"})
        {
            // Each batch fits an independent 4,096-page budget but exceeds
            // a sixth of 16,384 even before charging the checksum tree.
            rejects([&] { array->index_apply("v", id, batch, byte_buffer{2}, lease); });
            check(!array->index_get(id, 64) && array->index_context(id).empty(), "oversized batch leaves no change");
        }
    };
    check_limits();
    array->index_apply("v", "map3", std::span(batch).first(32), byte_buffer{9}, lease);
    array->flush();
    v9_rig cut(rig);
    lease.reset();
    array.reset();
    array = cut.open();
    lease = array->acquire_volume("v");
    check_limits();
    check(
        array->index_context("map3") == byte_buffer{9} && array->index_stats("map3").entries == 32,
        "v9 partitioned overlay survives journal replay"
    );
}
} // namespace tau::shora::test
