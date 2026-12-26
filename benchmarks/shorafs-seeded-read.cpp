// Fixed-count, single-caller demand reads on the production Format 3
// path. No FUSE dispatch, timing model, warmup exclusion or QD inference.
#include <tau/shora/cache/record_cache.hpp>
#include "v9-writeback.hpp"

#include <iostream>
#include <map>
#include <random>
#include <stdexcept>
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

void run(const v9_rig& source, const policy& p, const trace& writes, const trace& reads, layout& reference)
{
    v9_rig rig(source);
    array_options options;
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
    const auto* name = reads == writes ? "written" : "independent";
    // Run on a distinct fork. Do not prime this mount's cache before pass 1.
    verify(std::move(cut), length, writes, arena);
    for (unsigned pass = 1; pass <= 3; ++pass)
    {
        const counters before(fs, *a, rig);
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
            check(fs.read(ino, pos * page, page) == data, "wrong demand data");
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

int main(int argc, char**)
try
{
    require(argc == 1, errc::invalid, "usage: shora_fs_seeded_read");
    const auto source = initial();
    const auto writes = generate(47011);
    const auto independent = generate(47012);
    check(writes != independent, "identical control addresses");
    layout reference;
    std::cout
        << "policy,addresses,pass,calls,overlap,packs,write_records,ram_hits,eligible,tier_hits,"
           "probe_misses,fill_records,raid_hits,prefetched,fs_bytes,member_reads,member_bytes,meta_reads,meta_bytes\n";
    for (const auto& p :
         {policy{"no_stripe", false, false, false, false},
          policy{"stripe", true, false, false, false},
          policy{"second", true, true, false, false},
          policy{"first", true, true, true, false},
          policy{"recent", true, true, true, true},
          policy{"fit", true, true, false, false, 32_MiB}})
    {
        run(source, p, writes, writes, reference);
        run(source, p, writes, independent, reference);
    }
}
catch (const std::exception& e)
{
    std::cerr << e.what() << '\n';
    return 1;
}
