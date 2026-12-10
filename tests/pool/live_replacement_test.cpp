#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

namespace tau::shora::test
{
void live_pool_replacement_tests()
{
    for (auto config : layouts)
    {
        for (std::uint32_t target : {0U, 1U})
        {
            pool_rig rig({config, config});
            std::shared_ptr<storage_pool> pool = storage_pool::create(rig.create(0), "replacement-pool");
            pool->add_group(rig.create(1));
            pool->create_volume("block", 5);
            pool->create_volume("other", 1, pool->groups()[1 - target].id);
            // A policy group selects geometry/protection, not placement. Move the
            // independent volume explicitly when the allocator chose the target.
            if (pool->volumes().at("other").extents[0].group == target)
            {
                pool->begin_move("other", 0, pool->groups()[1 - target].id);
                finish_pool_move(*pool);
            }
            auto block = std::make_unique<block_volume>(pool, "block", 8);
            block->write(0, byte_buffer(std::size_t{8} * 4096, 31));
            pool->append("other", 0, byte_buffer(512, 37));
            auto original = pool->group_members(target);
            std::map<std::uint32_t, stripe_replacement> candidates;
            std::map<std::uint32_t, std::string> expected;
            for (std::uint32_t slot = 0; slot < config.parity(); ++slot)
            {
                auto id = "pool-replacement-" + std::to_string(target) + "-" + std::to_string(slot);
                auto md = std::make_shared<media_image>(id, rig.groups[target].metadata[slot]->bytes.size());
                auto data = std::make_shared<zoned_media_image>(id, rig.groups[target].data[slot]->geometry, 12);
                candidates.emplace(
                    slot,
                    stripe_replacement{
                        std::make_shared<memory_device>(md, rig.scheduler),
                        std::make_shared<memory_zoned_device>(data, rig.scheduler)
                    }
                );
                expected.emplace(slot, original.members[slot]);
                rig.groups[target].metadata.push_back(md);
                rig.groups[target].data.push_back(data);
            }
            pool->begin_move("other", 0, pool->groups()[target].id);
            rejects([&] { pool->begin_group_replacement(pool->sequence(), target, expected, candidates); });
            pool->cancel_move();
            auto sequence = pool->sequence();
            rejects([&] { pool->begin_group_replacement(sequence + 1, target, expected, candidates); });
            auto stale = expected;
            stale.begin()->second = "wrong-old-member";
            rejects([&] { pool->begin_group_replacement(sequence, target, stale, candidates); });
            auto foreign = candidates;
            foreign.begin()->second = {rig.groups[1 - target].md[0], rig.groups[1 - target].zd[0]};
            rejects([&] { pool->begin_group_replacement(sequence, target, expected, foreign); });
            check(
                block->writable() && pool->zone_writable("other", 0),
                "rejected replacement cannot fence active volumes"
            );
            pool->begin_group_replacement(sequence, target, expected, candidates);
            check(pool->group_rebuild_status(target).has_value(), "live group enrollment persists a job");
            rejects([&] { pool->begin_group_replacement(sequence, target, expected, candidates); });
            bool wrote = false;
            bool paused = false;
            bool progress_outside = false;
            unsigned steps = 0;
            unsigned writes = 0;
            while (auto job = pool->group_rebuild_status(target))
            {
                check(
                    block->read(7, 1) == byte_buffer(4096, 31) && pool->read("other", 0, 1) == byte_buffer(512, 37),
                    "reads survive roster/index transition"
                );
                if (!target)
                {
                    check(
                        pool->zone_writable("other", 0) == pool->group_writable(0),
                        "anchor metadata fence gates pool mutations"
                    );
                }
                else if (!progress_outside && pool->zone_writable("other", 0))
                {
                    pool->append("other", 0, byte_buffer(512, 43));
                    progress_outside = true;
                }
                if (block->writable())
                {
                    if (!paused)
                    {
                        rejects([&] { pool->begin_move("other", 0, pool->groups()[target].id); });
                        rejects([&] { pool->pause_group_rebuild(target, job->epoch + 1, true); });
                        pool->pause_group_rebuild(target, job->epoch, true);
                        auto events = rig.scheduler->events;
                        pool->pause_group_rebuild(target, job->epoch, true);
                        check(
                            rig.scheduler->events == events && !pool->step_group_rebuild(target, 4096),
                            "repeated pause and paused step are idempotent"
                        );
                        check(pool->group_rebuild_status(target)->paused, "replacement pause is visible");
                        pool->pause_group_rebuild(target, job->epoch, false);
                        paused = true;
                    }
                    // A finite foreground burst also changes copy candidates;
                    // completing a perpetually changing hot zone is a separate
                    // scheduling/latency guarantee, not a property of this API.
                    if (writes < 12)
                    {
                        block->write(0, byte_buffer(4096, 53));
                        block->discard(1, 1);
                        wrote = true;
                        ++writes;
                    }
                }
                pool->step_group_rebuild(target, 4096);
                check(++steps < 2000, "live pool replacement makes progress");
            }
            check(wrote && paused && (target == 0 || progress_outside), "foreground resumes before rebuild completion");
            check(pool->sequence() == sequence, "membership jobs preserve catalog sequence and volume UUIDs");
            rejects([&] { pool->begin_group_replacement(sequence, target, expected, candidates); });
            block->scrub();
            auto roster = pool->group_members(target).members;
            block->flush();
            block.reset();
            pool.reset();
            for (std::uint32_t a = 0; a < config.members; ++a)
            {
                for (std::uint32_t b = a; b < config.members; ++b)
                {
                    if (a != b && config.parity() < 2)
                    {
                        continue;
                    }
                    rig.restart({roster[a], roster[b]});
                    pool = rig.pool(2, false, false);
                    block = std::make_unique<block_volume>(pool, "block");
                    check(
                        block->read(0, 1) == byte_buffer(4096, 53) && block->read(1, 1) == byte_buffer(4096)
                            && block->read(7, 1) == byte_buffer(4096, 31),
                        "live replacement restores maximum-loss protection for translated data"
                    );
                    block.reset();
                    pool.reset();
                }
            }
        }
    }
}

void live_pool_replacement_concurrency()
{
    for (auto config : layouts)
    {
        for (std::uint32_t target : {0U, 1U})
        {
            pool_rig rig({config, config});
            std::shared_ptr<storage_pool> pool = storage_pool::create(rig.create(0), "concurrent-replacement");
            pool->add_group(rig.create(1));
            pool->create_volume("block", 5);
            block_volume block(pool, "block", 16);
            block.write(15, byte_buffer(4096, 97));
            const auto* id = "concurrent-target";
            auto md = std::make_shared<media_image>(id, rig.groups[target].metadata[0]->bytes.size());
            auto data = std::make_shared<zoned_media_image>(id, rig.groups[target].data[0]->geometry, 12);
            stripe_replacement candidate{
                std::make_shared<memory_device>(md, rig.scheduler),
                std::make_shared<memory_zoned_device>(data, rig.scheduler)
            };
            std::atomic<bool> start = false;
            std::atomic<bool> finished = false;
            std::atomic<bool> aborted = false;
            std::atomic<bool> enrolled = false;
            std::atomic<unsigned> writes = 0;
            std::exception_ptr writer_error;
            std::exception_ptr reader_error;
            std::exception_ptr gc_error;
            std::exception_ptr rebuild_error;
            std::thread writer(
                [&]
                {
                    try
                    {
                        while (!start)
                        {
                            std::this_thread::yield();
                        }
                        for (unsigned i = 0; i < 120 && !aborted;)
                        {
                            if (i == 2)
                            {
                                while (!enrolled && !aborted)
                                {
                                    std::this_thread::yield();
                                }
                            }
                            if (aborted)
                            {
                                break;
                            }
                            try
                            {
                                if (block.try_write(i % 12, byte_buffer(4096, static_cast<std::uint8_t>(i + 1))))
                                {
                                    ++i;
                                    ++writes;
                                }
                                else
                                {
                                    block.step_gc(3, 1);
                                }
                            }
                            catch (const error& e)
                            {
                                if (e.code != errc::read_only)
                                {
                                    throw;
                                }
                            }
                            std::this_thread::yield();
                        }
                    }
                    catch (...)
                    {
                        writer_error = std::current_exception();
                    }
                    finished = true;
                }
            );
            std::thread reader(
                [&]
                {
                    try
                    {
                        while (!start)
                        {
                            std::this_thread::yield();
                        }
                        for (unsigned i = 0; i < 500; ++i)
                        {
                            require(
                                block.read(15, 1) == byte_buffer(4096, 97),
                                errc::corrupt,
                                "replacement changed acknowledged data"
                            );
                        }
                    }
                    catch (...)
                    {
                        reader_error = std::current_exception();
                    }
                }
            );
            std::thread gc(
                [&]
                {
                    try
                    {
                        while (!start)
                        {
                            std::this_thread::yield();
                        }
                        while (!finished)
                        {
                            try
                            {
                                if (block.writable() && block.start_gc())
                                {
                                    block.step_gc(3, 1);
                                }
                            }
                            catch (const error& e)
                            {
                                if (e.code != errc::read_only)
                                {
                                    throw;
                                }
                            }
                            std::this_thread::yield();
                        }
                    }
                    catch (...)
                    {
                        gc_error = std::current_exception();
                    }
                }
            );
            start = true;
            try
            {
                while (writes < 2 && !finished)
                {
                    std::this_thread::yield();
                }
                pool->begin_group_replacement(
                    pool->sequence(),
                    target,
                    {{0, pool->group_members(target).members[0]}},
                    {{0, candidate}}
                );
                enrolled = true;
                unsigned steps = 0;
                while (pool->group_rebuild_status(target))
                {
                    pool->step_group_rebuild(target, 4096);
                    // Do not let a fast rebuild finish before the writer has
                    // actually committed during this enrolled job.
                    if (block.writable())
                    {
                        while (writes < 3 && !finished)
                        {
                            std::this_thread::yield();
                        }
                    }
                    require(++steps < 10000, errc::resource, "finite replacement workload did not complete");
                    std::this_thread::yield();
                }
            }
            catch (...)
            {
                rebuild_error = std::current_exception();
                aborted = true;
            }
            writer.join();
            reader.join();
            gc.join();
            for (const auto& error : {writer_error, reader_error, gc_error, rebuild_error})
            {
                if (error)
                {
                    std::rethrow_exception(error);
                }
            }
            check(writes == 120, "replacement and GC permit complete foreground burst");
            for (unsigned i = 0; i < 12; ++i)
            {
                check(
                    block.read(i, 1) == byte_buffer(4096, static_cast<std::uint8_t>(109 + i)),
                    "replacement retains latest concurrent version"
                );
            }
            check(block.read(15, 1) == byte_buffer(4096, 97), "replacement preserves independent reads");
            block.scrub();
        }
    }
}

void live_pool_replacement_restarts()
{
    std::size_t scenarios = 0;
    for (auto config : layouts)
    {
        for (std::uint32_t target : {0U, 1U})
        {
            pool_rig rig({config, config});
            std::shared_ptr<storage_pool> pool = storage_pool::create(rig.create(0), "restart-replacement");
            pool->add_group(rig.create(1));
            pool->create_volume("block", 5);
            block_volume block(pool, "block", 8);
            block.write(0, byte_buffer(std::size_t{8} * 4096, 61));
            block.discard(1, 1);
            block.flush(); // translated data survives a restart once flushed (RFC 0023 2.3)
            std::map<std::uint32_t, stripe_replacement> candidates;
            std::map<std::uint32_t, std::string> expected;
            for (std::uint32_t slot = 0; slot < config.parity(); ++slot)
            {
                auto id = "restart-target-" + std::to_string(slot);
                auto md = std::make_shared<media_image>(id, rig.groups[target].metadata[slot]->bytes.size());
                auto data = std::make_shared<zoned_media_image>(id, rig.groups[target].data[slot]->geometry, 12);
                candidates.emplace(
                    slot,
                    stripe_replacement{
                        std::make_shared<memory_device>(md, rig.scheduler),
                        std::make_shared<memory_zoned_device>(data, rig.scheduler)
                    }
                );
                expected.emplace(slot, pool->group_members(target).members[slot]);
                rig.groups[target].metadata.push_back(md);
                rig.groups[target].data.push_back(data);
            }
            pool->begin_group_replacement(pool->sequence(), target, expected, candidates);
            unsigned steps = 0;
            do
            {
                // Copy only durable media, abandoning every open adapter, cached
                // page and in-memory scan cursor in the independent restart.
                pool_rig cut(rig);
                std::vector<std::shared_ptr<stripe_array>> arrays;
                for (std::uint32_t g = 0; g < 2; ++g)
                {
                    auto store = checkpoint_store::assemble(cut.groups[g].md);
                    if (!store.healthy() || store.maintenance())
                    {
                        if (!store.maintenance())
                        {
                            store.begin_repair();
                        }
                        complete_maintenance(store);
                    }
                    auto array = std::make_shared<stripe_array>(std::move(store), cut.groups[g].zd);
                    while (!array->prepare_index_step())
                    {
                    }
                    arrays.push_back(std::move(array));
                }
                auto reopened = std::make_shared<storage_pool>(std::move(arrays));
                block_volume recovered(reopened, "block");
                check(
                    recovered.read(0, 1) == byte_buffer(4096, 61) && recovered.read(1, 1) == byte_buffer(4096)
                        && recovered.read(7, 1) == byte_buffer(4096, 61),
                    "interrupted pool enrollment and index reconstruction preserve acknowledged data"
                );
                unsigned remaining = 0;
                while (reopened->group_rebuild_status(target))
                {
                    reopened->step_group_rebuild(target, 4096);
                    require(++remaining < 2000, errc::resource, "restarted pool rebuild did not complete");
                }
                check(recovered.writable(), "resumed membership restores writable translated map");
                recovered.write(2, byte_buffer(4096, 73));
                recovered.scrub();
                check(
                    recovered.read(2, 1) == byte_buffer(4096, 73),
                    "restarted replacement permits a new durable write"
                );
                ++scenarios;
                if (!pool->group_rebuild_status(target))
                {
                    break;
                }
                pool->step_group_rebuild(target, 4096);
                require(++steps < 2000, errc::resource, "pool rebuild restart fixture did not complete");
            } while (true);
        }
    }
    std::cout << "  " << scenarios << " pool replacement durable-step restart scenarios\n";
}

void live_pool_replacement_enrollment_faults()
{
    std::size_t scenarios = 0;
    for (auto config : layouts)
    {
        for (std::uint32_t target : {0U, 1U})
        {
            pool_rig base({config, config});
            {
                std::shared_ptr<storage_pool> pool = storage_pool::create(base.create(0), "enrollment-faults");
                pool->add_group(base.create(1));
                pool->create_volume("block", 5);
                block_volume block(pool, "block", 8);
                block.write(0, byte_buffer(std::size_t{8} * 4096, 67));
                block.discard(1, 1);
                block.flush();
            }
            auto enroll = [&](pool_rig& rig, const std::optional<fault_plan>& plan)
            {
                std::shared_ptr<storage_pool> pool = rig.pool();
                block_volume block(pool, "block");
                std::map<std::uint32_t, stripe_replacement> candidates;
                std::map<std::uint32_t, std::string> expected;
                for (std::uint32_t slot = 0; slot < config.parity(); ++slot)
                {
                    auto id = "fault-target-" + std::to_string(slot);
                    auto md = std::make_shared<media_image>(id, rig.groups[target].metadata[slot]->bytes.size());
                    auto data = std::make_shared<zoned_media_image>(id, rig.groups[target].data[slot]->geometry, 12);
                    candidates.emplace(
                        slot,
                        stripe_replacement{
                            std::make_shared<memory_device>(md, rig.scheduler),
                            std::make_shared<memory_zoned_device>(data, rig.scheduler)
                        }
                    );
                    expected.emplace(slot, pool->group_members(target).members[slot]);
                    rig.groups[target].metadata.push_back(md);
                    rig.groups[target].data.push_back(data);
                }
                rig.scheduler->events = 0;
                rig.scheduler->trace.clear();
                rig.scheduler->plan = plan;
                pool->begin_group_replacement(pool->sequence(), target, expected, candidates);
            };
            pool_rig control(base);
            enroll(control, {});
            auto events = control.scheduler->events;
            for (auto fault :
                 {fault_kind::crash_before,
                  fault_kind::crash_after,
                  fault_kind::torn,
                  fault_kind::dropped,
                  fault_kind::io_error})
            {
                for (std::size_t point = 0; point <= events; ++point)
                {
                    pool_rig cut(base);
                    bool ack = false;
                    try
                    {
                        enroll(cut, fault_plan{point, fault, 511});
                        ack = true;
                    }
                    catch (const power_cut_event&)
                    {
                    }
                    catch (const error& e)
                    {
                        check(e.code == errc::io, "expected enrollment I/O fault");
                    }
                    cut.restart();
                    std::vector<std::shared_ptr<stripe_array>> arrays;
                    for (std::uint32_t g = 0; g < 2; ++g)
                    {
                        auto store = checkpoint_store::assemble(cut.groups[g].md);
                        if (!store.healthy() || store.maintenance())
                        {
                            if (!store.maintenance())
                            {
                                store.begin_repair();
                            }
                            complete_maintenance(store);
                        }
                        auto array = std::make_shared<stripe_array>(std::move(store), cut.groups[g].zd);
                        while (!array->prepare_index_step())
                        {
                        }
                        arrays.push_back(std::move(array));
                    }
                    auto pool = std::make_shared<storage_pool>(std::move(arrays));
                    block_volume block(pool, "block");
                    check(
                        !ack || pool->group_rebuild_status(target).has_value(),
                        "acknowledged pool enrollment retains durable job"
                    );
                    check(
                        block.read(0, 1) == byte_buffer(4096, 67) && block.read(1, 1) == byte_buffer(4096)
                            && block.read(7, 1) == byte_buffer(4096, 67),
                        "failed enrollment preserves prior acknowledged translated data"
                    );
                    unsigned steps = 0;
                    while (pool->group_rebuild_status(target))
                    {
                        pool->step_group_rebuild(target, 4096);
                        require(++steps < 2000, errc::resource, "faulted enrollment did not resume");
                    }
                    block.write(2, byte_buffer(4096, 79));
                    block.scrub();
                    check(block.read(2, 1) == byte_buffer(4096, 79), "faulted enrollment recovers writable mapping");
                    ++scenarios;
                }
            }
        }
    }
    std::cout << "  " << scenarios << " pool replacement enrollment persistence-fault scenarios\n";
}
} // namespace tau::shora::test
