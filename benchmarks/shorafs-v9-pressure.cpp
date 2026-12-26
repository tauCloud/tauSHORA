// Fixed-work pressure trace on sparse, in-memory v9 members. Wall times
// describe this process only. Scratch devices have no modeled service time.
#include <tau/shora/fs/shora_fs.hpp>
#include "../tests/support/v9.hpp"

#include <chrono>
#include <iomanip>
#include <random>

namespace
{
using namespace tau::shora;
using namespace tau::shora::test;
using timer = std::chrono::steady_clock;
constexpr unsigned zones = 40, rounds = 6, calls = 1024, group = 8;
static_assert(calls % group == 0);
constexpr physical_geometry geometry{4096, 32, 32, 0, 0};
constexpr auto page = 4_KiB;

// Bounded scratch storage. Avoid an ever-growing list of unflushed
// simulated writes. Neither scratch participates in recovery.
class scratch final : public storage_device
{
    v9_media image_;

public:
    explicit scratch(const char* name)
        : image_(name, 1_MiB)
    {
    }

    const std::string& identity() const override
    {
        return image_.identity;
    }

    std::uint64_t size() const override
    {
        return image_.bytes;
    }

    byte_buffer read(std::uint64_t offset, std::size_t length) const override
    {
        return image_.read(offset, length);
    }

    void write(std::uint64_t offset, std::span<const std::uint8_t> data) override
    {
        image_.overwrite(offset, data);
    }

    void flush() override
    {
    }
};

struct timing
{
    std::vector<double> us;

    void measure(auto op)
    {
        const auto start = timer::now();
        op();
        us.push_back(std::chrono::duration<double, std::micro>(timer::now() - start).count());
    }

