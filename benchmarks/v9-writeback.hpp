#pragma once
#include <tau/shora/fs/shora_fs.hpp>
#include "v9-scratch.hpp"

namespace tau::shora::test::writeback
{
inline constexpr auto page = 4_KiB;
inline constexpr auto volume = "v";
inline constexpr auto index_id = "fs/v";

struct sample
{
    shora_fs::staging_statistics stage;
    shora_fs::tree_statistics tree;
    shora_fs::statistics work;
    stripe_concurrency_stats raid;
    std::uint64_t reads = 0, bytes = 0, writes = 0, meta_reads = 0, meta_bytes = 0, meta_writes = 0;

    sample(const shora_fs& fs, const stripe_array& array, const v9_rig& rig)
        : stage(fs.staging_stats())
        , tree(fs.tree_stats())
        , work(fs.work_counters())
        , raid(array.concurrency_stats())
    {
        const std::scoped_lock lock(rig.metadata.scheduler->mutex);
        for (std::size_t i = 0; i < rig.simulated.size(); ++i)
        {
            const auto& data = rig.simulated[i]->data;
            const auto& meta = *rig.metadata.simulated[i];
            reads += data.reads;
            bytes += data.read_bytes;
            writes += data.write_bytes;
            meta_reads += meta.reads;
            meta_bytes += meta.read_bytes;
            meta_writes += meta.write_bytes;
        }
    }
};

// Keep the large initial file sparse. Give every timed overwrite its own
// serial. Retrying a refused request uses that same serial.
inline void stamp(std::span<std::uint8_t> bytes, std::uint32_t serial)
{
    std::ranges::fill(bytes, static_cast<std::uint8_t>(serial % 255 + 1));
    for (unsigned i = 0; i < 4; ++i)
    {
        bytes[i] = static_cast<std::uint8_t>(serial >> (i * 8));
    }
}

inline void verify(v9_rig cut, std::uint64_t length, const std::vector<std::uint64_t>& trace, unsigned pages)
{
    array_options options;
    options.stripe_cache_bytes = 0;
    auto array = cut.open(false, options);
    shora_fs fs(*array, volume, shora_fs::mode::check);
    fs.configure_cache(0);
    const auto file = require_value(fs.lookup("large"), errc::corrupt, "missing recovered file");
    check(file.size == length && file.allocated == length && fs.format_version() == 3, "recovered file mismatch");
    check(array->index_stats(index_id).total_pages == pages, "recovered metadata arena mismatch");
    std::map<std::uint64_t, std::uint32_t> latest;
    std::uint32_t serial = 0;
    for (auto pos : trace)
    {
        latest[pos * page] = ++serial;
    }
    byte_buffer expected(1_MiB);
    auto it = latest.begin();
    for (std::uint64_t offset = 0; offset < length; offset += expected.size())
    {
        std::ranges::fill(expected, 0);
        for (; it != latest.end() && it->first < offset + expected.size(); ++it)
        {
            stamp(std::span(expected).subspan(it->first - offset, page), it->second);
        }
        check(fs.read(file.ino, offset, expected.size()) == expected, "cacheless readback mismatch");
    }
    check(it == latest.end(), "overwrite beyond EOF");
}
} // namespace tau::shora::test::writeback
