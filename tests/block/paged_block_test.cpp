#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

namespace tau::shora::test
{
void offline_translated_growth()
{
    for (bool pooled : {false, true})
    {
        {
            pool_rig rig({layouts.front()});
            const byte_buffer payload(4096, 73);
            if (pooled)
            {
                std::shared_ptr<storage_pool> pool = storage_pool::create(rig.create(0), "pool");
                pool->create_volume("v", 4);
                block_volume block(pool, "v", 4);
                block.write(1, payload);
                block.flush();
            }
            else
            {
                auto array = rig.create(0);
                array->create_volume("v", 4);
                block_volume block(array, "v", 4);
                block.write(1, payload);
                block.flush();
            }
            rig.restart();
            if (pooled)
            {
                std::shared_ptr<storage_pool> pool = rig.pool(1);
                // Opening writes only the recovery checkpoint (RFC 0023 J4).
                const auto opened = rig.scheduler->events;
                rejects([&] { pool->grow_volume("v", 1); });
                check(
                    rig.scheduler->events == opened,
                    "offline pool growth refused before allocation or catalog writes"
                );
            }
            else
            {
                auto array = rig.open(0);
                const auto opened = rig.scheduler->events;
                rejects([&] { array->grow_volume("v", 1); });
                check(rig.scheduler->events == opened, "offline native growth refused before publication");
            }
            rig.restart();
            if (pooled)
            {
                std::shared_ptr<storage_pool> pool = rig.pool(1);
                block_volume block(pool, "v");
                check(
                    block.blocks() == 4 && block.read(1, 1) == payload,
                    "translated pool geometry and data survive refusal"
                );
            }
            else
            {
                block_volume block(rig.open(0), "v");
                check(
                    block.blocks() == 4 && block.read(1, 1) == payload,
                    "translated array geometry and data survive refusal"
                );
            }
        }
    }
    // A nonempty first sector on an ordinary zoned volume still permits growth.
    pool_rig rig({layouts.front(), layouts.front()});
    auto native = rig.create(1);
    native->create_volume("raw", 4);
    const byte_buffer data(512, 93);
    native->append_volume("raw", 0, data);
    native->grow_volume("raw", 1);
    check(
        native->report_volume("raw").size() == 5 && native->read_volume("raw", 0, 1) == data,
        "nonempty raw native volume grows with data intact"
    );
    auto pool = storage_pool::create(rig.create(0), "pool");
    pool->create_volume("raw", 4);
    pool->append("raw", 0, data);
    pool->grow_volume("raw", 1);
    check(
        pool->report_volume("raw").size() == 5 && pool->read("raw", 0, 1) == data,
        "nonempty raw pool volume grows with data intact"
    );
}

void paged_block_tests()
{
    {
        pool_rig rig({layouts.front()});
        auto array = rig.create(0);
        array->create_volume("spare", 4);
        rejects([&] { block_volume huge(array, "spare", 4, true, UINT32_MAX); });
        check(!array->has_index("block/spare"), "oversized map reserve refused before index creation");
        {
            block_volume block(array, "spare", 4, true, 1);
            check(array->index_stats("block/spare").total_pages == 34 + 256, "one extra MiB of free index slots");
            block.write(2, byte_buffer(4096, 0x41));
            block.flush();
        }
        array.reset();
        rig.restart();
        block_volume reopened(rig.open(0), "spare");
        check(reopened.read(2, 1) == byte_buffer(4096, 0x41), "reserved map reopens without format options");
    }

    for (auto config : layouts)
    {
        for (auto sector : {512U, 4096U})
        {
            native_rig rig(config, sector, 6);
            std::vector<byte_buffer> oracle(4, byte_buffer(4096));
            auto block = std::make_unique<block_volume>(block_array(rig, true), "block", 4);
            check(
                block->map_stats().has_value() && block->map_stats()->entries == 0,
                "physical block uses HDD paged mapping"
            );
            for (unsigned round = 0; round < 35; ++round)
            {
                auto lba = round % 4;
                if (round % 5)
                {
                    oracle[lba] = byte_buffer(4096, static_cast<std::uint8_t>(round + 1));
                    block->write(lba, oracle[lba]);
                }
                else
                {
                    block->discard(lba, 1);
                    oracle[lba] = byte_buffer(4096);
                }
                if (round % 7 == 0)
                {
                    block->flush();
                    block.reset();
                    rig.restart();
                    block = std::make_unique<block_volume>(block_array(rig), "block");
                }
                {
                    check(
                        block->recovery_stats().checkpointed && block->recovery_stats().records_read == 0,
                        "clean checkpointed restart skips historical records"
                    );
                }
                for (unsigned i = 0; i < 4; ++i)
                {
                    check(block->read(i, 1) == oracle[i], "paged block oracle under GC and HDD-only restart");
                }
                check(block->map_stats()->cached_pages <= 64, "real block path keeps bounded mapping cache");
            }
            block->scrub();
            block->flush();
            block.reset();
            for (std::uint32_t a = 0; a < config.members; ++a)
            {
                for (std::uint32_t b = a; b < config.members; ++b)
                {
                    if (a != b && config.parity() < 2)
                    {
                        continue;
                    }
                    rig.restart({a, b});
                    block_volume recovered(block_array(rig), "block");
                    check(!recovered.writable(), "paged block is read-only after member loss");
                    for (unsigned i = 0; i < 4; ++i)
                    {
                        check(
                            recovered.read(i, 1) == oracle[i],
                            "paged block maximum member loss preserves logical data"
                        );
                    }
                }
            }
        }
    }
    for (auto config : layouts)
    {
        pool_rig rig({config, config}, 256);
        std::vector<byte_buffer> oracle(12, byte_buffer(4096));
        {
            auto pool = storage_pool::create(rig.create(0), "paged-pool");
            pool->add_group(rig.create(1));
            pool->create_volume("block", 4);
            auto shared = std::shared_ptr<storage_pool>(std::move(pool));
            block_volume block(shared, "block", 12);
            for (unsigned round = 0; round < 60; ++round)
            {
                auto lba = round % 12;
                oracle[lba] = byte_buffer(4096, static_cast<std::uint8_t>(round + 11));
                block.write(lba, oracle[lba]);
                if (round % 4 == 0)
                {
                    block.discard(lba, 1);
                    oracle[lba] = byte_buffer(4096);
                }
            }
            block.scrub();
            check(block.map_stats()->entries == 12, "multi-group block uses anchor's protected map");
            block.flush();
        }
        rig.restart();
        {
            std::shared_ptr<storage_pool> pool = rig.pool();
            block_volume block(pool, "block");
            {
                check(block.recovery_stats().records_read == 0, "clean pool recovery skips historical data");
            }
            for (unsigned i = 0; i < 12; ++i)
            {
                check(block.read(i, 1) == oracle[i], "multi-group paged map survives HDD-only reopen");
            }
            block.scrub();
        }
    }
}

void paged_block_faults(bool packed)
{
    std::size_t scenarios = 0;
    for (auto config : layouts)
    {
        native_rig base(config, 512, 6);
        {
            block_volume block(block_array(base, true), "block", 4, packed);
            block.write(0, byte_buffer(std::size_t{4} * 4096, 31));
            block.write(0, byte_buffer(4096, 37));
            block.discard(1, 1);
            block.flush();
        }
        for (unsigned operation = 0; operation < 3; ++operation)
        {
            // A translated mutation is durable once a FLUSH completes after it (RFC 0023 2.3); until
            // then the block holds its old or its new value.
            auto act = [&](block_volume& b, bool& ack)
            {
                if (!operation)
                {
                    b.write(2, byte_buffer(4096, 41));
                }
                else if (operation == 1)
                {
                    b.discard(2, 1);
                }
                else
                {
                    b.gc();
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
                block_volume block(block_array(control), "block");
                bool control_ack = false;
                act(block, control_ack);
            }
            auto events = control.metadata.scheduler->events;
            std::vector<std::set<std::uint32_t>> losses{{}};
            for (std::uint32_t a = 0; a < config.members; ++a)
            {
                losses.push_back({a});
                if (config.parity() == 2)
                {
                    for (std::uint32_t b = a + 1; b < config.members; ++b)
                    {
                        losses.push_back({a, b});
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
                    native_rig cut(base);
                    bool ack = false;
                    {
                        block_volume block(block_array(cut), "block");
                        cut.metadata.scheduler->plan = fault_plan{point, fault, 511};
                        try
                        {
                            act(block, ack);
                            ack = true;
                        }
                        catch (const power_cut_event&)
                        {
                        }
                        catch (const error& e)
                        {
                            check(e.code == errc::io, "expected paged block I/O fault");
                        }
                    }
                    for (const auto& missing : losses)
                    {
                        cut.restart(missing);
                        auto array = std::make_shared<stripe_array>(
                            checkpoint_store::assemble(cut.metadata.devices, false),
                            cut.devices
                        );
                        block_volume block(array, "block");
                        auto value = block.read(2, 1);
                        {
                            check(
                                block.recovery_stats().checkpointed && block.recovery_stats().records_read == 0,
                                "single-group data and map recover at the same root after every injected boundary"
                            );
                        }
                        auto wanted = byte_buffer(4096, operation == 0 ? 41 : operation == 1 ? 0 : 31);
                        check(
                            value == wanted || (!ack && value == byte_buffer(4096, 31)),
                            "paged data/map publication keeps flushed values"
                        );
                        check(
                            block.read(0, 1) == byte_buffer(4096, 37) && block.read(1, 1) == byte_buffer(4096)
                                && block.read(3, 1) == byte_buffer(4096, 31),
                            "paged recovery isolates unaffected blocks"
                        );
                        ++scenarios;
                    }
                    cut.restart();
                    auto store = checkpoint_store::assemble(cut.metadata.devices);
                    if (!store.healthy())
                    {
                        store.begin_repair();
                        complete_maintenance(store);
                    }
                    {
                        auto array = std::make_shared<stripe_array>(std::move(store), cut.devices);
                        block_volume block(array, "block");
                        block.write(3, byte_buffer(4096, 49));
                        block.scrub();
                        block.flush();
                    }
                    cut.restart();
                    {
                        block_volume block(block_array(cut), "block");
                        check(
                            block.read(3, 1) == byte_buffer(4096, 49),
                            "paged block continues after replay and repair"
                        );
                    }
                }
            }
        }
    }
    std::cout << "  " << scenarios << " integrated paged-block data/map/GC crash and member-loss scenarios\n";
}

void paged_block_scaling()
{
    // The removed RAM-map format addressed at most this many blocks.
    constexpr std::uint64_t former_ram_map_limit = std::uint64_t{1024} * 1024;
    temp_directory dir;
    std::vector<std::string> paths;
    physical_geometry geometry{512, 4194304, 2098176, 0, 0};
    const std::uint64_t count = former_ram_map_limit + 1;
    {
        std::vector<std::shared_ptr<storage_device>> metadata;
        std::vector<std::shared_ptr<zoned_device>> data;
        for (unsigned i = 0; i < 2; ++i)
        {
            auto path = (dir.path / ("member-" + std::to_string(i))).string();
            paths.push_back(path);
            auto member = file_zoned_device::create(path, geometry, 12, 128_MiB);
            metadata.push_back(member->metadata());
            data.push_back(member);
        }
        // The map needs most of the metadata: the default journal would take a quarter of it, and the
        // checksum arena now carries its deferred reserve (format v8).
        array_options options;
        options.journal_bytes = 4_MiB;
        auto array = std::make_shared<stripe_array>(
            checkpoint_store::create(metadata, {raid_layout::mirror, 2}, "large-paged-block"),
            data,
            11,
            0,
            false,
            options
        );
        array->create_volume("block", 11);
        block_volume block(array, "block", count);
        block.write(count - 1, byte_buffer(4096, 83));
        block.write(0, byte_buffer(4096, 89));
        check(
            block.blocks() > former_ram_map_limit && block.map_stats()->cached_pages <= 64,
            "paged volume exceeds legacy RAM-map address limit"
        );
        check(block.map_stats()->allocator_bytes < 4096, "large real block mapping uses a small arena bitmap");
        block.flush();
    }
    {
        auto members = open_zoned_members(paths, false);
        auto array = std::make_shared<stripe_array>(checkpoint_store::assemble(members.metadata, false), members.data);
        block_volume block(array, "block");
        {
            check(
                block.recovery_stats().checkpointed && block.recovery_stats().records_read == 0,
                "large sparse recovery skips historical records"
            );
        }
        check(
            block.read(count - 1, 1) == byte_buffer(4096, 83) && block.read(0, 1) == byte_buffer(4096, 89),
            "large paged volume recovers boundary LBAs from sparse HDD files"
        );
        check(
            block.read(count / 2, 1) == byte_buffer(4096) && block.map_stats()->cached_pages <= 64,
            "large sparse holes do not allocate a full logical map"
        );
    }
}

void paged_block_rebuild()
{
    for (auto config : layouts)
    {
        native_rig source(config, 512, 6);
        {
            block_volume block(block_array(source, true), "block", 4);
            block.write(0, byte_buffer(std::size_t{4} * 4096, 71));
            block.flush();
        }
        native_replacement_rig rig(source);
        std::shared_ptr<stripe_array> array =
            std::make_shared<stripe_array>(checkpoint_store::assemble(rig.base.metadata.devices), rig.base.devices);
        array->begin_replacement(rig.replacements);
        auto block = std::make_unique<block_volume>(array, "block");
        bool wrote = false;
        unsigned steps = 0;
        while (array->rebuild_status())
        {
            block->step_rebuild(1024);
            check(++steps < 1000, "paged metadata and data rebuild make progress");
            check(block->read(0, 1) == byte_buffer(4096, 71), "metadata-copy steps preserve foreground reads");
            if (block->writable() && !wrote)
            {
                block->write(2, byte_buffer(4096, 79));
                wrote = true;
            }
            if (steps < 35 && steps % 7 == 0)
            {
                block->flush();
                block.reset();
                array.reset();
                rig.restart();
                array = rig.open(true);
                block = std::make_unique<block_volume>(array, "block");
            }
        }
        check(
            wrote && block->writable() && array->redundancy_restored(),
            "index epoch promotion restores writes during data rebuild"
        );
        block->scrub();
        block->flush();
        auto members = array->group_info().members;
        block.reset();
        array.reset();
        for (std::uint32_t a = 0; a < config.members; ++a)
        {
            for (std::uint32_t b = a; b < config.members; ++b)
            {
                if (a != b && config.parity() < 2)
                {
                    continue;
                }
                rig.restart({members[a], members[b]});
                block_volume recovered(rig.open(), "block");
                check(
                    recovered.read(0, 1) == byte_buffer(4096, 71) && recovered.read(2, 1) == byte_buffer(4096, 79),
                    "rebuilt paged mapping tolerates maximum new-roster loss"
                );
            }
        }
    }
}

void paged_block_concurrency()
{
    pool_rig rig({layouts[2], layouts[2]});
    std::shared_ptr<storage_pool> pool = storage_pool::create(rig.create(0), "paged-concurrent");
    pool->add_group(rig.create(1));
    pool->create_volume("block", 5);
    block_volume block(pool, "block", 16);
    block.write(15, byte_buffer(4096, 97));
    std::atomic<bool> stop = false;
    std::exception_ptr writer_error;
    std::exception_ptr gc_error;
    std::exception_ptr reader_error;
    std::thread writer(
        [&]
        {
            try
            {
                for (unsigned i = 0; i < 150; ++i)
                {
                    block.write(i % 12, byte_buffer(4096, static_cast<std::uint8_t>(i + 1)));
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
                    if (block.start_gc())
                    {
                        auto step = block.step_gc(3, 1);
                        require(step.scanned <= 3 && step.copied <= 1, errc::bounds, "paged GC budget exceeded");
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
    std::thread reader(
        [&]
        {
            try
            {
                for (unsigned i = 0; i < 500; ++i)
                {
                    require(block.read(15, 1) == byte_buffer(4096, 97), errc::corrupt, "concurrent paged read changed");
                }
            }
            catch (...)
            {
                reader_error = std::current_exception();
            }
        }
    );
    writer.join();
    gc.join();
    reader.join();
    if (writer_error)
    {
        std::rethrow_exception(writer_error);
    }
    if (gc_error)
    {
        std::rethrow_exception(gc_error);
    }
    if (reader_error)
    {
        std::rethrow_exception(reader_error);
    }
    for (unsigned i = 0; i < 12; ++i)
    {
        check(
            block.read(i, 1) == byte_buffer(4096, static_cast<std::uint8_t>((i < 6 ? 144 : 132) + i + 1)),
            "paged foreground/GC concurrency preserves latest versions"
        );
    }
    check(
        block.read(15, 1) == byte_buffer(4096, 97) && block.map_stats()->cached_pages <= 64,
        "paged concurrent read retains bounded cache"
    );
    block.scrub();
}
} // namespace tau::shora::test