    void emit()
    {
        std::ranges::sort(us);
        std::cout << ',' << us.size() << ',' << us.at((us.size() * 99 + 99) / 100 - 1) << ',' << us.back() << ','
                  << std::ranges::count_if(us, [](double v) { return v >= 1e6; });
    }
};

array_options cold()
{
    array_options options;
    options.stripe_cache_bytes = 0;
    return options;
}

void verify(const v9_rig& live, const byte_buffer& expected)
{
    auto cut = live.fork(power_cut_policy::drop_all);
    auto array = cut.open(false, cold());
    shora_fs fs(*array, "vol", shora_fs::mode::check);
    fs.configure_cache(0);
    const auto file = require_value(fs.lookup("dense"), errc::corrupt, "missing recovered file");
    check(
        fs.format_version() == 3 && file.size == expected.size() && file.allocated == expected.size(),
        "lost file metadata"
    );
    for (std::size_t off = 0; off < expected.size(); off += 1_MiB)
    {
        auto n = std::min<std::size_t>(1_MiB, expected.size() - off);
        check(
            std::ranges::equal(fs.read(file.ino, off, n), std::span(expected).subspan(off, n)),
            "cacheless replay mismatch"
        );
    }
}

// An update has a unique sequence stamp, including when two consecutive
// positions coincide. The initial file uses distinct page numbers.
void stamp(std::span<std::uint8_t> bytes, std::uint32_t tag)
{
    for (auto& b : bytes)
    {
        tag = tag * 1664525U + 1013904223U;
        b = static_cast<std::uint8_t>(tag >> 24);
    }
}

void run(raid_config config, bool stage, bool split)
{
    v9_rig rig(config, zones + 4, 128_MiB, geometry);
    auto options = cold();
    if (stage)
    {
        options.stripe_stage = std::make_shared<scratch>("raid-stage");
    }
    auto array = rig.create(zones, 64_KiB, options);
    array->create_volume("vol", zones);
    shora_fs fs(*array, "vol", shora_fs::mode::format, 1024, 3);
    fs.configure_cache(0);
    fs.enable_append_batching(true);
    if (stage)
    {
        fs.enable_staging(std::make_shared<scratch>("file-stage"));
    }
    if (split)
    {
        fs.configure_split_cache(64_KiB);
    }
    const auto ino = fs.create("dense").ino;
    const auto capacity = fs.stats().capacity;
    byte_buffer expected(capacity * 95 / 100);
    check(expected.size() % page == 0 && expected.size() * 100 == capacity * 95, "unexpected geometry");
    const auto pages = expected.size() / page;
    for (std::size_t i = 0; i < pages; ++i)
    {
        stamp(std::span(expected).subspan(i * page, page), static_cast<std::uint32_t>(i));
    }
    for (std::size_t off = 0; off < expected.size(); off += 1_MiB)
    {
        fs.write(ino, off, std::span(expected).subspan(off, std::min<std::size_t>(1_MiB, expected.size() - off)));
    }
    fs.sync();
    check(fs.stats().live == expected.size(), "prefill not at 95 percent");
    std::mt19937 rng(987654); // NOLINT(bugprone-random-generator-seed) Same trace across modes.
    for (unsigned round = 1; round <= rounds; ++round)
    {
        const auto gc = fs.work_counters();
        const auto cache = fs.staging_stats();
        const auto tree = fs.tree_stats();
        const auto stripe = array->concurrency_stats();
        timing writes;
        timing syncs;
        timing maintenance;
        timing batches;
        const auto begin = timer::now();
        for (unsigned block = 0; block < calls; block += group)
        {
            batches.measure(
                [&]
                {
                    for (unsigned i = block; i < block + group; ++i)
                    {
                        // Three hot-set requests followed by one whole-file request.
                        const auto pos = rng() % (i % 4 == 3 ? pages : pages / 8) * page;
                        auto data = std::span(expected).subspan(pos, page);
                        stamp(
                            data,
                            static_cast<std::uint32_t>(pages + static_cast<std::size_t>(round - 1) * calls + i)
                        );
                        writes.measure([&] { fs.write(ino, pos, data); });
                    }
                    maintenance.measure([&] { fs.maintain(); });
                    syncs.measure([&] { fs.sync(); });
                }
            );
            check(!fs.staging_stats().dirty, "dirty file stage after sync");
        }
        const auto seconds = std::chrono::duration<double>(timer::now() - begin).count();
        const auto g = fs.stats();
        const auto c = fs.staging_stats();
        const auto t = fs.tree_stats();
        const auto s = array->concurrency_stats();
        check(g.live == expected.size() && g.capacity == capacity && !g.refused, "allocation drift or refused request");
        check(g.resets > gc.resets && g.relocated > gc.relocated, "window missed GC");
        check(
            !c.failures && !s.stripe_stage_errors && !s.stripe_stage_corrupt && !t.split_cache_rejects,
            "cache error"
        );
        check(c.staged - cache.staged == (stage ? calls * page : 0), "unexpected staged bytes");
        check(c.drained + c.replaced == c.staged, "incomplete writeback");
        check((s.stripe_stage_writes > stripe.stripe_stage_writes) == stage, "unexpected RAID stage activity");
        check((t.split_cache_hits > tree.split_cache_hits) == split, "unexpected split hint activity");
        verify(rig, expected);
        std::cout << config.name() << ',' << stage << ',' << split << ',' << round << ',' << g.capacity << ',' << g.live
                  << ',' << seconds << ',' << calls * page / seconds / 1_MiB;
        writes.emit();
        syncs.emit();
        maintenance.emit();
        batches.emit();
        std::cout << ',' << g.resets - gc.resets << ',' << g.relocated - gc.relocated << ','
                  << g.blocking_gc - gc.blocking_gc << ',' << c.staged - cache.staged << ','
                  << c.drained - cache.drained << ',' << c.replaced - cache.replaced << ','
                  << c.packed_runs - cache.packed_runs << ',' << s.stripe_stage_writes - stripe.stripe_stage_writes
                  << ',' << t.split_cache_hits - tree.split_cache_hits << ','
                  << t.split_cache_misses - tree.split_cache_misses << ',' << t.payload_read - tree.payload_read << ','
                  << expected.size() << '\n'
                  << std::flush;
    }
}
} // namespace

int main()
{
    std::cout << std::setprecision(10)
              << "layout,stage,split,window,capacity,live,seconds,host_MiB_s,"
                 "writes,write_p99_us,write_max_us,write_ge_1s,syncs,sync_p99_us,sync_max_us,sync_ge_1s,"
                 "maintenance,maint_p99_us,maint_max_us,maint_ge_1s,batches,batch_p99_us,batch_max_us,batch_ge_1s,"
                 "resets,relocated_bytes,blocking_gc,staged_bytes,"
                 "drained_bytes,replaced_bytes,packed_runs,stripe_stage_writes,split_hits,split_misses,payload_read_"
                 "bytes,replayed_bytes\n";
    for (const auto layout : {raid_layout::stripe, raid_layout::raid10, raid_layout::raid5, raid_layout::raid6})
    {
        run({layout, 4}, false, false);
        run({layout, 4}, false, true);
        run({layout, 4}, true, false);
        run({layout, 4}, true, true);
    }
}
