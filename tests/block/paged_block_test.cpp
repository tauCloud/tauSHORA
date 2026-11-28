#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

namespace tau::shora::test
{
void offline_translated_growth()
{
    for (bool pooled : {false, true})
    {
        for (unsigned version : {1U, 2U, 3U})
        {
            pool_rig rig({layouts.front()});
            const byte_buffer payload(4096, 73);
            if (pooled)
            {
                std::shared_ptr<storage_pool> pool = storage_pool::create(rig.create(0), "pool");
                pool->create_volume("v", 4);
                block_volume block(pool, "v", 4, version >= 2, version == 3);
                block.write(1, payload);
            }
            else
            {
                auto array = rig.create(0);
                array->create_volume("v", 4);
                block_volume block(array, "v", 4, version >= 2, version == 3);
                block.write(1, payload);
            }
            rig.restart();
            if (pooled)
            {
                std::shared_ptr<storage_pool> pool = rig.pool(1);
                rejects([&] { pool->grow_volume("v", 1); });
                check(rig.scheduler->events == 0, "offline pool growth refused before allocation or catalog writes");
            }
            else
            {
                auto array = rig.open(0);
                rejects([&] { array->grow_volume("v", 1); });
                check(rig.scheduler->events == 0, "offline native growth refused before publication");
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

void paged_block_tests(bool checkpointed)
{
    for (auto config : layouts)
    {
        for (auto sector : {512U, 4096U})
        {
            native_rig rig(config, sector, 6);
            std::vector<byte_buffer> oracle(4, byte_buffer(4096));
            auto block =
                std::make_unique<block_volume>(block_array(rig, true, checkpointed), "block", 4, true, checkpointed);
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
                    block.reset();
                    rig.restart();
                    block = std::make_unique<block_volume>(block_array(rig), "block");
                }
                if (checkpointed)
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
            auto pool = storage_pool::create(rig.create(0, checkpointed), "paged-pool");
            pool->add_group(rig.create(1, checkpointed));
            pool->create_volume("block", 4);
            auto shared = std::shared_ptr<storage_pool>(std::move(pool));
            block_volume block(shared, "block", 12, true, checkpointed);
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
        }
        rig.restart();
        {
            std::shared_ptr<storage_pool> pool = rig.pool();
            block_volume block(pool, "block");
            if (checkpointed)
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

void paged_block_faults(bool paged_checksums, bool checkpointed, bool packed)
{
    std::size_t scenarios = 0;
    for (auto config : layouts)
    {
        native_rig base(config, 512, 6);
        {
            block_volume block(block_array(base, true, paged_checksums), "block", 4, true, checkpointed, packed);
            block.write(0, byte_buffer(4 * 4096, 31));
            block.write(0, byte_buffer(4096, 37));
            block.discard(1, 1);
        }
        for (unsigned operation = 0; operation < 3; ++operation)
        {
            auto act = [&](block_volume& b)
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
            };
            native_rig control(base);
            {
                block_volume block(block_array(control), "block");
                act(block);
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
                            act(block);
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
                        if (checkpointed)
                        {
                            check(
                                block.recovery_stats().checkpointed && block.recovery_stats().records_read == 0,
                                "single-group data and map recover at the same root after every injected boundary"
                            );
                        }
                        auto wanted = byte_buffer(4096, operation == 0 ? 41 : operation == 1 ? 0 : 31);
                        check(
                            value == wanted || (!ack && value == byte_buffer(4096, 31)),
                            "paged data/map publication keeps acknowledged values"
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

void paged_block_scaling(bool checkpointed)
{
    temp_directory dir;
    std::vector<std::string> paths;
    physical_geometry geometry{512, 4194304, 2098176, 0, 0};
    const std::uint64_t count = block_volume::max_blocks + 1;
    {
        std::vector<std::shared_ptr<storage_device>> metadata;
        std::vector<std::shared_ptr<zoned_device>> data;
        for (unsigned i = 0; i < 2; ++i)
        {
            auto path = (dir.path / ("member-" + std::to_string(i))).string();
            paths.push_back(path);
            auto member = file_zoned_device::create(path, geometry, 12, 96ULL * 1024 * 1024);
            metadata.push_back(member->metadata());
            data.push_back(member);
        }
        auto array = std::make_shared<stripe_array>(
            checkpoint_store::create(metadata, {raid_layout::mirror, 2}, "large-paged-block"),
            data,
            11,
            0
        );
        array->create_volume("block", 11);
        block_volume block(array, "block", count, true, checkpointed);
        block.write(count - 1, byte_buffer(4096, 83));
        block.write(0, byte_buffer(4096, 89));
        check(
            block.blocks() > block_volume::max_blocks && block.map_stats()->cached_pages <= 64,
            "paged volume exceeds legacy RAM-map address limit"
        );
        check(block.map_stats()->allocator_bytes < 4096, "large real block mapping uses a small arena bitmap");
    }
    {
        auto members = open_zoned_members(paths, false);
        auto array = std::make_shared<stripe_array>(checkpoint_store::assemble(members.metadata, false), members.data);
        block_volume block(array, "block");
        if (checkpointed)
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

void paged_block_rebuild(bool checkpointed)
{
    for (auto config : layouts)
    {
        native_rig source(config, 512, 6);
        {
            block_volume block(block_array(source, true), "block", 4, true, checkpointed);
            block.write(0, byte_buffer(4 * 4096, 71));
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

void paged_block_rebuild_faults()
{
    std::size_t scenarios = 0;
    for (auto config : layouts)
    {
        native_rig source(config, 512, 6);
        for (auto& media : source.media)
        {
            media =
                std::make_shared<zoned_media_image>(media->data->identity, physical_geometry{512, 2048, 2048, 2, 4}, 6);
        }
        source.restart();
        {
            block_volume block(block_array(source, true), "block", 128, true);
            block.write(0, byte_buffer(4096, 101));
            block.write(127, byte_buffer(4096, 103));
        }
        native_replacement_rig enrolled(source);
        {
            stripe_array array(checkpoint_store::assemble(enrolled.base.metadata.devices), enrolled.base.devices);
            array.begin_replacement(enrolled.replacements);
            while (!array.writable())
            {
                array.step_rebuild(1024);
            }
            check(!array.index_writable("block/block"), "new roster cannot write map before index reconstruction");
        }
        enrolled.restart();
        native_replacement_rig control(enrolled);
        {
            auto array = control.open();
            while (!array->prepare_index_step())
            {
            }
        }
        auto events = control.base.metadata.scheduler->events;
        for (auto fault :
             {fault_kind::crash_before,
              fault_kind::crash_after,
              fault_kind::torn,
              fault_kind::dropped,
              fault_kind::io_error})
        {
            for (std::size_t point = 0; point <= events; ++point)
            {
                native_replacement_rig cut(enrolled);
                {
                    auto array = cut.open();
                    cut.base.metadata.scheduler->plan = fault_plan{point, fault, 511};
                    try
                    {
                        while (!array->prepare_index_step())
                        {
                        }
                    }
                    catch (const power_cut_event&)
                    {
                    }
                    catch (const error& e)
                    {
                        check(e.code == errc::io, "expected paged metadata reconstruction fault");
                    }
                }
                cut.restart();
                std::vector<std::string> members;
                {
                    auto array = cut.open(true);
                    finish_native_rebuild(*array);
                    members = array->group_info().members;
                    block_volume block(std::move(array), "block");
                    check(block.writable(), "interrupted index reconstruction resumes write service");
                    block.scrub();
                }
                for (std::uint32_t a = 0; a < config.members; ++a)
                {
                    for (std::uint32_t b = a; b < config.members; ++b)
                    {
                        if (a != b && config.parity() < 2)
                        {
                            continue;
                        }
                        cut.restart({members[a], members[b]});
                        block_volume block(cut.open(), "block");
                        check(
                            block.read(0, 1) == byte_buffer(4096, 101) && block.read(127, 1) == byte_buffer(4096, 103),
                            "interrupted multi-page reconstruction restores maximum member-loss protection"
                        );
                        ++scenarios;
                    }
                }
            }
        }
    }
    std::cout << "  " << scenarios << " paged metadata reconstruction fault/member-loss scenarios\n";
}

void paged_block_concurrency(bool paged_checksums, bool checkpointed)
{
    pool_rig rig({layouts[2], layouts[2]});
    std::shared_ptr<storage_pool> pool = storage_pool::create(rig.create(0, paged_checksums), "paged-concurrent");
    pool->add_group(rig.create(1, paged_checksums));
    pool->create_volume("block", 5);
    block_volume block(pool, "block", 16, true, checkpointed);
    block.write(15, byte_buffer(4096, 97));
    std::atomic<bool> stop = false;
    std::exception_ptr writer_error, gc_error, reader_error;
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
