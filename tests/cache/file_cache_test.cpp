#include <tau/shora/cache/file_cache.hpp>
#include <tau/shora/fs/shora_fs.hpp>
#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

#include <future>

namespace tau::shora::test
{
namespace
{
constexpr auto page = file_cache::page_size;

byte_buffer pattern(std::uint64_t offset, std::size_t length)
{
    byte_buffer data(length);
    for (std::size_t i = 0; i < length; ++i)
    {
        data[i] = static_cast<std::uint8_t>((offset + i) % 251);
    }
    return data;
}

void aligned_batch()
{
    constexpr auto batch = 1_MiB;
    file_cache cache(batch);
    std::size_t issued = 0;
    file_cache::file source{
        7,
        1,
        batch,
        [&](auto offset, auto length)
        {
            ++issued;
            return pattern(offset, length);
        }
    };
    check(cache.read(source, 0, batch) == pattern(0, batch), "aligned first pass");
    auto stats = cache.stats();
    check(issued == 1 && stats.history_pages == batch / page && !stats.resident_bytes, "one run, history only");
    check(cache.read(source, 0, batch) == pattern(0, batch), "second pass promotes verified pages");
    check(cache.read(source, 0, batch) == pattern(0, batch), "third pass hits");
    stats = cache.stats();
    check(
        issued == 2 && stats.hits == batch / page && stats.promotions == batch / page,
        "whole-batch hits and promotions keep page granularity"
    );
    cache.clear();
    auto broken = source;
    broken.read_at = [](auto, auto length) { return byte_buffer(length - 1); };
    rejects([&] { (void)cache.read(broken, 0, batch); });
    check(!cache.stats().history_pages && !cache.stats().resident_bytes, "short batch never enters history");

    // A second request may finish loading the same generation while the
    // first is outside the lock. It can install a pin and track history.
    auto raced = source;
    raced.read_at = [&](auto offset, auto length)
    {
        cache.pin(source, page, page);
        (void)cache.read(source, 2 * page, page);
        return pattern(offset, length);
    };
    check(cache.read(raced, 0, batch) == pattern(0, batch), "admission race shares the original loader result");
    stats = cache.stats();
    check(
        stats.pinned_bytes == page && stats.resident_bytes == 2 * page && stats.history_pages == batch / page - 2,
        "pin survives and the overlapping second touch promotes"
    );
    cache.clear();
    raced.read_at = [&](auto offset, auto length)
    {
        cache.invalidate(source.id);
        return pattern(offset, length);
    };
    check(
        cache.read(raced, 0, batch) == pattern(0, batch) && !cache.stats().history_pages,
        "invalidation fences an in-flight cold batch"
    );
}

void random_file_policy()
{
    // Same payload ratio as 3 GiB of verified pages over a 32 GiB file.
    cache_rig tier(96);
    tier.cache->enable_random_fills();
    file_cache cache(4 * page, true, tier.cache);
    file_cache::file f{11, 7, 1024 * page, pattern, {}, true};
    auto pass = [&]
    {
        for (std::uint64_t i = 0; i < 1024; ++i)
        {
            const auto at = (i * 257 % 1024) * page;
            check(cache.read(f, at, page) == pattern(at, page), "verified permutation read");
        }
    };
    pass();
    const auto cold = tier.cache->stats();
    check(!cold.hits && cold.writes == 96, "bounded random first-touch fills");
    tier.device->flush();
    pass();
    check(
        tier.cache->stats().hits == 96 && tier.cache->stats().writes == cold.writes,
        "same-order replay retains every physical slot without rewriting cold pages"
    );
    cache.clear();
    const auto before = tier.cache->stats();
    cache.read(f, 0, 1_MiB + page);
    check(tier.cache->stats().writes == before.writes, "the last page of a large read stays on the scan path");
    for (std::uint64_t i = 0; i < 1024; ++i)
    {
        cache.read(f, i * page, page);
    }
    check(tier.cache->stats().writes == before.writes + 1, "forward sequential calls fill only the first page");
    cache.clear();
    for (std::uint64_t i = 1024; i; --i)
    {
        cache.read(f, (i - 1) * page, page);
    }
    check(tier.cache->stats().writes == before.writes + 2, "reverse sequential calls fill only the first page");
    cache_rig tiny(1);
    tiny.cache->enable_random_fills();
    file_cache hot(page, true, tiny.cache);
    hot.read(f, 0, page);
    hot.read(f, 3 * page, page);
    check(tiny.cache->stats().writes == 1, "one cold collision cannot evict a verified page");
    hot.read(f, 3 * page, page);
    check(tiny.cache->stats().writes == 2, "a repeated hot page can displace a cold entry");

    file_cache manual(page, false, tier.cache);
    manual.read(f, 0, page);
    manual.read(f, 0, page);
    check(tier.cache->stats().writes == before.writes + 2, "manual-only cache never enables automatic fills");
    manual.prefetch(f, 0, page);
    check(tier.cache->stats().writes == before.writes + 3, "manual prefetch still works");
}

void tier_statistics()
{
    file_cache::file f{11, 7, 32 * page, pattern, {}, true};
    file_cache inactive(page);
    inactive.read(f, 0, page);
    auto off = inactive.tier_stats();
    check(!off.enabled && !off.slots && !off.eligible, "absent tier has zero counters");

    cache_rig tier(64);
    file_cache cache(page, true, tier.cache);
    cache.read(f, 0, page);
    auto cold = cache.tier_stats();
    check(
        cold.enabled && cold.slots == 64 && cold.eligible == 1 && !cold.eligible_hits && !cold.hits && !cold.misses
            && !cold.writes,
        "a cold automatic miss is eligible before an expected checksum exists"
    );
    cache.clear();
    tier.cache->enable_random_fills();
    cache.read(f, 0, page);
    cache.read(f, 8 * page, page);
    cache.read(f, 0, page);
    auto replay = cache.tier_stats();
    check(
        replay.eligible - cold.eligible == 3 && replay.eligible_hits == 1 && replay.hits == 1 && replay.writes == 2
            && !replay.misses,
        "tier counters survive clears and distinguish actual probes"
    );
    cache.read(f, 0, page); // A second touch promotes the page to RAM.
    auto promoted = cache.tier_stats();
    cache.read(f, 0, page);
    cache.read(f, page - 1, 2);
    cache.read(f, 3 * page, 0);
    cache.read(f, 0, 2 * page);
    cache.prefetch(f, 8 * page, page);
    cache.pin(f, 0, page);
    auto selected = cache.tier_stats();
    check(
        promoted.eligible == 5 && promoted.eligible_hits == 2 && selected.eligible == promoted.eligible
            && selected.eligible_hits == promoted.eligible_hits && selected.hits > promoted.hits,
        "RAM, cross-page, empty, pin and prefetch reads stay outside demand hit accounting"
    );

    file_cache manual(page, false, tier.cache);
    manual.read(f, 0, page);
    check(!manual.tier_stats().eligible, "manual-only reads are not automatically eligible");
    cache.unpin(f);
    cache.clear();
    cache.read(f, 8 * page, 1);
    auto short_read = cache.tier_stats();
    check(short_read.eligible == selected.eligible + 1, "one-page short request counts once");
    tier.media->online = false;
    cache.read(f, 8 * page, page);
    auto failed = cache.tier_stats();
    cache.read(f, 16 * page, page);
    check(
        !failed.enabled && failed.slots == 64 && failed.errors == 1 && failed.misses == 1
            && failed.eligible == short_read.eligible + 1 && cache.tier_stats().eligible == failed.eligible,
        "the failing probe counts once and subsequent disabled reads do not"
    );
}

void random_file_faults()
{
    cache_rig tier(1);
    tier.cache->enable_random_fills();
    unsigned reads = 0;
    file_cache::file source{
        11,
        3,
        73,
        [&](auto at, auto length)
        {
            ++reads;
            return pattern(at, length);
        },
        {},
        true
    };
    {
        file_cache cache(0, true, tier.cache);
        const auto start = tier.scheduler->events;
        cache.read(source, 0, 1);
        check(tier.scheduler->events == start + 1, "one external write per optional random fill");
        check(cache.read(source, 0, 73) == pattern(0, 73) && reads == 1, "RAM-free short page hits external tier");
        tier.device->flush();
        tier.media->bytes[record_cache::header_size + page + 5] ^= 1;
        check(
            cache.read(source, 0, 73) == pattern(0, 73) && reads == 2 && tier.cache->stats().corrupt == 1,
            "corrupt external data falls back to the verified loader"
        );
        check(cache.tier_stats().corrupt == 1 && cache.tier_stats().misses == 1, "corrupt probe is visible online");
        cache.invalidate(source.id);
        cache.read(source, 0, 73);
        check(reads == 3, "invalidation starts a new attachment");
        tier.device->flush();
    }
    // The authority may have rolled back to an identically numbered inode
    // and transaction. No previous attachment can supply a checksum.
    file_cache remount(0, true, tier.cache);
    source.read_at = [](auto, auto length) { return byte_buffer(length, 42); };
    check(remount.read(source, 0, 73) == byte_buffer(73, 42), "rolled back snapshot cannot reuse prior attachment");
    tier.device->flush();
    ++source.version;
    source.read_at = [](auto, auto length) { return byte_buffer(length, 23); };
    tier.scheduler->plan = fault_plan{tier.scheduler->events, fault_kind::torn, page};
    bool cut = false;
    try
    {
        remount.read(source, 0, 73);
    }
    catch (const power_cut_event&)
    {
        cut = true;
    }
    check(
        cut && remount.read(source, 0, 73) == byte_buffer(73, 23) && tier.cache->stats().corrupt == 2,
        "torn 8 KiB overwrite rejects old payload behind new header"
    );
    tier.media->online = false;
    check(
        remount.read(source, 0, 73) == byte_buffer(73, 23) && !tier.cache->stats().enabled,
        "missing random tier disables further external I/O"
    );
}

void random_file_overlay()
{
    native_rig rig({raid_layout::mirror, 2}, 4096, 9);
    stripe_array array(rig.metadata.create(), rig.devices, 6, 4096);
    array.create_volume("files", 6);
    shora_fs fs(array, "files", shora_fs::mode::format, 0, 3);
    const auto ino = fs.create("hot").ino;
    fs.write(ino, 0, byte_buffer(4 * page, 1));
    cache_rig tier(8);
    tier.cache->enable_random_fills();
    fs.configure_cache(0, true, tier.cache);
    if (!per_request_durability)
    {
        fs.enable_staging(
            std::make_shared<memory_device>(
                std::make_shared<media_image>("dirty", 1_MiB),
                std::make_shared<simulation_scheduler>()
            )
        );
    }
    fs.read(ino, 0, page);
    fs.read(ino, 0, page);
    check(tier.cache->stats().hits == 1, "verified shoraFS random read hits external cache");
    fs.write(ino, 0, byte_buffer(page, 2));
    check(fs.read(ino, 0, page) == byte_buffer(page, 2), "dirty overlay supersedes a clean hit");
    fs.sync();
    check(fs.read(ino, 0, page) == byte_buffer(page, 2), "destage advances the clean file version");
    fs.truncate(ino, 7);
    fs.truncate(ino, page);
    auto expected = byte_buffer(page);
    std::fill_n(expected.begin(), 7, 2);
    check(fs.read(ino, 0, page) == expected, "truncation and regrowth cannot resurrect a cached suffix");
    const auto before = fs.tier_stats();
    fs.clear_cache();
    fs.read(ino, 0, 2 * page);
    check(fs.tier_stats().eligible == before.eligible, "EOF clipping does not reclassify a multi-page request");
    if (!per_request_durability)
    {
        fs.truncate(ino, 4 * page);
        fs.write(ino, page + 7, byte_buffer{9});
        fs.read(ino, page, page);
        fs.read(ino, 0, 3 * page);
        check(
            fs.tier_stats().eligible == before.eligible,
            "write alignment reads, dirty hits and single clean fragments are not eligible"
        );
        fs.read(ino, 0, page);
        check(fs.tier_stats().eligible == before.eligible + 1, "a clean single page remains eligible during staging");
        fs.sync();
    }
}

} // namespace

void file_cache_hot_reads()
{
    aligned_batch();
    random_file_policy();
    tier_statistics();
    random_file_faults();
    random_file_overlay();
    std::size_t reads = 0;
    const file_cache::file f{
        17,
        1,
        1024 * page + 13,
        [&](auto offset, auto length)
        {
            ++reads;
            return pattern(offset, length);
        }
    };
    file_cache cache(3 * page - 1);
    const auto at = page - 7;
    for (int i = 0; i < 3; ++i)
    {
        check(cache.read(f, at, 11) == pattern(at, 11), "an unaligned read spans two pages");
    }
    auto stats = cache.stats();
    check(
        reads == 2 && stats.promotions == 2 && stats.hits == 2 && stats.misses == 4,
        "coalesced misses promote on the second read and serve the third"
    );
    check(
        stats.resident_bytes == 2 * page && stats.capacity_bytes == 2 * page,
        "the cache rounds its budget down to whole pages"
    );
    const auto count = f.size - 2 * page;
    check(cache.read(f, 2 * page, count) == pattern(2 * page, count), "a long scan includes the short last page");
    check(
        cache.stats().history_pages == 2 && !cache.stats().evictions,
        "a single scan neither displaces hot data nor grows unbounded history"
    );
    const auto before = reads;
    check(cache.read(f, 0, 8) == pattern(0, 8) && reads == before, "the first page is hot");
    check(cache.read(f, f.size - 1, 1) == pattern(f.size - 1, 1), "the short page promotes");
    check(
        cache.stats().evictions == 1 && cache.read(f, 0, 8) == pattern(0, 8) && reads == before + 1,
        "a promotion evicts the least recently used page"
    );
    check(
        cache.read(f, page, 8) == pattern(page, 8) && reads == before + 2,
        "the displaced page reads from its source"
    );
    check(cache.read(f, f.size, 0).empty(), "empty read at EOF");
    rejects([&] { (void)cache.read(f, f.size, 1); });
    rejects([&] { (void)cache.read(f, UINT64_MAX, 2); });
    rejects([&] { cache.prefetch(f, 1, UINT64_MAX); });
    const file_cache::file huge{19, 1, UINT64_MAX, pattern};
    check(cache.read(huge, UINT64_MAX - 3, 3) == pattern(UINT64_MAX - 3, 3), "the last page cannot wrap");
    file_cache off(0);
    check(
        off.read(f, 0, 9) == pattern(0, 9) && !off.stats().resident_bytes && !off.stats().history_pages,
        "zero capacity reads through"
    );
    rejects([&] { off.pin(f); });

    cache_rig rig(1);
    file_cache two(page, true, rig.cache);
    auto snapshot = f;
    snapshot.size = page + 13;
    snapshot.page_checksum = [](auto number)
    {
        auto data = pattern(number * page, number ? 13 : page);
        data.resize(page);
        return crc32c(data);
    };
    two.read(snapshot, page, 13);
    check(!rig.cache->stats().writes, "cold scan does not fill SSD");
    two.read(snapshot, page, 13);
    two.pin({71, 1, page, pattern});
    const auto before_hit = reads;
    check(
        two.read(snapshot, page, 13) == pattern(page, 13) && reads == before_hit && rig.cache->stats().hits == 1,
        "trusted short page survives RAM eviction"
    );
    rig.device->flush();
    rig.media->bytes[record_cache::header_size + record_cache::page_size + 7] ^= 1;
    check(
        two.read(snapshot, page, 13) == pattern(page, 13) && rig.cache->stats().corrupt == 1,
        "SSD corruption reads through"
    );
    two.unpin({71, 1, page, pattern});
    ++snapshot.version;
    two.read(snapshot, page, 13);
    check(rig.cache->stats().hits == 1, "new version cannot use old SSD record");
    two.prefetch(snapshot, page, 13);
    two.invalidate(snapshot.id);
    const auto before_invalidation = reads;
    two.read(snapshot, page, 13);
    check(reads == before_invalidation + 1, "invalidate retires SSD identities");
    rig.media->online = false;
    check(
        two.read(snapshot, page, 13) == pattern(page, 13) && !rig.cache->stats().enabled,
        "missing SSD reads through"
    );
}

void file_cache_manual()
{
    temp_directory directory;
    const auto path = directory.path / "source";
    const auto expected = pattern(0, 3 * page + 5);
    {
        std::ofstream out(path, std::ios::binary);
        out.write(reinterpret_cast<const char*>(expected.data()), static_cast<std::streamsize>(expected.size()));
    }
    std::size_t reads = 0;
    const file_cache::file selected{
        42,
        1,
        expected.size(),
        [&](auto offset, auto length)
        {
            ++reads;
            std::ifstream input(path, std::ios::binary);
            input.seekg(static_cast<std::streamoff>(offset));
            byte_buffer data(length);
            input.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(length));
            data.resize(static_cast<std::size_t>(input.gcount()));
            return data;
        }
    };
    file_cache cache(4 * page, false);
    cache.pin(selected, page - 1, 2);
    cache.pin(selected, page, 1);
    check(cache.stats().pinned_bytes == 2 * page && reads == 1, "partial pins round out and overlap idempotently");
    cache.prefetch(selected);
    check(
        cache.read(selected, 0, expected.size()) == expected && reads == 2,
        "whole-file prefetch only loads the missing suffix"
    );
    check(cache.stats().pinned_bytes == 2 * page, "prefetch preserves existing pins");
    const file_cache::file other{18, 1, 3 * page, pattern};
    rejects([&] { cache.pin(other); });
    cache.unpin(selected, 0, 1);
    cache.pin(other);
    check(cache.stats().pinned_bytes == 4 * page, "a range unpin makes space for another chosen file");
    check(cache.read(selected, page, 1) == pattern(page, 1) && reads == 2, "the remaining pin survives pressure");
    check(cache.read(selected, 0, 1) == pattern(0, 1) && reads == 3, "a full pinned cache still allows misses");
    cache.unpin(other);
    cache.pin(selected);
    check(
        cache.stats().pinned_bytes == 4 * page && cache.read(selected, 0, expected.size()) == expected,
        "whole-file pin preserves the pages it already holds"
    );
    cache.pin({selected.id, 2, 0, {}});
    check(!cache.stats().resident_bytes, "truncation to zero retires every old pin");
    cache.pin({selected.id, 3, page, pattern});
    cache.unpin(selected);
    check(cache.stats().pinned_bytes == page, "a late unpin of a retired version preserves newer pins");
    cache.unpin({selected.id, 4, 0, {}});
    check(!cache.stats().resident_bytes, "observing a newer version on unpin retires stale pages");
    cache.pin(other);
    cache.invalidate(other.id);
    check(!cache.stats().resident_bytes && !cache.stats().pinned_bytes, "invalidating a file also releases pins");
    cache.read(selected, 0, 10);
    cache.read(selected, 0, 10);
    check(!cache.stats().resident_bytes && !cache.stats().history_pages, "manual-only mode never admits on read");

