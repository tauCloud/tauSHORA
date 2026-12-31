#include <tau/shora/cache/record_cache.hpp>
#include <tau/shora/fs/shora_fs.hpp>
#include "../tests/support/read_timing.hpp"
#include "v9-scratch.hpp"

#include <iostream>
#include <numeric>
#include <optional>
#include <random>
#include <set>

using namespace tau::shora;
using namespace tau::shora::test;

namespace
{
constexpr std::size_t unit = 1_MiB, default_length = 256_MiB;

void label(byte_buffer& data, std::size_t i, bool marked, bool sparse = false)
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
    for (unsigned j = 0; j < (sparse ? 1U : 16U); ++j)
    {
        data[j * 64_KiB] = static_cast<std::uint8_t>(i + 17ULL * j);
        data[j * 64_KiB + 1] = static_cast<std::uint8_t>(i >> 8);
    }
}

struct member
{
    std::uint64_t cursor = 0, calls = 0, gaps = 0, backwards = 0, bytes = 0, batch = 0;
    std::uint64_t run = 0, longest = 0;

    void record(std::uint64_t at, std::size_t n)
    {
        gaps += calls != 0 && cursor != at;
        backwards += calls != 0 && cursor > at;
        run = (at == cursor ? run : 0) + n;
        longest = std::max(longest, run);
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

v9_rig seed(raid_layout layout, std::size_t length, bool raid6, std::optional<std::size_t> prefix = {})
{
    v9_rig rig({layout, 4});
    {
        array_options opts;
        if (raid6)
        {
            opts.dirty_page_limit = 8192;
        }
        auto a = rig.create(130, 64_KiB, opts);
        a->create_volume("data", 130);
        shora_fs fs(*a, "data", shora_fs::mode::format, 393216, 3);
        const bool grouped = raid6 || prefix.has_value();
        fs.enable_append_batching(true, grouped ? 8_MiB : 0, grouped, prefix.has_value());
        if (prefix && *prefix)
        {
            fs.write(fs.create("prefix").ino, 0, byte_buffer(*prefix, 1));
        }
        const auto ino = fs.create("large").ino;
        byte_buffer data(unit);
        for (std::size_t i = 0; i < length / unit; ++i)
        {
            // Keep the long image sparse. Bound the simulated members'
            // volatile write caches as well as the durable page count.
            label(data, i, raid6, length > 512_MiB);
            fs.write(ino, i * unit, data);
            if (length > 512_MiB && (i + 1) % 128 == 0)
            {
                fs.sync();
            }
        }
        fs.sync();
        a->close();
    }
    return rig;
}

// Keep sixteen pending requests, picking among the oldest 'width' at
// each guard acquisition. Inline queues give submission order. Each
// read_segment waits for its entire batch, including speculative I/O.
void scan_pass(
    const v9_rig& image,
    const char* layout,
    unsigned width,
    unsigned cache,
    unsigned window,
    unsigned mib = 512
)
{
    v9_rig rig(image);
    timing_model model(4, scan_disk());
    std::array<member, 4> lanes{};
    // Count a second read of the same shard even on the other copy.
    const auto pairs = image.metadata.config.layout == raid_layout::raid10 ? 2U : 4U;
    std::array<std::set<std::uint64_t>, 4> fetched;
    std::uint64_t repeated = 0;
    unsigned batches = 0;
    unsigned segments = 0;
    unsigned full = 0;
    unsigned mask = 0;
    const auto finish = [&]
    {
        if (mask)
        {
            ++batches;
            full += mask == 15;
            mask = 0;
            model.sync();
        }
    };
    array_options opts;
    opts.stripe_cache_bytes = cache * unit;
    opts.readahead_window = window * unit;
    opts.retain_single_shards = true;
    opts.io = std::make_shared<io::engine>(io::backend::inline_only);
    opts.test_hook = [&](std::string_view point, auto)
    {
        if (point == "read.issued")
        {
            ++segments;
            finish();
        }
        return false;
    };
    std::array<std::shared_ptr<native_io_counts>, 4> counts;
    for (unsigned m = 0; m < 4; ++m)
    {
        counts[m] = std::make_shared<native_io_counts>();
        rig.devices[m] = std::make_shared<counted_zoned_device>(rig.devices[m], counts[m]);
    }
    auto array = rig.open(true, opts);
    shora_fs fs(*array, "data", shora_fs::mode::mount);
    fs.configure_cache(16_MiB, true);
    const auto ino = require_value(fs.lookup("large"), errc::corrupt, "missing file").ino;
    for (unsigned m = 0; m < 4; ++m)
    {
        counts[m]->trace_read = [&, m](auto at, auto n)
        {
            for (std::size_t i = 0; i < n; i += 64_KiB)
            {
                if (!fetched[m % pairs].insert(at + i).second)
                {
                    repeated += 64_KiB;
                }
            }
            mask |= 1U << m;
            lanes[m].record(at, n);
            model.issue(m, timing_model::command::read, timing_model::region::data, at, n);
        };
    }
    std::mt19937 rng(620); // NOLINT(bugprone-random-generator-seed) Same guard order as the stage test.
    std::vector<unsigned> queue(16);
    std::iota(queue.begin(), queue.end(), 0U);
    byte_buffer expected(unit);
    std::uint64_t peak = 0;
    for (unsigned next = 16; !queue.empty(); ++next)
    {
        const auto pos =
            queue.begin() + static_cast<std::ptrdiff_t>(rng() % std::min<std::size_t>(width, queue.size()));
        const auto i = *pos;
        queue.erase(pos);
        if (next < mib)
        {
            queue.push_back(next);
        }
        label(expected, i, false, mib > 512);
        check(fs.read(ino, i * unit, unit) == expected, "scan data mismatch");
        fs.touch_access(ino);
        peak = std::max(peak, array->read_stats().cached_bytes);
    }
    finish();
    const auto totals = model.totals();
    std::uint64_t gaps = 0;
    std::uint64_t backwards = 0;
    for (const auto& m : lanes)
    {
        gaps += m.gaps;
        backwards += m.backwards;
    }
    std::cout << layout << ',' << width << ',' << cache << ',' << window << ',' << totals.reads << ','
              << totals.read_bytes / 1_KiB << ',' << gaps << ',' << backwards << ',' << batches << ',' << full << ','
              << peak / 1_KiB << ',' << model.now() << ',' << mib << ','
              << std::ranges::max(lanes, {}, &member::longest).longest / 1_KiB << ','
              << model.now() + batches * turn_ns;
    for (const auto& d : model.counters())
    {
        std::cout << ',' << d.reads << ',' << d.read_bytes / 1_KiB << ',' << model.now() - d.busy_ns;
    }
    std::cout << ',' << segments << ',' << array->read_stats().prefetched << ',' << repeated / 1_KiB;
    std::cout << '\n' << std::flush;
}

void scan_sweep(std::string_view mode)
{
    std::cout << "layout,width,cache_mib,window_mib,commands,kib,gaps,backwards,batches,full,peak_kib,ns,mib,longest_"
                 "kib,fit_ns";
    for (unsigned i = 0; i < 4; ++i)
    {
        std::cout << ",commands" << i << ",kib" << i << ",idle_ns" << i;
    }
    std::cout << ",segments,prefetched,repeated_kib\n";
    if (mode == "--shifted-long")
    {
        const auto image = seed(raid_layout::raid10, 32_GiB, false, 196_KiB);
        for (auto width : {4U, 1U})
        {
            scan_pass(image, "raid10+196", width, 64, 8, 32768);
        }
        return;
    }
    if (mode == "--shifted")
    {
        for (auto prefix : {0_KiB, 4_KiB, 64_KiB, 68_KiB, 196_KiB})
        {
            const auto image = seed(raid_layout::raid10, 512_MiB, false, prefix);
            const auto name = "raid10+" + std::to_string(prefix / 1_KiB);
            for (auto width : {1U, 4U, 16U})
            {
                scan_pass(image, name.c_str(), width, 64, 8);
            }
        }
        return;
    }
    if (mode == "--long")
    {
        const auto image = seed(raid_layout::raid10, 32_GiB, false);
        scan_pass(image, "raid10", 4, 64, 8, 32768);
        for (auto cache : {64U, 128U, 256U})
        {
            scan_pass(image, "raid10", 4, cache, std::min(64U, cache / 2), 32768);
        }
        return;
    }
    for (const auto& [layout, name] :
         {std::pair{raid_layout::raid10, "raid10"},
          {raid_layout::raid5, "raid5"},
          {raid_layout::raid6, "raid6"},
          {raid_layout::stripe, "raid0"}})
    {
        const auto image = seed(layout, 512_MiB, false);
        for (auto width : {1U, 4U, 16U})
        {
            scan_pass(image, name, width, 64, 8);
            if (mode == "--sweep" && layout == raid_layout::raid10)
            {
                for (auto cache : {64U, 128U, 256U})
                {
                    for (auto window : {4U, 8U, 16U, 32U, 64U})
                    {
                        if (window <= cache / 2 && (cache != 64 || window != 8))
                        {
                            scan_pass(image, name, width, cache, window);
                        }
                    }
                }
            }
        }
    }
}
} // namespace

int main(int argc, char** argv)
try
{
    const std::string_view mode = argc == 2 ? argv[1] : "";
    if (mode == "--scan" || mode == "--sweep" || mode == "--long" || mode == "--shifted" || mode == "--shifted-long")
    {
        scan_sweep(mode);
        return 0;
    }
    const bool raid6 = mode == "--raid6";
    require(argc == 1 || raid6, errc::invalid, "expected [--raid6|--scan|--sweep|--long|--shifted|--shifted-long]");
    const auto rig = seed(raid6 ? raid_layout::raid6 : raid_layout::raid10, raid6 ? 128_MiB : default_length, raid6);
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
