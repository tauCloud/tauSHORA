#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

namespace tau::shora::test
{
void pool_block_tests()
{
    for (auto config : layouts)
    {
        for (auto sector : {512U, 4096U})
        {
            pool_rig rig({config, config}, sector == 512 ? 160 : 48, sector);
            std::shared_ptr<storage_pool> pool = storage_pool::create(rig.create(0), "translated-pool");
            pool->add_group(rig.create(1));
            pool->create_volume("metadata", 5);
            pool->create_volume("data", 2);
            auto block = std::make_unique<block_volume>(pool, "metadata", 12);
            check(block->writable() && block->blocks() == 12, "pool block exposes writable translation");
            auto target = pool->groups()[1].id;
            rejects([&] { block_volume duplicate(pool, "metadata"); });
            rejects([&] { pool->write("metadata", 0, byte_buffer(sector)); });
            rejects([&] { pool->append("metadata", 1, byte_buffer(sector)); });
            rejects([&] { pool->manage("metadata", 0, zone_op::reset); });
            rejects([&] { pool->grow_volume("metadata", 1); });
            rejects([&] { pool->begin_move("metadata", 0, target); });
            auto data_lease = pool->acquire_volume("data");
            auto wrong = std::make_shared<int>(0);
            std::shared_ptr<void> forged(wrong, data_lease.get());
            rejects([&] { pool->append("data", 0, byte_buffer(sector), forged); });
            rejects([&] { pool->append("metadata", 0, byte_buffer(sector), data_lease); });
            rejects([&] { pool->grow_volume("data", 1); });
            std::vector<byte_buffer> oracle(12, byte_buffer(4096));
            std::exception_ptr first_error;
            std::exception_ptr second_error;
            std::thread writer(
                [&]
                {
                    try
                    {
                        for (unsigned i = 0; i < 140; ++i)
                        {
                            auto lba = i % 12;
                            oracle[lba] = byte_buffer(4096, static_cast<std::uint8_t>(i + 11));
                            if (i % 7 == 0)
                            {
                                block->discard(lba, 1);
                                oracle[lba] = byte_buffer(4096);
                            }
                            else
                            {
                                block->write(lba, oracle[lba]);
                            }
                            if (i % 11 == 0)
                            {
                                block->gc();
                            }
                        }
                    }
                    catch (...)
                    {
                        first_error = std::current_exception();
                    }
                }
            );
            std::thread other(
                [&]
                {
                    try
                    {
                        for (unsigned i = 0; i < 16; ++i)
                        {
                            pool->append("data", 0, byte_buffer(sector, static_cast<std::uint8_t>(31 + i)), data_lease);
                        }
                    }
                    catch (...)
                    {
                        second_error = std::current_exception();
                    }
                }
            );
            writer.join();
            other.join();
            if (first_error)
            {
                std::rethrow_exception(first_error);
            }
            if (second_error)
            {
                std::rethrow_exception(second_error);
            }
            for (unsigned i = 0; i < 12; ++i)
            {
                check(
                    block->read(i, 1) == oracle[i],
                    "pool translation GC preserves independent latest-version oracle"
                );
            }
            for (unsigned i = 0; i < 16; ++i)
            {
                check(
                    pool->read("data", i, 1) == byte_buffer(sector, static_cast<std::uint8_t>(31 + i)),
                    "pool zoned writes proceed during translated GC"
                );
            }
            block->flush();
            block->scrub();
            block.reset();
            data_lease.reset();
            auto original = pool->volumes().at("metadata");
            for (auto zone : {0U, 4U})
            {
                auto group = pool->volumes().at("metadata").extents[zone].group;
                pool->begin_move("metadata", zone, pool->groups()[1 - group].id);
                rejects([&] { block_volume during_move(pool, "metadata"); });
                pool->step_move(4096);
                pool->pause_move(true);
                pool.reset();
                rig.restart();
                pool = rig.pool();
                rejects([&] { block_volume paused_move(pool, "metadata"); });
                pool->pause_move(false);
                finish_pool_move(*pool);
                block = std::make_unique<block_volume>(pool, "metadata");
                for (unsigned i = 0; i < 12; ++i)
                {
                    check(
                        block->read(i, 1) == oracle[i],
                        "pool block recovers after interrupted header/data zone migration"
                    );
                }
                block.reset();
            }
            check(
                pool->volumes().at("metadata").uuid == original.uuid,
                "translation migration preserves pool volume UUID"
            );
            pool.reset();
            std::vector<std::set<std::uint32_t>> losses;
            for (std::uint32_t a = 0; a < config.members; ++a)
            {
                if (config.parity() == 1)
                {
                    losses.push_back({a});
                }
                else
                {
                    for (std::uint32_t b = a + 1; b < config.members; ++b)
                    {
                        losses.push_back({a, b});
                    }
                }
            }
            for (const auto& first : losses)
            {
                for (const auto& second : losses)
                {
                    std::set<std::string> missing;
                    for (auto i : first)
                    {
                        missing.insert(rig.groups[0].metadata[i]->identity);
                    }
                    for (auto i : second)
                    {
                        missing.insert(rig.groups[1].metadata[i]->identity);
                    }
                    rig.restart(missing);
                    pool = rig.pool();
                    block = std::make_unique<block_volume>(pool, "metadata");
                    check(!block->writable(), "independently degraded pool block is read-only");
                    for (unsigned i = 0; i < 12; ++i)
                    {
                        check(
                            block->read(i, 1) == oracle[i],
                            "pool block survives every independent maximum-loss combination"
                        );
                    }
                    rejects([&] { block->write(0, byte_buffer(4096)); });
                    block.reset();
                    pool.reset();
                }
            }
            rig.restart();
            pool = rig.pool();
            block = std::make_unique<block_volume>(pool, "metadata");
            block->write(3, byte_buffer(4096, 211));
            check(
                block->read(3, 1) == byte_buffer(4096, 211),
                "pool translation resumes healthy writes after reassembly"
            );
        }
    }
}

void pool_block_faults(bool packed)
{
    std::size_t scenarios = 0;
    for (auto config : layouts)
    {
        pool_rig base({config, config}, 160);
        {
            std::shared_ptr<storage_pool> p = storage_pool::create(base.create(0), "block-faults");
            // Allocation prefers the group with the fewest zones: with "filler" in group 0, four of the
            // translated segments land in group 1, so most mutations write across groups (RFC 0023 5.4).
            p->create_volume("filler", 3);
            p->add_group(base.create(1));
            p->create_volume("metadata", 5);
            p->create_volume("other", 1);
            p->append("other", 0, byte_buffer(512, 99));
            block_volume b(p, "metadata", 12, packed);
            b.write(0, byte_buffer(std::size_t{12} * 4096, 31));
            b.write(0, byte_buffer(4096, 37));
            b.discard(1, 1);
            b.flush();
        }
        for (unsigned operation = 0; operation < 3; ++operation)
        {
            // A translated mutation is durable once a FLUSH completes after it (RFC 0023 2.3); until
            // then the block holds its old or its new value.
            auto act = [&](block_volume& b, bool& ack)
            {
                if (!operation)
                {
                    check(b.gc(), "pool translation fixture needs GC");
                }
                else if (operation == 1)
                {
                    b.write(2, byte_buffer(4096, 41));
                }
                else
                {
                    b.discard(2, 1);
                }
                // The D8 build acknowledges the mutation itself as durable (F9, RFC 0023 2.5).
                if constexpr (per_request_durability)
                {
                    ack = true;
                }
                b.flush();
            };
            pool_rig control(base);
            {
                std::shared_ptr<storage_pool> p = control.pool();
                block_volume b(p, "metadata");
                bool control_ack = false;
                act(b, control_ack);
            }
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
                    {
                        std::shared_ptr<storage_pool> p = cut.pool();
                        block_volume b(p, "metadata");
                        cut.scheduler->plan = fault_plan{point, fault, 511};
                        try
                        {
                            act(b, ack);
                            ack = true;
                        }
                        catch (const power_cut_event&)
                        {
                        }
                        catch (const error& e)
                        {
                            check(e.code == errc::io, "expected pool translation I/O fault");
                        }
                        if (!ack)
                        {
                            rejects([&] { b.write(0, byte_buffer(4096)); });
                        }
                    }
                    for (bool loss : {false, true})
                    {
                        std::set<std::string> missing;
                        if (loss)
                        {
                            for (std::size_t g = 0; g < 2; ++g)
                            {
                                for (std::uint32_t j = 0; j < config.parity(); ++j)
                                {
                                    missing.insert(cut.groups[g].metadata[(point + g + j) % config.members]->identity);
                                }
                            }
                        }
                        cut.restart(missing);
                        std::shared_ptr<storage_pool> p = cut.pool(2, false, false);
                        block_volume b(p, "metadata");
                        {
                            check(
                                b.recovery_stats().checkpointed && b.recovery_stats().records_read <= 32,
                                "pool fault recovery reads at most one append"
                            );
                        }
                        check(
                            b.read(0, 1) == byte_buffer(4096, 37) && b.read(1, 1) == byte_buffer(4096)
                                && b.read(3, 1) == byte_buffer(4096, 31),
                            "pool GC crash preserves versions and tombstones"
                        );
                        auto value = b.read(2, 1);
                        auto newer = byte_buffer(4096, operation == 2 ? 0 : 41);
                        check(
                            value == byte_buffer(4096, 31) || (operation && value == newer),
                            "pool block crash yields old or new block"
                        );
                        if (ack && operation)
                        {
                            check(value == newer, "flushed pool block survives crash and independent losses");
                        }
                        check(
                            p->read("other", 0, 1) == byte_buffer(512, 99),
                            "pool block crash isolates another volume"
                        );
                        ++scenarios;
                    }
                    cut.restart();
                    std::shared_ptr<storage_pool> p = cut.pool(2, true);
                    block_volume b(p, "metadata");
                    for (unsigned n = 0; n < 4; ++n)
                    {
                        b.write(3, byte_buffer(4096, static_cast<std::uint8_t>(51 + n)));
                    }
                    check(
                        b.read(1, 1) == byte_buffer(4096) && b.read(3, 1) == byte_buffer(4096, 54),
                        "pool block resumes after interrupted GC"
                    );
                }
            }
        }
    }
    std::cout << "  " << scenarios << " pool block write/discard/GC crash and independent-group-loss scenarios\n";
}

