#include <tau/shora/cache/record_cache.hpp>
#include <tau/shora/fs/shora_fs.hpp>
#include "v9-scratch.hpp"

#include <iostream>
#include <numeric>
#include <random>

using namespace tau::shora;
using namespace tau::shora::test;

namespace
{
constexpr std::size_t unit = 1_MiB, default_length = 256_MiB;

void label(byte_buffer& data, std::size_t i, bool marked)
{
    if (marked)
    {
        for (unsigned j = 0; j < 256; ++j)
        {
            data[j * 4_KiB] = static_cast<std::uint8_t>(i + 1);
            data[j * 4_KiB + 1] = static_cast<std::uint8_t>(j);
        }
        return;
    }
    for (unsigned j = 0; j < 16; ++j)
    {
        data[j * 64_KiB] = static_cast<std::uint8_t>(i + 17ULL * j);
    }
}

struct member
{
    std::uint64_t cursor = 0, calls = 0, gaps = 0, backwards = 0, bytes = 0, batch = 0;

    void record(std::uint64_t at, std::size_t n)
    {
        gaps += calls != 0 && cursor != at;
        backwards += calls != 0 && cursor > at;
        cursor = at + n;
        ++calls;
        batch += n;
        bytes += n;
    }
};

void read_pass(
    const v9_rig& image,
    const std::string& name,
    unsigned seed,
    std::size_t request = unit,
    const std::shared_ptr<storage_device>& clean = {},
    bool join = false
)
{
    const auto length = clean ? 128_MiB : default_length;
    std::array<member, 4> lanes{};
    v9_rig rig(image);
    for (std::size_t i = 0; i < 4; ++i)
    {
        auto counts = std::make_shared<native_io_counts>();
        counts->trace_read = [&lanes, i](std::uint64_t at, std::size_t n) { lanes[i].record(at, n); };
        rig.devices[i] = std::make_shared<counted_zoned_device>(rig.devices[i], counts);
    }
    array_options opts;
    opts.index_cache_pages = clean ? 65536 : 16384;
    opts.index_cache_id = "fs/data";
    opts.io = std::make_shared<io::engine>(io::backend::threads);
    if (clean)
    {
        opts.stripe_stage = std::make_shared<v9_scratch>("stripe", 512_MiB);
        opts.join_raid6_reads = join;
    }
    auto a = rig.open(true, opts);
    shora_fs fs(*a, "data", shora_fs::mode::mount);
    if (clean)
    {
        auto tier = record_cache::open(clean);
        tier->enable_random_fills();
        fs.configure_cache(16_MiB, true, tier, true);
        fs.configure_split_cache(64_MiB);
        fs.enable_append_batching(true, 8_MiB, true);
        fs.enable_staging(std::make_shared<v9_scratch>("stage", 512_MiB), true);
    }
    else
    {
        fs.configure_cache(16_MiB, true);
        fs.enable_append_batching(true);
    }
    const auto ino = require_value(fs.lookup("large"), errc::corrupt, "missing file").ino;
    lanes = {};
    const auto before = a->read_stats();
    std::mt19937 rng(seed);
    std::vector<std::size_t> order(length / request);
    std::iota(order.begin(), order.end(), 0);
    if (name == "reverse")
    {
        std::ranges::reverse(order);
    }
    else if (name == "swap" || name == "rare")
    {
        for (std::size_t i = 0; i < order.size(); i += name == "swap" ? 2 : 16)
        {
            std::swap(order[i], order[i + 1]);
        }
    }
    else if (name == "paired")
    {
        for (std::size_t i = 0; i < order.size(); ++i)
        {
            order[i] = i / 2 + i % 2 * (order.size() / 2);
        }
    }
    else if (name == "late")
    {
        for (std::size_t i = 0; i < order.size(); i += 16)
        {
            std::rotate(order.begin() + i, order.begin() + i + 1, order.begin() + i + 16);
        }
    }
    else if (name != "ordered")
    {
        const auto skew = name == "shuffle4" ? 4U : name == "shuffle16" ? 16U : order.size();
        for (std::size_t i = 0; i < order.size(); i += skew)
        {
            std::shuffle(order.begin() + i, order.begin() + i + skew, rng);
        }
    }
    if (request == 4_KiB)
    {
        order.resize(4096);
    }
    byte_buffer expected(unit);
    std::uint64_t hints = 0;
    std::uint64_t peak = 0;
    std::uint64_t consumed = 0;
    std::uint64_t extra = 0;
    std::uint64_t serial = 0;
    std::uint64_t all = 0;
    std::uint64_t none = 0;
    for (auto i : order)
    {
        const auto offset = i * request;
        label(expected, offset / unit, clean != nullptr);
        if (request == 4_KiB)
        {
            if (auto hint = fs.prepare_read_hint(ino, offset, request))
            {
                ++hints;
                hint();
            }
        }
        auto bytes = fs.read(ino, offset, request);
        fs.touch_access(ino);
        require(
            std::ranges::equal(bytes, std::span(expected).subspan(offset % unit, request)),
            errc::corrupt,
            "data mismatch"
        );
        const auto active = std::ranges::count_if(lanes, [](const auto& m) { return m.batch != 0; });
        all += active == 4;
        none += active == 0;
        const auto busiest = std::ranges::max(lanes, {}, &member::batch).batch;
        serial += busiest;
        if (clean)
        {
            peak = std::max(peak, busiest);
            consumed += request;
            const auto issued = lanes[0].bytes + lanes[1].bytes;
            if (issued > consumed)
            {
                extra = std::max(extra, issued - consumed);
            }
        }
        for (auto& m : lanes)
        {
            m.batch = 0;
        }
    }
    const auto now = a->read_stats();
    std::uint64_t gaps = 0;
    std::uint64_t backwards = 0;
    std::uint64_t calls = 0;
    for (const auto& m : lanes)
    {
        calls += m.calls;
        gaps += m.gaps;
        backwards += m.backwards;
    }
    require(calls == now.member_reads - before.member_reads, errc::corrupt, "member trace mismatch");
    if (clean)
    {
        const auto tier = fs.tier_stats();
        check(!tier.errors && !tier.corrupt && !tier.hits && !now.degraded && !now.retries, "unexpected cold path");
        check(now.cached_bytes <= opts.stripe_cache_bytes && !lanes[2].bytes && !lanes[3].bytes, "RAID6 read bounds");
        std::cout << join << ',' << order.size() << ',' << hints << ',' << now.cache_hits - before.cache_hits << ','
                  << tier.writes << ',' << fs.tree_stats().payload_read << ',' << peak / 1_KiB << ',' << extra / 1_KiB
                  << ',';
    }
    std::cout << name << ',' << seed << ',' << request / 1_KiB << ',' << length / 1_KiB << ','
              << now.member_reads - before.member_reads << ',' << now.prefetched - before.prefetched << ',' << gaps
              << ',' << backwards << ',' << all << ',' << none << ',' << serial / 1_KiB;
    for (const auto& m : lanes)
    {
        std::cout << ',' << m.bytes / 1_KiB;
    }
    std::cout << '\n' << std::flush;
}
} // namespace