    file_cache broken(2_MiB);
    const file_cache::file short_read{
        3,
        1,
        1_MiB + page,
        [](auto offset, auto length) { return byte_buffer(offset ? length - 1 : length); }
    };
    rejects([&] { broken.pin(short_read); });
    check(!broken.stats().resident_bytes && !broken.stats().pinned_bytes, "failed fills publish no partial pin");
    rejects([&] { (void)broken.read(short_read, 1_MiB, 1); });
    check(!broken.stats().history_pages, "a short read adds no heat");
}

void file_cache_invalidation()
{
    file_cache cache(2 * page);
    for (bool manual : {false, true})
    {
        std::promise<void> started;
        std::promise<void> resume;
        auto release = resume.get_future().share();
        const file_cache::file blocked{
            1,
            1,
            page,
            [&](auto, auto length)
            {
                started.set_value();
                if (release.wait_for(std::chrono::seconds(10)) != std::future_status::ready)
                {
                    throw std::runtime_error("file cache held its lock across backing I/O");
                }
                return byte_buffer(length, 1);
            }
        };
        auto future = std::async(
            std::launch::async,
            [&]
            {
                if (!manual)
                {
                    return cache.read(blocked, 0, 16) == byte_buffer(16, 1);
                }
                try
                {
                    cache.pin(blocked);
                }
                catch (const error& e)
                {
                    return e.code == errc::unavailable;
                }
                return false;
            }
        );
        started.get_future().get();
        if (manual)
        {
            cache.invalidate(blocked.id);
        }
        else
        {
            cache.clear();
        }
        const file_cache::file fresh{1, 2, 17, [](auto, auto length) { return byte_buffer(length, 2); }};
        cache.pin(fresh);
        resume.set_value();
        check(future.get(), "an invalidated load completes only against its own snapshot");
        check(
            cache.read(fresh, 0, 17) == byte_buffer(17, 2) && cache.stats().pinned_bytes == page
                && !cache.stats().history_pages,
            "an older load cannot restore retired pages or history"
        );
        rejects([&] { cache.pin(blocked); });
        auto resized = fresh;
        ++resized.size;
        rejects([&] { (void)cache.read(resized, 0, 1); });
        ++resized.version;
        check(
            cache.read(resized, 0, 18) == byte_buffer(18, 2) && !cache.stats().pinned_bytes,
            "a new version retires old pins automatically"
        );
        cache.clear();
    }
    // The loader can use the cache itself. Fill one slot after the original room check and
    // before publication of a two-page selection. Neither the existing pin nor its bytes may move.
    const file_cache::file winner{3, 1, page, pattern};
    const file_cache::file loser{
        4,
        1,
        2 * page,
        [&](auto offset, auto length)
        {
            cache.pin(winner);
            return pattern(offset, length);
        }
    };
    bool full = false;
    try
    {
        cache.pin(loser);
    }
    catch (const error& e)
    {
        full = e.code == errc::no_space;
    }
    check(
        full && cache.stats().pinned_bytes == page && cache.stats().resident_bytes == page,
        "a competing pin during I/O prevents partial publication"
    );
    check(cache.read({winner.id, winner.version, page, {}}, 0, page) == pattern(0, page), "the earlier pin survives");
}

