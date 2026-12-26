// Fixed-count, single-caller demand reads on the production Format 3
// path. No FUSE dispatch, timing model, warmup exclusion or QD inference.
#include <tau/shora/cache/record_cache.hpp>
#include <tau/shora/io/engine.hpp>
#include "v9-writeback.hpp"

#include <iostream>
#include <map>
#include <random>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace
{
using namespace tau::shora;
using namespace tau::shora::test;
using namespace tau::shora::test::writeback;
using trace = std::vector<std::uint64_t>;
constexpr auto length = 2_GiB;
constexpr unsigned calls = 8192;
constexpr unsigned arena = 32768;

struct policy
{
    const char* name{};
    bool stripe{}, tier{}, first{}, recent{};
    std::size_t ram = 16_MiB;
};

trace generate(unsigned seed)
{
    std::mt19937 rng(seed); // NOLINT(bugprone-random-generator-seed) Reproducible trace.
    std::vector<bool> used(length / page);
    trace out;
    while (out.size() < calls)
    {
        auto pos = rng() % used.size();
        if (!used[pos])
        {
            used[pos] = true;
            out.push_back(pos);
        }
    }
    return out;
}

v9_rig initial()
{
    v9_rig rig({raid_layout::raid10, 4}, 44);
    auto a = rig.create(40);
    a->create_volume(volume, 40);
    shora_fs fs(*a, volume, shora_fs::mode::format, arena, 3);
    fs.enable_append_batching(true);
    auto ino = fs.create("large").ino;
    const byte_buffer zero(1_MiB);
    for (std::uint64_t offset = 0; offset < length; offset += zero.size())
    {
        fs.write(ino, offset, zero);
    }
    fs.sync();
    return rig.fork(power_cut_policy::drop_all);
}

// The recent-write proofs are mount-local. Recreate them by replaying
// writes against a fresh clone. Compare all persisted data pages and
// their physical addresses, excluding timestamp-bearing metadata.
using layout = std::vector<std::shared_ptr<v9_media>>;

void compare(const v9_rig& cut, layout& reference)
{
    if (reference.empty())
    {
        reference = cut.media;
        return;
    }
    for (std::size_t i = 0; i < reference.size(); ++i)
    {
        const auto& actual = cut.media.at(i)->pages;
        const auto& expected = reference[i]->pages;
        check(actual.size() == expected.size(), "different member data lengths");
        for (const auto& [offset, data] : expected)
        {
            check(*actual.at(offset) == *data, "different member contents");
        }
    }
}

struct counters
{
    file_cache::statistics ram;
    file_cache::tier_statistics tier;
    stripe_read_stats raid;
    sample io;

    counters(shora_fs& fs, stripe_array& a, v9_rig& rig)
        : ram(fs.cache_stats())
        , tier(fs.tier_stats())
        , raid(a.read_stats())
        , io(fs, a, rig)
    {
    }
};

void run(
    const v9_rig& source,
    const policy& p,
    const trace& writes,
    const trace& reads,
    layout& reference,
    const char* name,
    bool hints = false,
    bool retain = false
)
{
    v9_rig rig(source);
    array_options options;
    if (hints)
    {
        options.retain_read_hints = retain;
        options.io = std::make_shared<io::engine>(io::backend::threads);
    }
    options.stripe_stage = std::make_shared<v9_scratch>("raid", 512_MiB);
    options.index_cache_pages = 65536;
    options.index_cache_id = index_id;
    options.stripe_cache_bytes = p.stripe ? 64_MiB : 0;
    auto a = rig.open(true, options);
    shora_fs fs(*a, volume, shora_fs::mode::mount);
    fs.configure_split_cache(64_MiB);
    std::shared_ptr<record_cache> tier;
    if (p.tier)
    {
        constexpr auto slots = 384_MiB / record_cache::slot_size - 1;
        tier =
            record_cache::create_empty(std::make_shared<v9_scratch>("clean", record_cache::media_size(slots)), slots);
        if (p.first)
        {
            tier->enable_random_fills();
        }
    }
    fs.configure_cache(p.ram, true, tier, p.recent);
    fs.enable_append_batching(true);
    a->set_index_cache_pages("native/checksums", 8192);
    fs.enable_staging(std::make_shared<v9_scratch>("file", 512_MiB));
    const auto file = fs.lookup("large");
    if (!file)
    {
        throw std::runtime_error("missing seeded file");
    }
    const auto ino = file->ino;
    std::map<std::uint64_t, std::uint32_t> serial;
    byte_buffer data(page);
    std::uint32_t id = 0;
    for (auto pos : writes)
    {
        serial[pos] = ++id;
        stamp(data, id);
        fs.write(ino, pos * page, data);
        // Keep dirty bytes below the earliest adaptive pressure drain.
        // A single 32 MiB burst can otherwise change the physical order.
        if (id % 1024 == 0)
        {
            fs.sync();
        }
    }
    auto cut = rig.fork(power_cut_policy::drop_all);
    compare(cut, reference);
    const auto stage = fs.staging_stats();
    const auto admissions = fs.tier_stats().writes;
    check(stage.staged == calls * page && stage.drained == stage.staged && !stage.failures, "incomplete drain");
    check(
        stage.packed_runs && !stage.paced && !stage.dirty && !a->concurrency_stats().stripe_stage_used_bytes,
        "expected identical clean packs"
    );
    check(p.recent == (admissions > 0), "unexpected write admission");
    const auto overlap = std::ranges::count_if(reads, [&](auto pos) { return serial.contains(pos); });
    // Run on a distinct fork. Do not prime this mount's cache before pass 1.
    verify(std::move(cut), length, writes, arena);
    for (unsigned pass = 1; pass <= 3; ++pass)
    {
        const counters before(fs, *a, rig);
        // Single caller and a fixed mapping. Measure each demand together
        // with its own hint. Cross-check the summed RAID calls against the
        // member adapters below, never equate a shard hit to one saved I/O.
        std::uint64_t plans = 0;
        std::uint64_t hint_calls = 0;
        std::uint64_t own_hits = 0;
        std::uint64_t double_reads = 0;
        std::uint64_t no_io = 0;
        std::uint64_t t1_with_io = 0;
        auto tally = before.raid;
        auto prior_hits = before.tier.eligible_hits;
        for (auto pos : reads)
        {
            if (auto it = serial.find(pos); it != serial.end())
            {
                stamp(data, it->second);
            }
            else
            {
                std::ranges::fill(data, 0);
            }
            auto warmed = tally;
            if (hints)
            {
                if (auto hint = fs.prepare_read_hint(ino, pos * page, page))
                {
                    ++plans;
                    hint();
                    warmed = a->read_stats();
                }
            }
            check(fs.read(ino, pos * page, page) == data, "wrong demand data");
            if (hints)
            {
                const auto demand = a->read_stats();
                const auto served = fs.tier_stats().eligible_hits;
                check(warmed.member_reads - tally.member_reads <= 1, "too many hint reads");
                const bool issued = warmed.member_reads != tally.member_reads;
                check(
                    !issued || demand.cache_hits - warmed.cache_hits == 1,
                    "single demand did not consume point hint"
                );
                hint_calls += issued;
                own_hits += issued ? demand.cache_hits - warmed.cache_hits : 0;
                double_reads += issued && demand.member_reads != warmed.member_reads;
                no_io += demand.member_reads == tally.member_reads;
                t1_with_io += (served != prior_hits) && (demand.member_reads != tally.member_reads);
                tally = demand;
                prior_hits = served;
            }
        }
        const counters after(fs, *a, rig);
        const auto hits = after.ram.hits - before.ram.hits;
        const auto misses = after.ram.misses - before.ram.misses;
        const auto eligible = after.tier.eligible - before.tier.eligible;
        const auto served = after.tier.eligible_hits - before.tier.eligible_hits;
        const auto members = after.io.reads - before.io.reads;
        const auto bytes = after.io.bytes - before.io.bytes;
        check(hits + misses == calls && eligible == (p.tier ? misses : 0), "RAM or tier demand accounting");
        check(
            !after.tier.errors && !after.tier.corrupt && served == after.tier.hits - before.tier.hits,
            "tier hit error"
        );
        check(after.raid.member_reads - before.raid.member_reads == members, "member read disagreement");
        check(
            after.io.writes == before.io.writes && after.io.meta_writes == before.io.meta_writes,
            "read issued write"
        );
        if (hints)
        {
            check(
                hint_calls == own_hits && hint_calls == after.raid.prefetched - before.raid.prefetched && !double_reads
                    && !t1_with_io,
                "unexpected hint or tier I/O"
            );
            std::cout << plans << ',' << hint_calls << ',' << own_hits << ','
                      << after.raid.cache_hits - before.raid.cache_hits - own_hits << ',' << double_reads << ','
                      << no_io << ',' << t1_with_io << ',';
        }
        std::cout << p.name << ',' << name << ',' << pass << ',' << calls << ',' << overlap << ','
                  << (pass == 1 ? stage.packed_runs : 0) << ',' << (pass == 1 ? admissions : 0) << ',' << hits << ','
                  << eligible << ',' << served << ',' << after.tier.misses - before.tier.misses << ','
                  << after.tier.writes - before.tier.writes << ',' << after.raid.cache_hits - before.raid.cache_hits
                  << ',' << after.raid.prefetched - before.raid.prefetched << ','
                  << after.io.tree.payload_read - before.io.tree.payload_read << ',' << members << ',' << bytes << ','
                  << after.io.meta_reads - before.io.meta_reads << ',' << after.io.meta_bytes - before.io.meta_bytes
                  << '\n';
    }
}
} // namespace