int main(int argc, char** argv)
try
{
    const bool raid6 = argc == 2 && std::string_view(argv[1]) == "--raid6";
    require(argc == 1 || raid6, errc::invalid, "expected [--raid6]");
    const auto length = raid6 ? 128_MiB : default_length;
    v9_rig rig({raid6 ? raid_layout::raid6 : raid_layout::raid10, 4});
    {
        array_options opts;
        if (raid6)
        {
            opts.dirty_page_limit = 8192;
        }
        auto a = rig.create(130, 64_KiB, opts);
        a->create_volume("data", 130);
        shora_fs fs(*a, "data", shora_fs::mode::format, 393216, 3);
        fs.enable_append_batching(true, raid6 ? 8_MiB : 0, raid6);
        const auto ino = fs.create("large").ino;
        byte_buffer data(unit);
        for (std::size_t i = 0; i < length / unit; ++i)
        {
            label(data, i, raid6);
            fs.write(ino, i * unit, data);
        }
        fs.sync();
        a->close();
    }
    if (raid6)
    {
        std::cout << "join,requests,hints,cache_hits,tier_fills,fs_bytes,peak_member_kib,peak_extra_kib,";
    }
    std::cout << "order,seed,request_kib,length_kib,commands,prefetched,gaps,backwards,all,none,busy_kib,m0_kib,m1_kib,"
                 "m2_kib,m3_kib\n";
    if (raid6)
    {
        auto clean = std::make_shared<v9_scratch>("clean", 6_GiB);
        record_cache::create_empty(clean, 6_GiB / record_cache::slot_size - 1);
        const auto pair = [&](const char* name, unsigned seed, std::size_t size)
        {
            for (bool join : {false, true})
            {
                read_pass(rig, name, seed, size, clean, join);
            }
        };
        for (const auto* name : {"ordered", "paired", "rare", "late", "swap", "reverse"})
        {
            pair(name, 47011, unit);
        }
        for (unsigned seed = 47011; seed <= 47020; ++seed)
        {
            for (const auto* name : {"shuffle4", "shuffle16", "random"})
            {
                pair(name, seed, unit);
            }
        }
        for (const auto* name : {"ordered", "shuffle4", "random"})
        {
            pair(name, 47011, 128_KiB);
        }
        pair("random", 47011, 4_KiB);
        return 0;
    }
    for (const auto* name : {"ordered", "paired", "rare", "late", "swap", "shuffle4", "shuffle16", "reverse", "random"})
    {
        read_pass(rig, name, 47011);
    }
    read_pass(rig, "shuffle4", 47011, 128_KiB);
    for (unsigned seed = 47012; seed <= 47020; ++seed)
    {
        read_pass(rig, "shuffle4", seed);
        read_pass(rig, "shuffle16", seed);
        read_pass(rig, "random", seed);
    }
}
catch (const std::exception& e)
{
    std::cerr << e.what() << '\n';
    return 1;
}