void physical_block_tests()
{
    for (auto config : layouts)
    {
        for (auto sector : {512U, 4096U})
        {
            native_rig rig(config, sector, 6);
            auto array = block_array(rig, true);
            auto count =
                static_cast<std::uint32_t>(3 * (array->report_volume("block")[0].capacity / (1 + 4096 / sector)) / 2);
            std::vector<byte_buffer> oracle(count, byte_buffer(4096));
            auto block = std::make_unique<block_volume>(std::move(array), "block", count);
            check(
                block->blocks() == count && block->read(0, 1) == byte_buffer(4096),
                "fresh translated blocks read zero"
            );
            rejects([&] { block->write(0, byte_buffer(512)); });
            rejects([&] { block->read(count, 1); });
            // Fill every admitted block, then churn at maximum logical occupancy.
            for (std::uint32_t i = 0; i < count; ++i)
            {
                oracle[i] = byte_buffer(4096, 101);
                block->write(i, oracle[i]);
            }
            std::mt19937 rng(9182); // NOLINT(bugprone-random-generator-seed): fixed seeds reproduce failures
            for (unsigned step = 0; step < 90; ++step)
            {
                auto lba = rng() % count;
                if (step % 5 == 0)
                {
                    block->discard(lba, 1);
                    oracle[lba] = byte_buffer(4096);
                }
                else
                {
                    oracle[lba] = byte_buffer(4096, static_cast<std::uint8_t>(step));
                    block->write(lba, oracle[lba]);
                }
                if (step % 9 == 0)
                {
                    block->gc();
                }
                if (step % 13 == 0)
                {
                    block->flush();
                    block.reset();
                    rig.restart();
                    block = std::make_unique<block_volume>(block_array(rig), "block");
                }
                for (unsigned i = 0; i < count; ++i)
                {
                    check(block->read(i, 1) == oracle[i], "physical block overwrite/discard/GC independent oracle");
                }
            }
            block->scrub();
            block->flush();
            block.reset();
            for (std::uint32_t member = 0; member < config.members; ++member)
            {
                rig.restart({member});
                block_volume degraded(block_array(rig), "block");
                check(!degraded.writable(), "degraded block volume is read-only");
                for (unsigned i = 0; i < count; ++i)
                {
                    check(degraded.read(i, 1) == oracle[i], "HDD-only block reconstruction with member loss");
                }
                rejects([&] { degraded.write(0, byte_buffer(4096)); });
            }
        }
    }
}