void file_cache_pressure()
{
    // Independent readers keep their own byte oracle while competing over the same six slots.
    constexpr std::size_t slots = 6;
    file_cache cache(slots * page);
    std::vector<std::future<bool>> tasks;
    constexpr unsigned readers = 4;
    tasks.reserve(readers);
    for (unsigned seed = 0; seed < readers; ++seed)
    {
        tasks.emplace_back(
            std::async(
                std::launch::async,
                [&, seed]
                {
                    std::mt19937_64 random(seed);
                    for (int i = 0; i < 400; ++i)
                    {
                        const auto id = random() % 8;
                        const auto bias = 23 * id;
                        const file_cache::file
                            current{id, 1, 4 * page + 29, [bias](auto at, auto n) { return pattern(bias + at, n); }};
                        const auto offset = random() % current.size;
                        const auto length = std::min(current.size - offset, 1 + random() % (2 * page));
                        const auto operation = random() % 12;
                        try
                        {
                            switch (operation)
                            {
                                case 0:
                                    cache.invalidate(id);
                                    break;
                                case 1:
                                    cache.unpin(current);
                                    break;
                                case 2:
                                    cache.pin(current, offset, length);
                                    break;
                                case 3:
                                    cache.prefetch(current, offset, length);
                                    break;
                                default:
                                    if (cache.read(current, offset, length) != pattern(bias + offset, length))
                                    {
                                        return false;
                                    }
                            }
                        }
                        catch (const error& e)
                        {
                            if ((operation != 2 && operation != 3)
                                || (e.code != errc::no_space && e.code != errc::unavailable))
                            {
                                throw;
                            }
                        }
                        const auto stats = cache.stats();
                        if (stats.pinned_bytes > stats.resident_bytes || stats.resident_bytes > slots * page
                            || stats.history_pages > slots)
                        {
                            return false;
                        }
                    }
                    return true;
                }
            )
        );
    }
    for (auto& task : tasks)
    {
        check(task.get(), "competing pins, evictions and invalidations respect file IDs and capacity");
    }
}

