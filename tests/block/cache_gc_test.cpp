#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

#include <utility>

namespace tau::shora::test
{
void record_cache_tests()
{
    cache_rig rig;
    byte_buffer a(4096, 71);
    byte_buffer b(4096, 83);
    record_cache::cache_key key{"owner", "attachment", 3, 7, crc32c(a)};
    check(!rig.cache->get(key), "empty cache is a miss");
    rig.cache->put(key, a);
    check(rig.cache->get(key) == a, "cache reads optional pending copy");
    rejects([&] { record_cache::open(rig.device); });
    auto foreign = key;
    foreign.owner = "foreign";
    check(!rig.cache->get(foreign), "cache owner isolation");
    foreign = key;
    foreign.attachment = "previous";
    check(!rig.cache->get(foreign), "cache attachment isolation");
    foreign = key;
    ++foreign.version;
    check(!rig.cache->get(foreign), "cache version isolation");
    foreign = key;
    ++foreign.lba;
    check(!rig.cache->get(foreign), "cache LBA isolation");
    foreign = key;
    foreign.checksum = crc32c(b);
    rig.cache->put(foreign, b);
    check(!rig.cache->get(key), "self-consistent cache record cannot override trusted HDD checksum");
    rig.cache->put(key, a);
    rig.device->flush();
    rig.media->bytes[record_cache::header_size + record_cache::page_size + 7] ^= 1;
    check(!rig.cache->get(key) && rig.cache->stats().corrupt == 1, "cache payload corruption misses");
    rig.cache->put(key, a);
    rig.device->flush();
    rig.media->bytes[record_cache::header_size + 8] ^= 1;
    check(!rig.cache->get(key) && rig.cache->stats().corrupt == 2, "cache metadata corruption misses");
    rig.cache->put(key, a);
    rig.device->flush();
    rig.cache.reset();
    rig.media->bytes[0] ^= 1;
    rig.cache = record_cache::open(rig.device);
    check(rig.cache->get(key) == a, "one valid cache label permits opening disposable data");
    rig.cache.reset();
    rig.media->bytes[record_cache::page_size] ^= 1;
    rejects([&] { record_cache::open(rig.device); });
    auto prior = rig.media->bytes;
    rejects([&] { record_cache::create_empty(rig.device, 1); });
    check(rig.media->bytes == prior, "cache formatting refuses existing data without writes");
    std::fill(rig.media->bytes.begin(), rig.media->bytes.end(), 0);
    rig.media->bytes.back() = 1;
    rejects([&] { record_cache::create_empty(rig.device, 1); });
    rejects([] { record_cache::media_size(0); });
    rejects([] { record_cache::media_size(UINT64_MAX); });
    // Persist only a replacement header or payload, including torn prefixes.
    for (auto index : {0U, 1U})
    {
        for (auto prefix : {7U, 4096U})
        {
            cache_rig cut;
            cut.cache->put(key, a);
            cut.device->flush();
            auto next = key;
            ++next.version;
            next.checksum = crc32c(b);
            cut.cache->put(next, b);
            cut.device->persist_pending(index, prefix);
            cut.device->power_cut();
            auto old = cut.cache->get(key);
            auto now = cut.cache->get(next);
            check(!old || old == a, "reordered overwrite cannot corrupt prior cache hit");
            check(!now || now == b, "reordered overwrite cannot corrupt new cache hit");
        }
    }
    cache_rig offline;
    offline.cache->put(key, a);
    offline.media->online = false;
    check(!offline.cache->get(key) && !offline.cache->stats().enabled, "cache read error disables optional cache");
    offline.cache->put(key, a);
    cache_rig write_error;
    write_error.media->online = false;
    write_error.cache->put(key, a);
    check(!write_error.cache->stats().enabled, "cache write error disables optional cache");
    cache_rig shared(2);
    std::exception_ptr first;
    std::exception_ptr second;
    auto concurrent = [&](std::string owner, std::exception_ptr& error)
    {
        try
        {
            auto own = key;
            own.owner = std::move(owner);
            for (unsigned i = 0; i < 200; ++i)
            {
                ++own.version;
                shared.cache->put(own, a);
                auto got = shared.cache->get(own);
                require(!got || got == a, errc::corrupt, "shared cache value mismatch");
            }
        }
        catch (...)
        {
            error = std::current_exception();
        }
    };
    std::thread t1(concurrent, "a", std::ref(first));
    std::thread t2(concurrent, "b", std::ref(second));
    t1.join();
    t2.join();
    check(!first && !second, "shared cache serializes replacement across concurrent owners");
}

void block_cache_tests()
{
    for (auto config : layouts)
    {
        for (auto sector : {512U, 4096U})
        {
            native_rig rig(config, sector, 6);
            cache_rig cache;
            auto block = std::make_unique<block_volume>(block_array(rig, true), "block", 4);
            block->set_cache(cache.cache);
            block->write(0, byte_buffer(std::size_t{4} * 4096, 17));
            // Commit before the members go offline: scrub() commits first (RFC 0023 4.7.4).
            block->flush();
            check(block->read(0, 1) == byte_buffer(4096, 17), "prime cache after multi-record HDD seal");
            auto hits = cache.cache->stats().hits;
            // If either native data or CMR is consulted, these reads must fail.
            for (auto& m : rig.media)
            {
                m->data->online = false;
            }
            for (auto& m : rig.metadata.media)
            {
                m->online = false;
            }
            check(
                block->read(0, 1) == byte_buffer(4096, 17) && cache.cache->stats().hits == hits + 1,
                "cache hit bypasses HDD data reads"
            );
            rejects([&] { block->scrub(); });
            block->set_cache(cache.cache);
            rejects([&] { block->read(0, 1); });
            for (auto& m : rig.media)
            {
                m->data->online = true;
            }
            for (auto& m : rig.metadata.media)
            {
                m->online = true;
            }
            check(block->read(0, 1) == byte_buffer(4096, 17), "reattachment starts cold and refills from HDD");
            cache.device->flush();
            cache.media->bytes[record_cache::header_size + record_cache::page_size] ^= 1;
            check(
                block->read(0, 1) == byte_buffer(4096, 17) && cache.cache->stats().corrupt == 1,
                "corrupt cache falls back to verified HDD record"
            );
            std::vector<byte_buffer> oracle(4, byte_buffer(4096, 17));
            for (unsigned i = 0; i < 100; ++i)
            {
                auto lba = i % 4;
                if (i % 5 == 0)
                {
                    block->discard(lba, 1);
                    oracle[lba] = byte_buffer(4096);
                }
                else
                {
                    oracle[lba] = byte_buffer(4096, static_cast<std::uint8_t>(i + 21));
                    block->write(lba, oracle[lba]);
                }
                if (i % 7 == 0)
                {
                    cache.device->power_cut();
                    block->gc();
                }
                for (unsigned n = 0; n < 4; ++n)
                {
                    check(
                        block->read(n, 1) == oracle[n],
                        "one-slot cache saturation and GC preserve independent oracle"
                    );
                }
            }
            cache.media->online = false;
            block->write(0, byte_buffer(4096, 211));
            oracle[0] = byte_buffer(4096, 211);
            block->flush();
            block->scrub();
            check(!cache.cache->stats().enabled, "cache loss does not fail HDD durable write/flush");
            block.reset();
            cache.cache.reset();
            for (std::uint32_t a = 0; a < config.members; ++a)
            {
                for (std::uint32_t b = a; b < config.members; ++b)
                {
                    if ((config.parity() == 1 && b != a) || (config.parity() == 2 && b == a))
                    {
                        continue;
                    }
                    rig.restart({a, b});
                    block_volume recovered(block_array(rig), "block");
                    for (unsigned n = 0; n < 4; ++n)
                    {
                        check(
                            recovered.read(n, 1) == oracle[n],
                            "cache-free recovery survives every maximum HDD member loss"
                        );
                    }
                }
            }
        }
    }
    for (auto config : layouts)
    {
        for (auto fault :
             {fault_kind::crash_before,
              fault_kind::crash_after,
              fault_kind::torn,
              fault_kind::dropped,
              fault_kind::io_error})
        {
            for (std::size_t event = 0; event <= 2; ++event)
            {
                native_rig rig(config, 512, 6);
                cache_rig cache;
                bool ack = false;
                {
                    std::shared_ptr<stripe_array> array = block_array(rig, true);
                    block_volume block(array, "block", 4);
                    block.set_cache(cache.cache);
                    cache.scheduler->plan = fault_plan{cache.scheduler->events + event, fault, 511};
                    try
                    {
                        block.write(0, byte_buffer(4096, 229));
                        ack = true;
                    }
                    catch (const power_cut_event&)
                    {
                    }
                    if (fault == fault_kind::io_error)
                    {
                        check(ack && block.writable(), "optional cache I/O error cannot poison durable block write");
                    }
                    // Cache entries follow the in-RAM map (RFC 0023 10.2): a cache fault never undoes the
                    // native write and map change before it, which the clean shutdown commits.
                    array->close();
                }
                rig.restart(config.parity() == 2 ? std::set<std::uint32_t>{0, 1} : std::set<std::uint32_t>{0});
                block_volume recovered(block_array(rig), "block");
                check(
                    recovered.read(0, 1) == byte_buffer(4096, 229),
                    "every cache mutation occurs after the HDD append and map change even if unacknowledged"
                );
            }
        }
    }
    for (auto config : layouts)
    {
        pool_rig rig({config, config});
        cache_rig cache;
        std::shared_ptr<storage_pool> pool = storage_pool::create(rig.create(0), "cached-pool");
        pool->add_group(rig.create(1));
        pool->create_volume("a", 4);
        pool->create_volume("b", 4, pool->groups()[1].id);
        auto a = std::make_unique<block_volume>(pool, "a", 4);
        auto b = std::make_unique<block_volume>(pool, "b", 4);
        a->set_cache(cache.cache);
        b->set_cache(cache.cache);
        for (unsigned i = 0; i < 50; ++i)
        {
            a->write(0, byte_buffer(4096, static_cast<std::uint8_t>(i + 1)));
            b->write(0, byte_buffer(4096, static_cast<std::uint8_t>(i + 101)));
            check(
                a->read(0, 1) == byte_buffer(4096, i + 1) && b->read(0, 1) == byte_buffer(4096, i + 101),
                "shared pool cache isolates same LBA and version across volumes"
            );
            if (i % 3 == 0)
            {
                cache.device->power_cut();
                a->gc();
                b->gc();
            }
        }
        a->discard(0, 1);
        cache.media->online = false;
        b->write(1, byte_buffer(4096, 251));
        b->flush();
        a.reset();
        b.reset();
        pool.reset();
        rig.restart();
        pool = rig.pool();
        block_volume ra(pool, "a");
        block_volume rb(pool, "b");
        check(
            ra.read(0, 1) == byte_buffer(4096) && rb.read(0, 1) == byte_buffer(4096, 150)
                && rb.read(1, 1) == byte_buffer(4096, 251),
            "pool HDD-only recovery retains cache-loss writes and tombstones"
        );
        ra.scrub();
        rb.scrub();
    }
    // Finding 13 (RFC 0023 14): a crash loses unflushed writes, so the recovered map reuses their
    // sequence numbers. Every attachment draws a new id, so the same cache device reattached after the
    // crash never serves an entry written before it, even for the same LBA, sequence and checksum.
    {
        native_rig rig(layouts[1], 512, 6);
        cache_rig cache(4);
        {
            block_volume block(block_array(rig, true), "block", 4);
            block.write(0, byte_buffer(4096, 61));
            block.flush();
            block.set_cache(cache.cache);
            block.write(0, byte_buffer(4096, 67)); // cached, never flushed
            check(block.read(0, 1) == byte_buffer(4096, 67), "an unflushed write reads back from the cache");
            cache.device->flush();
        }
        cache.cache.reset();
        rig.restart();
        block_volume recovered(block_array(rig), "block");
        check(
            recovered.read(0, 1) == byte_buffer(4096, per_request_durability ? 67 : 61),
            "the crash loses the unflushed write (D8: every write is durable)"
        );
        recovered.write(0, byte_buffer(4096, 67)); // the lost write's sequence number and checksum again
        auto reopened = record_cache::open(cache.device);
        recovered.set_cache(reopened);
        check(
            recovered.read(0, 1) == byte_buffer(4096, 67) && reopened->stats().hits == 0,
            "a reattached cache device never hits an entry written before the crash"
        );
        check(
            recovered.read(0, 1) == byte_buffer(4096, 67) && reopened->stats().hits == 1,
            "the new attachment caches its own entries"
        );
    }
}

void deferred_io_tests()
{
    {
        lab::read_workers workers(2);
        for (unsigned generation = 1; generation <= 3; ++generation)
        {
            std::atomic<unsigned> completed = 0;
            std::vector<lab::read_workers::read_function> reads;
            reads.reserve(8);
            for (unsigned tag = 0; tag < 8; ++tag)
            {
                reads.emplace_back(
                    [&, tag]
                    {
                        ++completed;
                        if (tag == 2)
                        {
                            throw error(errc::io, "injected record failure");
                        }
                        return byte_buffer(1, static_cast<std::uint8_t>(generation + tag));
                    }
                );
            }
            auto results = workers.run(reads);
            check(completed == 8 && results[2].error, "queue waits for all reads after one tag fails");
            for (unsigned tag = 0; tag < 8; ++tag)
            {
                if (tag != 2)
                {
                    check(
                        !results[tag].error && results[tag].bytes == byte_buffer(1, generation + tag),
                        "reused reader returns each generation to its original tag"
                    );
                }
            }
        }
    }
    {
        constexpr unsigned depth = 32;
        lab::read_workers workers(depth);
        std::vector<lab::read_workers::read_function> reads;
        reads.reserve(depth);
        for (unsigned tag = 0; tag < depth; ++tag)
        {
            reads.emplace_back([tag] { return byte_buffer(1, static_cast<std::uint8_t>(tag)); });
        }
        auto result = workers.run(reads);
        for (unsigned tag = 0; tag < depth; ++tag)
        {
            check(
                !result[tag].error && result[tag].bytes == byte_buffer(1, static_cast<std::uint8_t>(tag)),
                "a 32-tag direct-read batch preserves every result slot"
            );
        }
    }
    using namespace tau::shora::lab;
    ublksrv_io_desc io[5]{};
    io[0].op_flags = UBLK_IO_OP_WRITE;
    io[0].start_sector = 8;
    io[0].nr_sectors = 8;
    io[1].op_flags = UBLK_IO_OP_READ;
    io[1].start_sector = 128;
    io[1].nr_sectors = 8;
    io[2].op_flags = UBLK_IO_OP_READ;
    io[2].start_sector = 12;
    io[2].nr_sectors = 8;
    io[3].op_flags = UBLK_IO_OP_FLUSH;
    io[4].op_flags = UBLK_IO_OP_WRITE;
    io[4].start_sector = 256;
    io[4].nr_sectors = 8;
    std::vector<unsigned> pending{0, 1, 2, 3, 4};
    std::vector<unsigned> completed;
    bool stopped = false;
    bool release = false;
    byte_buffer value(4096, 17);
    auto stop = [&] { return stopped; };
    auto ready = [](const auto&) { return true; };
    auto conflicts = block_conflicts;
    auto execute = [&](unsigned tag, const auto&)
    {
        if (tag == 0)
        {
            if (!release)
            {
                return completion{deferred_io, 0};
            }
            value.assign(4096, 29);
        }
        if (tag == 2)
        {
            check(value == byte_buffer(4096, 29), "overlapping read cannot overtake deferred write");
        }
        if (tag == 3)
        {
            check(!completed.empty() && completed.back() == 2, "flush waits for all earlier retained requests");
        }
        return completion{0, 0};
    };
    auto complete = [&](unsigned tag, const auto&, const auto& out)
    {
        check(out.result == (stopped ? -EIO : 0), "only final results reach Linux completion callback");
        completed.push_back(tag);
    };
    check(
        drain_pending(pending, io, stop, ready, conflicts, execute, complete),
        "disjoint read progresses during write deferral"
    );
    check(
        completed == std::vector<unsigned>{1} && pending == std::vector<unsigned>({0, 2, 3, 4}),
        "conflicting read and flush retain request ownership"
    );
    check(
        !drain_pending(pending, io, stop, ready, conflicts, execute, complete),
        "blocked pass does not spuriously complete requests"
    );
    release = true;
    drain_pending(pending, io, stop, ready, conflicts, execute, complete);
    check(
        pending.empty() && completed == std::vector<unsigned>({1, 0, 2, 3, 4}),
        "retry restores conflict and flush ordering"
    );
    pending = {0, 4, 1};
    completed.clear();
    release = false;
    drain_pending(pending, io, stop, ready, conflicts, execute, complete);
    check(
        completed == std::vector<unsigned>{1} && pending == std::vector<unsigned>({0, 4}),
        "small disjoint writes cannot starve an earlier GC reservation while disjoint reads progress"
    );
    pending = {0, 1, 2, 3, 4};
    completed.clear();
    release = false;
    io[0].nr_sectors = 128;
    bool replan = true;
    drain_pending(pending, io, stop, ready, conflicts, execute, complete, &replan);
    check(!replan && pending.front() == 0, "a deferred 64 KiB head does not spin or skip the flush");
    pending = {0, 4, 1, 2, 3};
    completed.clear();
    release = true;
    drain_pending(pending, io, stop, ready, conflicts, execute, complete, &replan);
    check(
        replan && completed == std::vector<unsigned>{0} && pending == std::vector<unsigned>({4, 1, 2, 3}),
        "complete a segment-ending bulk write before processing the ready suffix"
    );
    drain_pending(pending, io, stop, ready, conflicts, execute, complete, &replan);
    check(
        !replan && pending.empty() && completed == std::vector<unsigned>({0, 4, 1, 2, 3}),
        "the retained suffix still observes the flush"
    );
    pending = {0, 1, 2, 3, 4};
    completed.clear();
    stopped = true;
    drain_pending(pending, io, stop, ready, conflicts, execute, complete, &replan);
    check(!replan, "stop never splits an owned prefix");
    check(pending.empty() && completed.size() == 5, "shutdown fails every owned request without waiting for GC");
}

void incremental_gc_tests()
{
    std::size_t total_restarts = 0;
    for (auto config : layouts)
    {
        native_rig rig(config, 512, 6);
        for (auto& m : rig.media)
        {
            m = std::make_shared<zoned_media_image>(m->data->identity, physical_geometry{512, 8192, 8192, 0, 0}, 6);
        }
        rig.restart();
        auto counts = std::make_shared<native_io_counts>();
        for (auto& d : rig.devices)
        {
            d = std::make_shared<counted_zoned_device>(d, counts);
        }
        auto a = std::make_shared<stripe_array>(rig.metadata.create(), rig.devices, 5, 4096);
        a->create_volume("block", 5);
        block_volume b(a, "block", 1024);
        b.write(900, byte_buffer(4096, 41));
        b.write(901, byte_buffer(4096, 43));
        b.write(900, byte_buffer(4096, 47));
        rejects([&] { b.step_gc(0, 1); });
        rejects([&] { b.step_gc(4097, 1); });
        rejects([&] { b.step_gc(1, 0); });
        rejects([&] { b.step_gc(1, 33); });
        check(b.writable() && !b.step_gc().active, "idle and invalid GC steps preserve writable volume");
        check(b.start_gc(), "sparse GC fixture contains stale records");
        auto before = b.gc_status();
        check(before && before->live == 2, "live counters identify victim without map scan");
        *counts = {};
        auto step = b.step_gc(7, 1);
        check(step.scanned == 7 && !step.copied && b.gc_status()->cursor == 7, "GC obeys sparse map scan budget");
        check(!counts->read && !counts->written, "empty map scan performs no native data I/O");
        check(b.try_write(2, byte_buffer(4096, 49)), "foreground uses space outside active victim and copy reserve");
        std::size_t steps = 0;
        while (b.gc_status()->cursor <= 900)
        {
            auto status = b.gc_status();
            *counts = {};
            step = b.step_gc(7, 1);
            check(
                step.scanned <= 7 && step.copied <= 1 && step.finished <= 1,
                "GC quantum respects scan/copy/finish budgets"
            );
            check(
                counts->read + counts->written <= static_cast<std::size_t>(config.members) * 4 * 4096,
                "healthy GC native data traffic fits one-record stripe bound"
            );
            check(
                b.gc_status()->cursor - status->cursor == step.scanned,
                "reported scan work matches cursor advancement"
            );
            if (!step.copied)
            {
                check(!counts->read && !counts->written, "sparse scan never rereads data prefix");
            }
            check(++steps < 200, "sparse GC scan progresses");
        }
        check(b.gc_status()->live == 1, "copy decrements source live count");
        b.cancel_gc();
        check(
            !b.gc_status() && b.read(900, 1) == byte_buffer(4096, 47),
            "cancelling a partial copy retains its durable version"
        );
        check(b.start_gc() && b.gc_status()->cursor == 0, "cancelled GC reconstructs a victim with a fresh scan");
        b.write(900, byte_buffer(4096, 51));
        b.discard(901, 1);
        *counts = {};
        step = b.step_gc(7, 1);
        check(
            step.reclaimed && !step.active && !step.scanned && !step.copied,
            "zero-live victim resets in a separate quantum"
        );
        check(!counts->read && !counts->written, "retirement performs no data copy");
        check(
            b.read(2, 1) == byte_buffer(4096, 49) && b.read(900, 1) == byte_buffer(4096, 51)
                && b.read(901, 1) == byte_buffer(4096),
            "interleaved overwrite and tombstone cannot be resurrected by GC"
        );
        b.scrub();
    }
    for (auto config : layouts)
    {
        for (auto sector : {512U, 4096U})
        {
            native_rig rig(config, sector, 6);
            auto a = block_array(rig, true);
            auto count =
                static_cast<std::uint32_t>(3 * (a->report_volume("block")[0].capacity / (1 + 4096 / sector)) / 2);
            auto b = std::make_unique<block_volume>(std::move(a), "block", count);
            std::vector<byte_buffer> oracle(count, byte_buffer(4096));
            std::size_t deferred = 0;
            std::size_t restarts = 0;
            std::size_t cancels = 0;
            for (unsigned operation = 0; operation < 160; ++operation)
            {
                auto lba = (operation * 5 + operation / 7) % count;
                byte_buffer value(4096, static_cast<std::uint8_t>(operation + 17));
                unsigned retries = 0;
                bool restarted = false;
                for (;;)
                {
                    auto previous = b->read(lba, 1);
                    bool done = operation % 5 ? b->try_write(lba, value) : b->try_discard(lba, 1);
                    if (done)
                    {
                        oracle[lba] = operation % 5 ? value : byte_buffer(4096);
                        break;
                    }
                    ++deferred;
                    check(b->read(lba, 1) == previous, "deferred mutation has no partial user data effect");
                    auto progress = b->step_gc(2, 1);
                    check(
                        progress.scanned <= 2 && progress.copied <= 1,
                        "pressure relief performs one bounded GC quantum"
                    );
                    if (progress.copied && operation % 3 == 0 && !restarted)
                    {
                        // A restart after a FLUSH: only the volatile GC cursor is lost (RFC 0023 2.3).
                        b->flush();
                        b.reset();
                        rig.restart();
                        b = std::make_unique<block_volume>(block_array(rig), "block");
                        ++restarts;
                        restarted = true;
                    }
                    check(++retries < 1000, "deferred write eventually obtains safe reserve");
                }
                if (b->gc_status() && operation % 3 == 0)
                {
                    b->flush();
                    b.reset();
                    rig.restart();
                    b = std::make_unique<block_volume>(block_array(rig), "block");
                    ++restarts;
                    check(!b->gc_status(), "restart reconstructs data authority independently of volatile GC cursor");
                }
                else if (b->gc_status() && operation % 7 == 0)
                {
                    b->cancel_gc();
                    ++cancels;
                }
                for (std::uint32_t i = 0; i < count; ++i)
                {
                    check(b->read(i, 1) == oracle[i], "pressure/restart/cancel retains independent logical oracle");
                }
            }
            check(deferred > 0, "pressure fixture must defer foreground writes");
            // Larger segments permit foreground progress before GC completes, which
            // deliberately abandons a cursor while its last empty zone is in use.
            total_restarts += restarts;
            std::cout << "  GC pressure sector=" << sector << " members=" << config.members << " deferrals=" << deferred
                      << " restarts=" << restarts << " cancels=" << cancels << '\n';
            b->scrub();
            b->flush();
            b.reset();
            for (std::uint32_t x = 0; x < config.members; ++x)
            {
                for (std::uint32_t y = x; y < config.members; ++y)
                {
                    if ((config.parity() == 1 && x != y) || (config.parity() == 2 && x == y))
                    {
                        continue;
                    }
                    rig.restart({x, y});
                    block_volume recovered(block_array(rig), "block");
                    for (std::uint32_t i = 0; i < count; ++i)
                    {
                        check(
                            recovered.read(i, 1) == oracle[i],
                            "incremental GC recovery survives maximum member loss"
                        );
                    }
                }
            }
        }
    }
    check(total_restarts > 0, "pressure matrix must reconstruct interrupted GC copy reserves");
    pool_rig rig({layouts[2], layouts[2]});
    std::shared_ptr<storage_pool> pool = storage_pool::create(rig.create(0), "gc-concurrent");
    pool->add_group(rig.create(1));
    pool->create_volume("block", 5);
    block_volume b(pool, "block", 12);
    std::atomic<bool> stop = false;
    std::exception_ptr writer_error;
    std::exception_ptr gc_error;
    std::thread writer(
        [&]
        {
            try
            {
                for (unsigned i = 0; i < 150; ++i)
                {
                    b.write(i % 12, byte_buffer(4096, static_cast<std::uint8_t>(i + 1)));
                }
            }
            catch (...)
            {
                writer_error = std::current_exception();
            }
            stop = true;
        }
    );
    std::thread gc(
        [&]
        {
            try
            {
                while (!stop)
                {
                    if (b.start_gc())
                    {
                        auto step = b.step_gc(3, 1);
                        require(step.scanned <= 3 && step.copied <= 1, errc::bounds, "GC work budget exceeded");
                    }
                    else
                    {
                        std::this_thread::yield();
                    }
                }
            }
            catch (...)
            {
                gc_error = std::current_exception();
            }
        }
    );
    writer.join();
    gc.join();
    if (writer_error)
    {
        std::rethrow_exception(writer_error);
    }
    if (gc_error)
    {
        std::rethrow_exception(gc_error);
    }
    for (unsigned i = 0; i < 12; ++i)
    {
        check(
            b.read(i, 1) == byte_buffer(4096, static_cast<std::uint8_t>((i < 6 ? 144 : 132) + i + 1)),
            "concurrent foreground and GC keep latest versions"
        );
    }
    b.scrub();
}
} // namespace tau::shora::test