int main(int argc, char** argv)
try
{
    const bool retain = argc == 3 && std::string_view(argv[2]) == "--retain-read-hints";
    const bool hints = (argc == 2 || retain) && std::string_view(argv[1]) == "--hints";
    require(argc == 1 || hints, errc::invalid, "usage: shora_fs_seeded_read [--hints [--retain-read-hints]]");
    const auto source = initial();
    const auto writes = generate(47011);
    const auto independent = generate(47012);
    check(writes != independent, "identical control addresses");
    layout reference;
    if (hints)
    {
        std::cout << "plans,hint_members,self_hits,other_hits,double_reads,no_io,t1_with_io,";
    }
    std::cout
        << "policy,addresses,pass,calls,overlap,packs,write_records,ram_hits,eligible,tier_hits,"
           "probe_misses,fill_records,raid_hits,prefetched,fs_bytes,member_reads,member_bytes,meta_reads,meta_bytes\n";
    if (hints)
    {
        trace pairs;
        trace mixed;
        for (std::size_t i = 0; i < calls / 2; ++i)
        {
            pairs.push_back(independent[i]);
            pairs.push_back(independent[i] ^ 1U);
        }
        for (std::size_t i = 0; i < 4; ++i)
        {
            // Alternate fan-out over packed addresses with isolated
            // reads that can exceed the entire 1,024-shard LRU.
            for (std::size_t k = i; k < calls; k += 16)
            {
                mixed.push_back(writes[k]);
            }
            const auto first = independent.begin() + static_cast<std::ptrdiff_t>(1536 * i);
            mixed.insert(mixed.end(), first, first + 1536);
        }
        for (const auto& p :
             {policy{"stripe", true, false, false, false},
              policy{"first", true, true, true, false},
              policy{"recent_only", true, true, false, true},
              policy{"recent", true, true, true, true}})
        {
            run(source, p, writes, writes, reference, "written", true, retain);
            run(source, p, writes, independent, reference, "independent", true, retain);
            run(source, p, writes, pairs, reference, "pairs", true, retain);
            run(source, p, writes, mixed, reference, "mixed", true, retain);
        }
        return 0;
    }
    for (const auto& p :
         {policy{"no_stripe", false, false, false, false},
          policy{"stripe", true, false, false, false},
          policy{"second", true, true, false, false},
          policy{"first", true, true, true, false},
          policy{"recent", true, true, true, true},
          policy{"fit", true, true, false, false, 32_MiB}})
    {
        run(source, p, writes, writes, reference, "written");
        run(source, p, writes, independent, reference, "independent");
    }
}
catch (const std::exception& e)
{
    std::cerr << e.what() << '\n';
    return 1;
}