void file_cache_native()
{
    native_rig rig({raid_layout::mirror, 2});
    stripe_array array(rig.metadata.create(), rig.devices, 2, 1024);
    array.create_volume("data", 1);
    const auto original = pattern(0, 2 * page);
    array.append_volume("data", 0, original);
    array.flush();
    unsigned loads = 0;
    file_cache::file file{
        1,
        1,
        original.size(),
        [&](auto offset, auto length)
        {
            ++loads;
            return array.read_volume("data", offset / 512, static_cast<std::uint32_t>(length / 512));
        }
    };
    file_cache cache(2 * page);
    cache.pin(file);
    check(cache.read(file, 0, original.size()) == original && loads == 1, "a verified native read fills the cache");
    array.manage_volume("data", 0, zone_op::reset);
    array.append_volume("data", 0, byte_buffer(page, 203));
    array.flush();
    ++file.version;
    file.size = page;
    check(
        cache.read(file, 0, page) == byte_buffer(page, 203) && !cache.stats().pinned_bytes,
        "a replaced and truncated file cannot read the old generation"
    );
    cache.clear();
    check(
        cache.read(file, 0, page) == byte_buffer(page, 203) && loads == 3,
        "discarding the cache preserves HDD-only reads"
    );
}
} // namespace tau::shora::test
