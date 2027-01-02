#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

#include <ranges>

namespace tau::shora::test
{
void batched_metadata_io()
{
    test_rig rig({raid_layout::raid5, 4}, checkpoint_store::media_size + std::size_t{64} * paged_index::page_size);
    {
        paged_index index(rig.create(), 4096, 64, 1);
        rig.scheduler->trace.clear();
        index_apply(index, {{1, index_value(1)}, {64, index_value(64)}});
        for (const auto& dev : rig.devices)
        {
            const auto& trace = rig.scheduler->trace;
            check(
                std::count(trace.begin(), trace.end(), dev->identity() + ":flush") == 4,
                "two leaves and their parent need one page barrier plus three root barriers"
            );
        }
    }
    rig.restart();
    paged_index reopened(checkpoint_store::assemble(rig.devices), 1);
    check(
        reopened.get(1) == index_value(1) && reopened.get(64) == index_value(64),
        "all pages of the batch survive reassembly"
    );
    reopened.set_cache_pages(8);
    for (unsigned key : {1U, 64U})
    {
        (void)reopened.get(key);
    }
    auto warm = reopened.stats();
    for (unsigned key : {64U, 1U, 64U})
    {
        (void)reopened.get(key);
    }
    check(
        reopened.stats().reads == warm.reads && warm.cached_pages > 1,
        "active mapping working set hits in decoded metadata"
    );
    reopened.set_cache_pages(1);
    check(reopened.stats().cached_pages == 1, "lowering the runtime budget evicts decoded pages immediately");
    rejects([&] { reopened.set_cache_pages(0); });
    rejects([&] { reopened.set_cache_pages(paged_index::max_cache_pages + 1); });
}

// With one cached page, reading the child evicts the parent immediately.
// Each lookup must copy its selected child before touching the cache again.
static void evict_lookup_path()
{
    test_rig rig({raid_layout::raid5, 4}, checkpoint_store::media_size + std::size_t{64} * paged_index::page_size);
    constexpr std::uint64_t far = 1ULL << 40;
    const std::array keys{std::uint64_t{62}, far + 62};
    using pair = paged_index::index_pair;
    {
        paged_index index(rig.create(), far + 64, 64, 1);
        for (unsigned generation = 0; generation < 8; ++generation)
        {
            const auto key = keys[generation % 2];
            index_apply(index, {{key, index_value(generation)}, {key + 1, index_value(generation + 32)}});
            for (const auto size : {1U, 2U, 32U, 1U})
            {
                index.set_cache_pages(size);
                for (unsigned i = 0; i < 2; ++i)
                {
                    const auto got = index.get_pair(keys[i]);
                    if (!generation && i)
                    {
                        check(!got, "missing branch during cache churn");
                        continue;
                    }
                    const auto last = generation - (generation % 2 != i);
                    check(
                        got == pair{index_value(last), index_value(last + 32)}
                            && index.get(keys[i]) == index_value(last) && index.stats().cached_pages <= size,
                        "radix descent lost a child under cache churn"
                    );
                }
            }
        }
    }
    rig.restart();
    paged_index index(checkpoint_store::assemble(rig.devices), 32);
    for (auto key : keys)
    {
        check(index.get_pair(key).has_value(), "reopen both leaf boundaries");
    }
    const auto warm = index.stats();
    for (auto key : keys)
    {
        check(index.get_pair(key).has_value(), "warm leaf boundary");
    }
    check(index.stats().reads == warm.reads, "unexpected warm miss");
    // A normal request sees its already validated snapshot. A strict
    // scrub still has to consult the now damaged member.
    for (auto pos = checkpoint_store::media_size; pos < rig.media[0]->bytes.size(); pos += paged_index::page_size)
    {
        rig.media[0]->bytes[pos] ^= 1;
    }
    rejects([&] { index.scrub(); });
    check(index.stats().reads > warm.reads, "scrub skipped checked pages");
}

// The first 1 MiB recovery window normally goes to member zero. Removing
// it must redistribute entire windows before issuing any leaf reads.
static void degraded_leaf_runs()
{
    constexpr std::size_t base = checkpoint_store::media_size;
    constexpr std::size_t page = paged_index::page_size;
    constexpr unsigned leaves = 640;
    test_rig rig({raid_layout::raid6, 4}, base + 768 * page);
    {
        paged_index index(rig.create(), std::uint64_t{leaves} * 64, 768);
        for (unsigned first = 0; first < leaves; first += 64)
        {
            std::array<paged_index::index_change, 64> changes{};
            for (unsigned i = 0; i < changes.size(); ++i)
            {
                changes[i] = {std::uint64_t{first + i} * 64, index_value(first + i)};
            }
            index.apply(changes);
        }
    }

    enum class fault
    {
        none,
        io,
        short_run,
        corrupt
    };
    std::uint64_t first_leaf = 0;
    const auto reopen = [&](const std::vector<unsigned>& present, fault failure)
    {
        std::mutex mutex;
        std::size_t singles = 0;
        std::set<unsigned> readers;
        bool scrubbing = false;
        std::array<std::vector<std::pair<std::uint64_t, std::size_t>>, 4> runs;
        bool injected = false;
        std::vector<std::shared_ptr<storage_device>> devices;
        // Discovery order differs from the certified member order.
        for (const auto slot : std::views::reverse(present))
        {
            auto dev = std::make_shared<parallel_metadata_device>(rig.media[slot]);
            dev->on_auxiliary_read = [&, slot](std::uint64_t at, std::size_t& len)
            {
                const std::scoped_lock lock(mutex);
                if (scrubbing)
                {
                    check(len && len <= member_transfer, "unbounded scrub read");
                    runs[slot].emplace_back(at, len);
                    return;
                }
                if (len == page)
                {
                    ++singles;
                    return;
                }
                const auto window = (at - base) / 1_MiB;
                // Completion order across member queues is arbitrary.
                check(
                    len > page && len <= 1_MiB && slot == present[window % present.size()],
                    "bulk leaf read not striped over present members"
                );
                readers.insert(slot);
                if (!window)
                {
                    first_leaf = at;
                    if (failure == fault::io)
                    {
                        injected = true;
                        throw error(errc::io, "unreadable leaf run");
                    }
                    if (failure == fault::short_run)
                    {
                        injected = true;
                        --len;
                    }
                }
            };
            devices.push_back(std::move(dev));
        }
        paged_index index(checkpoint_store::assemble(devices, false), 768);
        const auto stats = index.stats();
        check(stats.entries == leaves && stats.used_pages >= leaves, "bulk leaf recovery count");
        const auto branches = stats.used_pages - leaves;
        if (failure == fault::none)
        {
            check(
                singles == branches && readers.size() == std::min<std::size_t>(3, present.size()),
                "degraded recovery fell back to individual leaf reads"
            );
            if (present.size() == rig.media.size())
            {
                scrubbing = true;
                index.scrub();
                scrubbing = false;
                // Recovery distributes windows. Strict scrub compares
                // the same physical runs across the whole roster.
                for (const auto& member : runs)
                {
                    check(
                        member == runs.front() && !member.empty() && member.size() < branches + 4,
                        "scrub did not batch every leaf replica"
                    );
                }
            }
        }
        else if (failure == fault::corrupt)
        {
            check(singles > branches && singles <= branches + 2, "bad leaf forced an entire run retry");
            // Only on a complete roster is a scrub failure evidence of
            // corruption independent of missing members.
            if (present.size() == rig.media.size())
            {
                scrubbing = true;
                rejects([&] { index.scrub(); });
                scrubbing = false;
            }
        }
        else
        {
            check(injected && singles > branches + 128, "failed leaf run did not retry individual pages");
        }
        for (unsigned i = 0; i < leaves; ++i)
        {
            check(index.get(std::uint64_t{i} * 64) == index_value(i), "leaf lost during recovery");
        }
    };
    reopen({1, 2, 3}, fault::none);
    reopen({1, 3}, fault::none);
    reopen({1, 3}, fault::io);
    reopen({1, 3}, fault::short_run);
    check(first_leaf >= base, "first leaf run was never submitted");
    reopen({0, 1, 2, 3}, fault::none);
    rig.media[1]->bytes.at(first_leaf) ^= 1;
    reopen({1, 3}, fault::corrupt);
    rig.media[1]->bytes.at(first_leaf) ^= 1;
    rig.media.front()->bytes.at(first_leaf) ^= 1;
    reopen({0, 1, 2, 3}, fault::corrupt);
    for (unsigned i = 1; i < rig.media.size(); ++i)
    {
        rig.media[i]->bytes.at(first_leaf) ^= 1;
    }
    rig.restart();
    rejects([&] { paged_index index(checkpoint_store::assemble(rig.devices, false)); });
}

// One publication fills consecutive slots with leaves, two parents and
// the root. Leave just the last copy intact, then lose that copy too.
static void damage_each_page()
{
    constexpr unsigned leaves = 64;
    test_rig rig({raid_layout::raid10, 4}, checkpoint_store::media_size + 128 * 4_KiB);
    std::array<paged_index::index_change, leaves> changes{};
    for (unsigned i = 0; i < leaves; ++i)
    {
        changes[i] = {std::uint64_t{i} * 128, index_value(i)};
    }
    {
        paged_index index(rig.create(), leaves * 128ULL, 128);
        index.apply(changes);
        check(index.stats().used_pages == leaves + 3, "three levels for replica damage");
    }
    for (unsigned page = 0; page < leaves + 3; ++page)
    {
        const auto at = checkpoint_store::media_size + page * 4_KiB;
        for (unsigned i = 0; i < 3; ++i)
        {
            rig.media[i]->bytes.at(at) ^= 1;
        }
        rig.restart();
        {
            paged_index index(checkpoint_store::assemble(rig.devices, false), 128);
            for (const auto& change : changes)
            {
                check(index.get(change.key) == change.value, "missing records after replica fallback");
            }
        }
        rig.media.back()->bytes.at(at) ^= 1;
        rig.restart();
        bool unavailable = false;
        try
        {
            paged_index index(checkpoint_store::assemble(rig.devices, false), 128);
        }
        catch (const error& e)
        {
            unavailable = e.code == errc::unavailable;
        }
        check(unavailable, "no valid replica must fail assembly as unavailable");
        for (auto& media : rig.media)
        {
            media->bytes.at(at) ^= 1;
        }
    }
}

void cold_metadata_replica_distribution()
{
    degraded_leaf_runs();
    damage_each_page();
    test_rig rig({raid_layout::raid5, 4}, checkpoint_store::media_size + std::size_t{128} * paged_index::page_size);
    {
        paged_index index(rig.create(), 4096, 128, 1);
        for (unsigned page = 0; page < 16; ++page)
        {
            index_apply(index, {{static_cast<std::uint64_t>(page) * 64, index_value(page)}});
        }
    }
    rig.devices.clear();
    std::vector<std::shared_ptr<parallel_metadata_device>> copies;
    for (const auto& media : rig.media)
    {
        copies.push_back(std::make_shared<parallel_metadata_device>(media));
        rig.devices.push_back(copies.back());
    }
    paged_index index(checkpoint_store::assemble(rig.devices, false), 4);
    for (auto& copy : copies)
    {
        copy->auxiliary_reads = 0;
    }
    for (unsigned page = 0; page < 16; ++page)
    {
        check(
            index.get(static_cast<std::uint64_t>(page) * 64) == index_value(page),
            "cold metadata replica retains its path and generation checks"
        );
    }
    for (const auto& copy : copies)
    {
        check(copy->auxiliary_reads >= 3, "cold mapping leaves use every healthy metadata replica");
    }
}

void parallel_checkpoint_fault()
{
    test_rig rig({raid_layout::raid5, 4});
    rig.devices.clear();
    std::mutex mutex;
    std::condition_variable ready;
    unsigned started = 0;
    std::vector<std::shared_ptr<parallel_metadata_device>> devices;
    for (const auto& media : rig.media)
    {
        devices.push_back(std::make_shared<parallel_metadata_device>(media));
        devices.back()->on_first_write = [&]
        {
            std::unique_lock lock(mutex);
            ++started;
            ready.notify_all();
            require(
                ready.wait_for(lock, std::chrono::seconds(5), [&] { return started == rig.config.members; }),
                errc::io,
                "independent checkpoint replicas did not start concurrently"
            );
        };
        rig.devices.push_back(devices.back());
    }
    {
        auto store = rig.create();
        store.commit(byte_buffer{17});
        for (auto& dev : devices)
        {
            check(dev->sector_aligned, "checkpoint writes avoid 4Kn read-modify-write");
            dev->scheduler->trace.clear();
        }
        auto& fault = *devices.back()->scheduler;
        fault.plan = fault_plan{fault.events + 3, fault_kind::io_error}; // preparation flush
        rejects([&] { store.commit(byte_buffer{99}); });
        check(!store.writable(), "parallel preparation failure fences writer");
        for (const auto& dev : devices)
        {
            check(dev->scheduler->trace.size() == 4, "every prepared sibling joined, no certificate published");
        }
    }
    rig.restart();
    check(
        checkpoint_store::assemble(rig.devices).payload() == byte_buffer{17},
        "old checkpoint survives failed parallel preparation"
    );
}

static void parallel_zero_checks()
{
    constexpr auto start = checkpoint_store::media_size;
    constexpr auto bytes = 1_MiB + 8_KiB;
    for (auto fault : std::array<std::optional<errc>, 3>{std::nullopt, errc::invalid, errc::io})
    {
        test_rig rig({raid_layout::raid6, 4}, start + bytes);
        std::mutex mutex;
        std::condition_variable ready;
        unsigned started = 0;
        std::array<std::size_t, 4> scanned{};
        std::atomic<bool> published{false};
        for (std::size_t i = 0; i < rig.devices.size(); ++i)
        {
            auto dev = std::make_shared<parallel_metadata_device>(rig.media[i]);
            dev->on_first_write = [&] { published = true; };
            dev->on_auxiliary_read = [&, i](std::uint64_t pos, std::size_t len)
            {
                std::unique_lock lock(mutex);
                require(pos == start + scanned[i], errc::bounds, "noncontiguous zero check");
                if (!scanned[i])
                {
                    ++started;
                    ready.notify_all();
                    require(
                        ready.wait_for(lock, std::chrono::seconds(5), [&] { return started == rig.config.members; }),
                        errc::resource,
                        "independent zero checks did not overlap"
                    );
                }
                scanned[i] += len;
                if (fault == errc::io && i == 1 && scanned[i] == bytes)
                {
                    throw error(errc::io, "injected auxiliary read failure");
                }
            };
            rig.devices[i] = std::move(dev);
        }
        if (fault == errc::invalid)
        {
            // Standalone format also checks the bytes beyond its own page arena.
            rig.media.back()->bytes.back() = 1;
        }
        try
        {
            paged_index index(rig.create(), 4096, 64);
            check(!fault, "format accepted a bad replica");
        }
        catch (const error& e)
        {
            check(e.code == fault, "parallel zero check returned the wrong error");
        }
        check(published == !fault, "format wrote before the zero check passed");
        for (auto n : scanned)
        {
            check(n == bytes, "format failed to join a full member scan");
        }
    }

    test_rig degraded({raid_layout::mirror, 2}, start + 4_KiB);
    degraded.create().commit(byte_buffer{1});
    degraded.restart({1});
    const auto detached = checkpoint_store::assemble(degraded.devices, false);
    rejects([&] { detached.require_zero_auxiliary(0, 4_KiB, "missing replica"); });

    // One ordinary simulated adapter keeps the entire phase in member order.
    // A failing member must still stop the serial scan at the original point.
    for (unsigned members : {1U, 4U})
    {
        test_rig rig({raid_layout::stripe, members}, start + 12_KiB);
        const auto owner = std::this_thread::get_id();
        std::atomic<unsigned> seen{0};
        for (unsigned i = 0; i < members; ++i)
        {
            if (i == 2)
            {
                rig.media[i]->bytes[start + 8_KiB - 1] = 1;
                continue;
            }
            auto dev = std::make_shared<parallel_metadata_device>(rig.media[i]);
            dev->on_auxiliary_read = [&, i](std::uint64_t pos, std::size_t len)
            {
                require(std::this_thread::get_id() == owner && seen++ == i, errc::io, "serial scan order");
                require(pos == start + 4_KiB && len == 4_KiB, errc::io, "wrong embedded arena range");
            };
            rig.devices[i] = std::move(dev);
        }
        auto store = rig.create();
        try
        {
            store.require_zero_auxiliary(4_KiB, 4_KiB, "nonzero embedded arena");
            check(members == 1, "mixed scan missed nonzero bytes");
        }
        catch (const error& e)
        {
            check(members == 4 && e.code == errc::invalid, "unexpected serial scan failure");
        }
        check(seen == (members == 1 ? 1U : 2U), "serial scan ran past the failing replica");
        rejects([&] { store.require_zero_auxiliary(4_KiB, UINT64_MAX, "overflowing range"); });
    }
}

void paged_index_tests()
{
    evict_lookup_path();
    parallel_zero_checks();
    for (auto config : layouts)
    {
        test_rig rig(config, checkpoint_store::media_size + std::size_t{256} * paged_index::page_size);
        std::map<std::uint64_t, paged_index::index_payload> oracle;
        {
            paged_index index(rig.create(), UINT64_MAX, 256, 1);
            std::vector<paged_index::index_change> batch;
            for (auto key : {0ULL, 63ULL, 64ULL, 4095ULL, 4096ULL, 1ULL << 60, UINT64_MAX - 1ULL})
            {
                auto value = index_value(key);
                batch.push_back({key, value});
                oracle[key] = value;
            }
            index.apply(batch);
            check(
                index.stats().entries == oracle.size() && index.stats().height == 10,
                "sparse 64-bit domain without full logical map"
            );
            for (const auto& [key, value] : oracle)
            {
                auto before = index.stats().reads;
                check(index.get(key) == value, "sparse paged lookup");
                check(
                    index.stats().reads - before <= 11 && index.stats().cached_pages <= 1,
                    "bounded cold lookup and one-page cache"
                );
            }
            check(
                index.get(1) == std::nullopt && index.get(0) == paged_index::index_payload{},
                "zero value differs from absent key"
            );
            check(
                index.stats().allocator_bytes == 32,
                "allocator scales with arena rather than logical address domain"
            );
            auto events = rig.scheduler->events;
            index.apply(batch);
            index_apply(index, {{1, std::nullopt}});
            rejects([&] { index_apply(index, {{1, index_value(1)}, {1, index_value(2)}}); });
            rejects([&] { index_apply(index, {{UINT64_MAX, index_value(1)}}); });
            rejects([&] { index.get(UINT64_MAX); });
            rejects([&] { index.apply({}); });
            std::vector<paged_index::index_change> oversized(65);
            rejects([&] { index.apply(oversized); });
            check(
                events == rig.scheduler->events && index.writable(),
                "no-op/invalid requests cannot write or fence index"
            );
            // Wrap the allocator repeatedly, prune paths and reopen from HDD only.
            for (unsigned round = 0; round < 80; ++round)
            {
                auto value = index_value(round + 100);
                index_apply(index, {{64, value}, {4096, std::nullopt}});
                oracle[64] = value;
                oracle.erase(4096);
                index_apply(index, {{4096, index_value(round)}});
                oracle[4096] = index_value(round);
            }
            index.scrub();
        }
        rig.restart();
        {
            paged_index index(checkpoint_store::assemble(rig.devices), 2);
            for (const auto& [key, value] : oracle)
            {
                check(index.get(key) == value, "reused pages reopen without RAM state");
            }
            index.scrub();
            std::vector<paged_index::index_change> erase;
            for (const auto& [key, value] : oracle)
            {
                (void)value;
                erase.push_back({key, std::nullopt});
            }
            index.apply(erase);
            check(!index.stats().entries && !index.stats().used_pages, "empty subtrees reclaim all reachable pages");
        }
        rig.restart();
        {
            paged_index index(checkpoint_store::assemble(rig.devices), 1);
            check(!index.get(64), "empty root survives reopen");
            index.scrub();
        }
    }
    // Recovery summaries exceed the former 4 KiB context limit and must
    // remain protected across root-only publication and HDD-only assembly.
    for (auto config : layouts)
    {
        test_rig rig(config, checkpoint_store::media_size + std::size_t{64} * paged_index::page_size);
        byte_buffer context(paged_index::max_context, 113);
        {
            paged_index index(rig.create(), 128, 64, 1);
            index.apply({}, context);
            auto events = rig.scheduler->events;
            rejects([&] { index.apply({}, byte_buffer(paged_index::max_context + 1)); });
            check(index.writable() && rig.scheduler->events == events, "oversized context fails before mutation");
        }
        rig.restart();
        {
            paged_index index(checkpoint_store::assemble(rig.devices), 1);
            check(index.context() == context, "32 KiB root context survives HDD-only assembly");
            index.scrub();
        }
    }
    // Deterministic logical oracle includes sparse paths, mixed atomic batches,
    // deletion of absent keys, and frequent cache-free recovery.
    test_rig random({raid_layout::raid5, 3}, checkpoint_store::media_size + std::size_t{128} * paged_index::page_size);
    auto index = std::make_unique<paged_index>(random.create(), 4096, 128, 2);
    std::map<std::uint64_t, paged_index::index_payload> oracle;
    std::mt19937 rng(1516); // NOLINT(bugprone-random-generator-seed): fixed seeds reproduce failures
    for (unsigned round = 0; round < 120; ++round)
    {
        std::map<std::uint64_t, std::optional<paged_index::index_payload>> selected;
        for (unsigned i = 0; i < 8; ++i)
        {
            auto key = static_cast<std::uint64_t>(rng() % 4096);
            selected[key] = (rng() % 3) ? std::optional(index_value(rng())) : std::nullopt;
        }
        std::vector<paged_index::index_change> changes;
        for (const auto& [key, value] : selected)
        {
            changes.push_back({key, value});
            if (value)
            {
                oracle[key] = *value;
            }
            else
            {
                oracle.erase(key);
            }
        }
        index->apply(changes);
        if (round % 7 == 0)
        {
            index.reset();
            random.restart();
            index = std::make_unique<paged_index>(checkpoint_store::assemble(random.devices), 2);
        }
        for (unsigned i = 0; i < 64; ++i)
        {
            auto key = static_cast<std::uint64_t>(rng() % 4096);
            auto it = oracle.find(key);
            check(
                index->get(key) == (it == oracle.end() ? std::nullopt : std::optional(it->second)),
                "seeded paged-index logical oracle"
            );
        }
        check(
            index->stats().entries == oracle.size() && index->stats().cached_pages <= 2,
            "bounded cache and count under random history"
        );
    }
    index->scrub();
    // Readers exercise LRU mutation concurrently with a publishing writer.
    index_apply(*index, {{4095, index_value(99)}});
    std::atomic<bool> failed = false;
    std::vector<std::thread> threads;
    threads.reserve(2);
    for (unsigned i = 0; i < 2; ++i)
    {
        threads.emplace_back(
            [&]
            {
                try
                {
                    for (unsigned j = 0; j < 500; ++j)
                    {
                        if (index->get(4095) != index_value(99))
                        {
                            failed = true;
                        }
                    }
                }
                catch (...)
                {
                    failed = true;
                }
            }
        );
    }
    for (unsigned j = 0; j < 40; ++j)
    {
        index_apply(*index, {{0, index_value(j)}});
    }
    for (auto& thread : threads)
    {
        thread.join();
    }
    check(!failed && index->get(0) == index_value(39), "concurrent reader cache and publication remain serialized");
    index->scrub();
    // Reserve exhaustion is detected before any media mutation, even after
    // several prospective pages have been allocated in the planning pass.
    test_rig tiny({raid_layout::mirror, 2}, checkpoint_store::media_size + std::size_t{8} * paged_index::page_size);
    {
        paged_index index(tiny.create(), 4096, 8, 1);
        index_apply(index, {{0, index_value(1)}, {64, index_value(2)}});
        auto events = tiny.scheduler->events;
        rejects(
            [&]
            {
                index_apply(
                    index,
                    {{128, index_value(3)}, {192, index_value(4)}, {256, index_value(5)}, {320, index_value(6)}}
                );
            }
        );
        check(
            events == tiny.scheduler->events && index.writable() && !index.get(128),
            "ENOSPC rolls back plan without media writes"
        );
        index_apply(index, {{0, index_value(9)}});
        index.scrub();
    }
    tiny.restart();
    {
        paged_index index(checkpoint_store::assemble(tiny.devices), 1);
        check(index.get(0) == index_value(9), "writer continues after rejected reservation");
    }
    // Corruption on one member is a read fallback, never scrub success.
    test_rig corrupt({raid_layout::raid6, 4}, checkpoint_store::media_size + std::size_t{32} * paged_index::page_size);
    {
        paged_index index(corrupt.create(), 4096, 32, 1);
        index_apply(index, {{0, index_value(7)}, {64, index_value(8)}});
    }
    auto original = corrupt.media[0]->bytes;
    for (std::size_t at = checkpoint_store::media_size; at < original.size(); at += paged_index::page_size)
    {
        corrupt.media[0]->bytes[at] ^= 1;
    }
    corrupt.restart();
    {
        paged_index index(checkpoint_store::assemble(corrupt.devices), 1);
        check(index.get(64) == index_value(8), "bad replica bypassed during page lookup");
        rejects([&] { index.scrub(); });
    }
    for (auto& m : corrupt.media)
    {
        for (std::size_t at = checkpoint_store::media_size; at < m->bytes.size(); at += paged_index::page_size)
        {
            m->bytes[at] = original[at] ^ 1;
        }
    }
    corrupt.restart();
    rejects([&] { paged_index index(checkpoint_store::assemble(corrupt.devices), 1); });
    // Generic checkpoint_store replacement publishes only checkpoint banks. It cannot
    // certify auxiliary index pages as rebuilt or authorize further writes.
    test_rig replacement(
        {raid_layout::mirror, 2},
        checkpoint_store::media_size + std::size_t{32} * paged_index::page_size
    );
    {
        paged_index index(replacement.create(), 4096, 32, 1);
        index_apply(index, {{64, index_value(7)}});
    }
    replacement.restart();
    auto fresh = std::make_shared<media_image>("paged-replacement", replacement.media[0]->bytes.size());
    auto device = std::make_shared<memory_device>(fresh, replacement.scheduler);
    {
        auto store = checkpoint_store::assemble(replacement.devices);
        store.begin_replacement({{0, device}});
        complete_maintenance(store);
    }
    replacement.devices = {device, replacement.devices[1]};
    {
        paged_index index(checkpoint_store::assemble(replacement.devices), 1);
        check(
            index.get(64) == index_value(7) && !index.writable(),
            "unqualified member replacement retains recovery reads but fences writes"
        );
        auto events = replacement.scheduler->events;
        rejects([&] { index_apply(index, {{65, index_value(8)}}); });
        rejects([&] { index.scrub(); });
        check(events == replacement.scheduler->events, "replacement fence issues no writes");
    }
    test_rig dirty({raid_layout::mirror, 2}, checkpoint_store::media_size + std::size_t{8} * paged_index::page_size);
    dirty.media[0]->bytes.back() = 1;
    rejects([&] { paged_index index(dirty.create(), 64, 2, 1); });
    check(!dirty.scheduler->events, "format never adopts dirty auxiliary bytes outside arena");
    test_rig small({raid_layout::mirror, 2}, checkpoint_store::media_size + std::size_t{8} * paged_index::page_size);
    rejects([&] { paged_index index(small.create(), UINT64_MAX, 8, 1); });
    check(!small.scheduler->events, "invalid geometry rejected without writes");
    // Real file_device ownership and independent-process recovery.
    temp_directory dir;
    std::vector<std::string> paths;
    paths.reserve(2);
    for (unsigned i = 0; i < 2; ++i)
    {
        paths.push_back((dir.path / ("member-" + std::to_string(i))).string());
    }
    auto child = ::fork();
    check(child >= 0, "fork paged index writer");
    if (!child)
    {
        try
        {
            std::vector<std::shared_ptr<storage_device>> files;
            files.reserve(paths.size());
            for (const auto& path : paths)
            {
                files.push_back(
                    file_device::create(path, checkpoint_store::media_size + std::size_t{32} * paged_index::page_size)
                );
            }
            paged_index
                index(checkpoint_store::create(files, {raid_layout::mirror, 2}, "paged-process"), UINT64_MAX, 32, 1);
            index_apply(index, {{UINT64_MAX - 1, index_value(99)}});
            ::_exit(0);
        }
        catch (...)
        {
            ::_exit(1);
        }
    }
    int status = 0;
    check(
        ::waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
        "child publishes index without destructor"
    );
    std::vector<std::shared_ptr<storage_device>> files;
    for (auto& path : std::views::reverse(paths))
    {
        files.push_back(file_device::open(path));
    }
    paged_index reopened(checkpoint_store::assemble(files, false), 1);
    check(
        reopened.get(UINT64_MAX - 1) == index_value(99) && !reopened.writable(),
        "HDD-only process restart/reordered read-only members"
    );
    reopened.scrub();
}

void paged_index_faults()
{
    std::size_t scenarios = 0;
    for (auto config : layouts)
    {
        test_rig base(config, checkpoint_store::media_size + std::size_t{16} * paged_index::page_size);
        {
            paged_index index(base.create(), 4096, 16, 1);
            index_apply(index, {{0, index_value(1)}, {64, index_value(2)}, {128, index_value(3)}});
        }
        std::vector<std::vector<paged_index::index_change>> operations{
            {{0, index_value(4)}, {64, std::nullopt}, {192, index_value(5)}},
            {{0, std::nullopt}, {64, std::nullopt}, {128, std::nullopt}}
        };
        for (const auto& changes : operations)
        {
            test_rig control(base);
            {
                paged_index index(checkpoint_store::assemble(control.devices), 1);
                index.apply(changes);
            }
            auto events = control.scheduler->events;
            std::vector<std::set<std::uint32_t>> losses{{}};
            for (std::uint32_t i = 0; i < config.members; ++i)
            {
                losses.push_back({i});
                if (config.parity() == 2)
                {
                    for (std::uint32_t j = i + 1; j < config.members; ++j)
                    {
                        losses.push_back({i, j});
                    }
                }
            }
            for (auto fault :
                 {fault_kind::crash_before,
                  fault_kind::crash_after,
                  fault_kind::torn,
                  fault_kind::dropped,
                  fault_kind::io_error})
            {
                for (std::size_t point = 0; point <= events; ++point)
                {
                    test_rig cut(base);
                    bool ack = false;
                    {
                        paged_index index(checkpoint_store::assemble(cut.devices), 1);
                        cut.scheduler->plan = fault_plan{point, fault, 511};
                        try
                        {
                            index.apply(changes);
                            ack = true;
                        }
                        catch (const power_cut_event&)
                        {
                        }
                        catch (const error& e)
                        {
                            check(e.code == errc::io, "expected index persistence I/O fault");
                        }
                        if (!ack)
                        {
                            check(!index.writable(), "failed publication fences writer");
                            rejects([&] { index.get(0); });
                            rejects([&] { index.apply(changes); });
                        }
                    }
                    for (const auto& missing : losses)
                    {
                        cut.restart(missing);
                        paged_index index(checkpoint_store::assemble(cut.devices), 1);
                        bool old = true;
                        bool next = true;
                        for (auto key : {0ULL, 64ULL, 128ULL, 192ULL})
                        {
                            std::optional<paged_index::index_payload> before;
                            if (key < 192)
                            {
                                before = index_value(key / 64 + 1);
                            }
                            auto after = before;
                            for (const auto& c : changes)
                            {
                                if (c.key == key)
                                {
                                    after = c.value;
                                }
                            }
                            auto actual = index.get(key);
                            old &= actual == before;
                            next &= actual == after;
                        }
                        check(next || (!ack && old), "batch is wholly old/new after crash and maximum member loss");
                        if (!missing.empty())
                        {
                            check(!index.writable(), "missing members prohibit index writes");
                        }
                        ++scenarios;
                    }
                    cut.restart();
                    {
                        auto store = checkpoint_store::assemble(cut.devices);
                        if (!store.healthy())
                        {
                            store.begin_repair();
                            complete_maintenance(store);
                        }
                        paged_index index(std::move(store), 1);
                        for (unsigned round = 0; round < 5; ++round)
                        {
                            index_apply(index, {{0, index_value(100 + round)}, {64, index_value(round)}});
                        }
                        index.scrub();
                    }
                    cut.restart();
                    {
                        paged_index index(checkpoint_store::assemble(cut.devices), 1);
                        check(index.get(0) == index_value(104), "post-crash page reuse survives another restart");
                    }
                }
            }
        }
    }
    std::cout << "  " << scenarios << " paged-index crash/member-loss recovery scenarios\n";
}
} // namespace tau::shora::test