void physical_block_faults(bool with_cache)
{
    std::size_t scenarios = 0;
    for (auto config : layouts)
    {
        native_rig base(config, 512, 6);
        {
            block_volume b(block_array(base, true), "block", 4);
            b.write(0, byte_buffer(std::size_t{4} * 4096, 31));
            b.write(0, byte_buffer(4096, 37));
            b.discard(1, 1);
            b.flush();
        }
        for (unsigned operation = 0; operation < 3; ++operation)
        {
            // Flushed mutations survive; an unflushed one leaves the old or the new value (2.3).
            auto act = [&](block_volume& b, bool& ack)
            {
                if (!operation)
                {
                    check(b.gc(), "fixture must need physical GC");
                }
                else if (operation == 1)
                {
                    b.write(2, byte_buffer(4096, 41));
                }
                else
                {
                    b.discard(2, 1);
                }
                // The D8 build acknowledges the mutation itself as durable (F9, RFC 0023 2.5).
                if constexpr (per_request_durability)
                {
                    ack = true;
                }
                b.flush();
            };
            native_rig control(base);
            {
                cache_rig cache;
                block_volume b(block_array(control), "block");
                if (with_cache)
                {
                    b.set_cache(cache.cache);
                }
                bool control_ack = false;
                act(b, control_ack);
            }
            auto events = control.metadata.scheduler->events;
            for (auto fault :
                 {fault_kind::crash_before,
                  fault_kind::crash_after,
                  fault_kind::torn,
                  fault_kind::dropped,
                  fault_kind::io_error})
            {
                for (std::size_t point = 0; point <= events; ++point)
                {
                    native_rig cut(base);
                    bool ack = false;
                    {
                        cache_rig cache;
                        block_volume b(block_array(cut), "block");
                        if (with_cache)
                        {
                            b.set_cache(cache.cache);
                            cache.media->online = point % 3 != 0;
                        }
                        cut.metadata.scheduler->plan = fault_plan{point, fault, 511};
                        try
                        {
                            act(b, ack);
                            ack = true;
                        }
                        catch (const power_cut_event&)
                        {
                        }
                        catch (const error& e)
                        {
                            check(e.code == errc::io, "expected injected translation I/O error");
                        }
                        if (!ack)
                        {
                            rejects([&] { b.write(0, byte_buffer(4096)); });
                        }
                    }
                    std::vector<std::set<std::uint32_t>> losses{{}};
                    for (std::uint32_t a = 0; a < config.members; ++a)
                    {
                        losses.push_back({a});
                        if (config.parity() == 2)
                        {
                            for (std::uint32_t c = a + 1; c < config.members; ++c)
                            {
                                losses.push_back({a, c});
                            }
                        }
                    }
                    for (const auto& missing : losses)
                    {
                        cut.restart(missing);
                        block_volume b(block_array(cut), "block");
                        check(
                            b.read(0, 1) == byte_buffer(4096, 37) && b.read(1, 1) == byte_buffer(4096)
                                && b.read(3, 1) == byte_buffer(4096, 31),
                            "GC crash preserves old writes and tombstones"
                        );
                        auto value = b.read(2, 1);
                        auto newer = byte_buffer(4096, operation == 2 ? 0 : 41);
                        check(
                            value == byte_buffer(4096, 31) || (operation && value == newer),
                            "translation crash exposes old or new block"
                        );
                        if (ack && operation)
                        {
                            check(value == newer, "flushed translated mutation survives member loss");
                        }
                        ++scenarios;
                    }
                    cut.restart();
                    auto store = checkpoint_store::assemble(cut.metadata.devices);
                    if (!store.healthy())
                    {
                        store.begin_repair();
                        complete_maintenance(store);
                    }
                    block_volume resumed(std::make_unique<stripe_array>(std::move(store), cut.devices), "block");
                    // Repeated GC after an interrupted copy must restore reserve
                    // without resurrecting a discarded older record.
                    for (unsigned n = 0; n < 8; ++n)
                    {
                        resumed.write(3, byte_buffer(4096, static_cast<std::uint8_t>(51 + n)));
                    }
                    check(
                        resumed.read(1, 1) == byte_buffer(4096) && resumed.read(3, 1) == byte_buffer(4096, 58),
                        "translation continues after interrupted GC"
                    );
                    resumed.scrub();
                }
            }
        }
    }
    std::cout << "  " << scenarios << " physical block overwrite/discard/GC crash/member-loss scenarios\n";
}
} // namespace tau::shora::test
