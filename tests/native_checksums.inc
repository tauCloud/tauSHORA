std::vector<std::set<std::uint32_t>> checksum_losses(raid_config config)
{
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
    return losses;
}

void paged_checksum_width()
{
    for (auto layout : {raid_layout::raid5, raid_layout::raid6})
    {
        for (unsigned width : {9U, 10U})
        {
            native_rig rig({layout, width});
            rejects([&] { stripe_array unsupported(rig.metadata.create(), rig.devices, 2, 512, true); });
            check(rig.metadata.scheduler->events == 0, "wide paged format rejected before any writes");

            // The same roster is still supported by the inline checksum format.
            const byte_buffer stripe(512 * rig.metadata.config.data_members(), 91);
            {
                stripe_array legacy(rig.metadata.create(), rig.devices, 2, 512);
                legacy.append(0, stripe);
            }
            rig.restart();
            {
                stripe_array legacy(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
                check(
                    legacy.read(0, rig.metadata.config.data_members()) == stripe,
                    "wide inline checksums survive reopening"
                );
                legacy.manage(0, zone_op::reset);
            }
            // Older writers could publish an empty v5 array at this width. With
            // zero sealed stripes the v3 zone descriptors have the same encoding.
            // Attach a real empty index root using the original checkpoint_store incarnation.
            {
                auto store = checkpoint_store::assemble(rig.metadata.devices);
                encoder checkpoint{store.payload()};
                decoder header{checkpoint.bytes};
                check(header.string() == "tauSHORA-native", "expected native checkpoint");
                checkpoint.bytes.at(header.pos) = 5;
                const paged_index::page_arena arena{128 * 1024, 3 * 28, 132, 64};
                paged_index tree(
                    store,
                    arena,
                    [&](const byte_buffer& root)
                    {
                        checkpoint.u32(1);
                        checkpoint.string("native/checksums");
                        checkpoint.string("");
                        checkpoint.u64(arena.offset);
                        checkpoint.u32(arena.pages);
                        checkpoint.blob(root);
                        store.commit(checkpoint.bytes);
                    }
                );
            }
            rig.restart();
            bool unsupported = false;
            try
            {
                stripe_array legacy_v5(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
            }
            catch (const error& e)
            {
                unsupported = e.code == errc::unsupported;
            }
            check(
                unsupported && rig.metadata.scheduler->events == 0,
                "reject existing wide v5 checkpoint without writing"
            );
        }
    }
}

void maintenance_index_replicas()
{
    for (bool checksum_index : {true, false})
    {
        pool_rig rig({layouts.front()});
        {
            auto array = rig.create(0, checksum_index);
            array->create_volume("v", 4);
            if (checksum_index)
            {
                array->append_volume("v", 0, byte_buffer(4096, 33));
            }
            else
            {
                block_volume block(array, "v", 4, true);
                block.write(0, byte_buffer(4096, 33));
            }
            array->begin_maintenance(stripe_maintenance_kind::scrub);
            array->step_maintenance();
        }
        // Damage only index page replicas on the second member. Ordinary
        // assembly and reads use the healthy first copy.
        auto& replica = rig.groups[0].metadata[1]->bytes;
        const auto healthy = replica;
        const std::string tag = "tauSHORA-index-page";
        auto pos = replica.begin() + checkpoint_store::media_size;
        unsigned damaged = 0;
        while ((pos = std::search(pos, replica.end(), tag.begin(), tag.end())) != replica.end())
        {
            *pos++ ^= 1;
            ++damaged;
        }
        check(damaged > 0, "fault targeted persisted index pages");
        rig.restart();
        {
            auto array = rig.open(0);
            rejects([&] { array->scrub(); });
            rejects(
                [&]
                {
                    while (!array->step_maintenance(4096))
                    {
                    }
                }
            );
        }
        rig.restart();
        {
            auto array = rig.open(0);
            check(array->maintenance_status().has_value(), "scrub failure keeps the durable job pending");
        }
        std::copy(
            healthy.begin() + checkpoint_store::media_size,
            healthy.end(),
            replica.begin() + checkpoint_store::media_size
        );
        rig.restart();
        auto array = rig.open(0);
        while (!array->step_maintenance(4096))
        {
        }
        array->scrub();
        check(!array->maintenance_status(), "repaired replicas permit scrub completion");
    }
}

void maintenance_index_foreground_write()
{
    pool_rig rig({layouts.front()});
    auto array = rig.create(0, true);
    array->append(0, byte_buffer(4096, 33));
    array->append(3, byte_buffer(4096, 55)); // A second leaf in the checksum tree.
    array->begin_maintenance(stripe_maintenance_kind::scrub);
    const auto last = array->report_zones().size() - 1;
    while (array->maintenance_status()->zone != last)
    {
        array->step_maintenance(4096);
    }
    const auto before = array->checksum_stats()->reads;
    check(
        !array->step_maintenance(4096) && array->checksum_stats()->reads == before + 2,
        "one index scrub quantum reads one page from both mirror members"
    );
    array->append(0, byte_buffer(4096, 77)); // Supersede the partially scanned root.
    unsigned steps = 0;
    while (!array->step_maintenance(4096))
    {
        check(++steps < 20, "index scrub restarts and finishes on the new root");
    }
    array->scrub();
    check(array->read(8, 8) == byte_buffer(4096, 77), "foreground write survives index scrub");
}

void native_checksum_geometry()
{
    std::vector<raid_config> configs{{raid_layout::mirror, 2}};
    for (unsigned n = 3; n <= 8; ++n)
    {
        configs.push_back({raid_layout::raid5, n});
    }
    for (unsigned n = 4; n <= 8; ++n)
    {
        configs.push_back({raid_layout::raid6, n});
    }
    for (auto config : configs)
    {
        for (auto sector : {512U, 4096U})
        {
            native_rig rig(config, sector, 6);
            for (auto& media : rig.metadata.media)
            {
                media->bytes.resize(checkpoint_store::media_size + 4 * 1024 * 1024);
            }
            rig.restart();
            const auto stripe = 2 * sector * config.data_members();
            byte_buffer expected(2 * stripe + sector, 37);
            {
                stripe_array a(rig.metadata.create(), rig.devices, 4, 2 * sector, true);
                a.create_volume("v", 2);
                a.create_volume("other", 1);
                a.append_volume("v", 0, expected);
                a.manage_volume("v", 0, zone_op::close);
                a.append_volume("v", 1, byte_buffer(sector, 41));
                a.manage_volume("v", 1, zone_op::close);
                a.append_volume("other", 0, byte_buffer(stripe, 43));
                a.manage_volume("other", 0, zone_op::finish);
                check(a.checksum_stats()->entries == 3, "native checksum pages count sealed stripes only");
                for (auto kind : {stripe_maintenance_kind::scrub, stripe_maintenance_kind::rebalance})
                {
                    a.begin_maintenance(kind);
                    unsigned steps = 0;
                    while (!a.step_maintenance(2 * sector))
                    {
                        check(++steps < 100, "paged native maintenance completes");
                    }
                }
                check(
                    a.read_volume("v", 0, static_cast<std::uint32_t>(expected.size() / sector)) == expected,
                    "paged native relocation preserves data and tail"
                );
                a.manage_volume("v", 0, zone_op::reset);
                a.append_volume("v", 0, byte_buffer(sector, 47));
                a.grow_pool(1);
                a.grow_volume("v", 2);
                a.append_volume("v", 3, byte_buffer(stripe + sector, 53));
                a.scrub();
                check(a.checksum_stats()->cached_pages <= 64, "native checksum cache is bounded across geometry");
            }
            for (const auto& loss : checksum_losses(config))
            {
                rig.restart(loss);
                stripe_array a(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
                auto zones = a.report_volume("v");
                check(
                    a.read_volume("v", 0, 1) == byte_buffer(sector, 47)
                        && a.read_volume("v", 1, 3) == byte_buffer(3 * sector),
                    "reset count hides stale checksum keys and data"
                );
                check(
                    a.read_volume("v", zones[1].start, 1) == byte_buffer(sector, 41),
                    "paged checksum reset isolates another zone"
                );
                check(
                    a.read_volume("v", zones[3].start, static_cast<std::uint32_t>(stripe / sector + 1))
                        == byte_buffer(stripe + sector, 53),
                    "grown checksum namespace survives maximum erasures"
                );
                check(
                    a.read_volume("other", 0, static_cast<std::uint32_t>(stripe / sector)) == byte_buffer(stripe, 43),
                    "paged checksum volumes remain isolated"
                );
                check(rig.metadata.scheduler->events == 0, "paged checksum read-only recovery writes nothing");
            }
        }
    }
}

void native_checksum_faults()
{
    std::size_t scenarios = 0;
    for (auto config : layouts)
    {
        native_rig base(config, 512, 6);
        {
            stripe_array a(base.metadata.create(), base.devices, 5, 1024, true);
            a.append(0, byte_buffer(1536, 17));
            a.append(1, byte_buffer(512, 91));
        }
        byte_buffer before(11 * 512);
        std::fill_n(before.begin(), 1536, 17);
        for (unsigned operation = 0; operation < 4; ++operation)
        {
            auto act = [&](stripe_array& a)
            {
                if (!operation)
                {
                    a.append(0, byte_buffer(4096, 23));
                }
                else if (operation == 1)
                {
                    a.manage(0, zone_op::reset);
                }
                else if (operation == 2)
                {
                    a.manage(0, zone_op::finish);
                }
                else
                {
                    a.repair_zone(0);
                }
            };
            byte_buffer after = before;
            if (!operation)
            {
                std::fill(after.begin() + 1536, after.end(), 23);
            }
            else if (operation == 1)
            {
                std::fill(after.begin(), after.end(), 0);
            }
            native_rig control(base);
            {
                stripe_array a(checkpoint_store::assemble(control.metadata.devices), control.devices);
                act(a);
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
                        stripe_array a(checkpoint_store::assemble(cut.metadata.devices), cut.devices);
                        cut.metadata.scheduler->plan = fault_plan{point, fault, 511};
                        try
                        {
                            act(a);
                            ack = true;
                        }
                        catch (const power_cut_event&)
                        {
                        }
                        catch (const error& e)
                        {
                            check(e.code == errc::io, "expected checksum persistence I/O fault");
                        }
                    }
                    for (const auto& loss : checksum_losses(config))
                    {
                        cut.restart(loss);
                        stripe_array a(checkpoint_store::assemble(cut.metadata.devices, false), cut.devices);
                        auto value = a.read(0, 11);
                        check(
                            value == after || (!ack && value == before),
                            "paged checksums preserve atomic native append/reset across crash plus loss"
                        );
                        check(
                            a.read(a.report_zones()[1].start, 1) == byte_buffer(512, 91),
                            "checksum publication leaves unrelated zone intact"
                        );
                        if (ack)
                        {
                            check(
                                a.report_zones()[0].wp
                                    == (!operation       ? 11
                                        : operation == 1 ? 0
                                        : operation == 2 ? a.report_zones()[0].capacity
                                                         : 3),
                                "acknowledged native pointer survives"
                            );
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
                    {
                        stripe_array a(std::move(store), cut.devices);
                        a.manage(0, zone_op::reset);
                        a.append(0, byte_buffer(2048, 59));
                        a.scrub();
                    }
                    cut.restart();
                    {
                        stripe_array a(checkpoint_store::assemble(cut.metadata.devices, false), cut.devices);
                        check(a.read(0, 4) == byte_buffer(2048, 59), "checksum recovery permits durable key reuse");
                    }
                }
            }
        }
    }
    std::cout << "  " << scenarios << " native paged-checksum append/reset/finish/remap crash-plus-loss scenarios\n";
}

void native_checksum_batches()
{
    std::size_t scenarios = 0;
    for (auto config : layouts)
    {
        native_rig base(config, 512, 4);
        for (auto& media : base.media)
        {
            media =
                std::make_shared<zoned_media_image>(media->data->identity, physical_geometry{512, 256, 256, 0, 0}, 4);
        }
        base.restart();
        {
            stripe_array a(base.metadata.create(), base.devices, 2, 512, true);
        }
        auto bytes = 129 * 512 * config.data_members();
        native_rig control(base);
        {
            stripe_array a(checkpoint_store::assemble(control.metadata.devices), control.devices);
            a.append(0, byte_buffer(bytes, 71));
        }
        // Data offsets remain below the conventional arena in this fixture.
        const auto arena = checkpoint_store::media_size + 4 * 2 * 4096;
        std::vector<std::size_t> points;
        for (std::size_t i = 0; i < control.metadata.scheduler->trace.size(); ++i)
        {
            const auto& event = control.metadata.scheduler->trace[i];
            auto pos = event.find(":write:");
            if (pos != std::string::npos && std::stoull(event.substr(pos + 7)) >= arena)
            {
                points.push_back(i);
            }
        }
        check(points.size() >= 3 * config.members, "append crosses three protected checksum batches");
        for (auto point : points)
        {
            for (auto fault :
                 {fault_kind::crash_before,
                  fault_kind::crash_after,
                  fault_kind::torn,
                  fault_kind::dropped,
                  fault_kind::io_error})
            {
                native_rig cut(base);
                bool interrupted = false;
                {
                    stripe_array a(checkpoint_store::assemble(cut.metadata.devices), cut.devices);
                    cut.metadata.scheduler->plan = fault_plan{point, fault, 511};
                    try
                    {
                        a.append(0, byte_buffer(bytes, 71));
                    }
                    catch (const power_cut_event&)
                    {
                        interrupted = true;
                    }
                    catch (const error& e)
                    {
                        check(e.code == errc::io, "expected multi-batch checksum I/O fault");
                        interrupted = true;
                    }
                }
                check(interrupted, "checksum page fault interrupted native append");
                for (const auto& loss : checksum_losses(config))
                {
                    cut.restart(loss);
                    stripe_array a(checkpoint_store::assemble(cut.metadata.devices, false), cut.devices);
                    check(
                        a.report_zones()[0].wp == 0 && a.read(0, bytes / 512) == byte_buffer(bytes),
                        "intermediate checksum roots do not publish uncommitted native stripes"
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
                    stripe_array a(std::move(store), cut.devices);
                    a.append(0, byte_buffer(bytes, 73));
                    a.scrub();
                }
                cut.restart();
                {
                    stripe_array a(checkpoint_store::assemble(cut.metadata.devices, false), cut.devices);
                    check(
                        a.read(0, bytes / 512) == byte_buffer(bytes, 73),
                        "recovery overwrites unpublished checksum keys before admitting data"
                    );
                }
            }
        }
    }
    std::cout << "  " << scenarios << " multi-batch checksum publication crash-plus-loss scenarios\n";
}

void native_checksum_scaling()
{
    temp_directory dir;
    std::vector<std::string> paths;
    const physical_geometry geometry{512, 32768, 32760, 0, 0};
    {
        std::vector<std::shared_ptr<storage_device>> metadata;
        std::vector<std::shared_ptr<zoned_device>> data;
        for (unsigned i = 0; i < 2; ++i)
        {
            auto path = (dir.path / ("member-" + std::to_string(i))).string();
            paths.push_back(path);
            auto member = file_zoned_device::create(path, geometry, 3, 16ULL * 1024 * 1024);
            metadata.push_back(member->metadata());
            data.push_back(member);
        }
        stripe_array
            a(checkpoint_store::create(metadata, {raid_layout::mirror, 2}, "paged-native-large"), data, 1, 512, true);
        for (unsigned at = 0; at < 25000;)
        {
            auto count = std::min(2048U, 25000 - at);
            a.append(0, byte_buffer(count * 512, 83));
            at += count;
        }
        check(
            a.checksum_stats()->entries == 25000 && 25000 * 8 > checkpoint_store::max_payload,
            "real checksum contents exceed the entire legacy checkpoint"
        );
        check(
            a.checksum_stats()->cached_pages <= 64 && a.checksum_stats()->allocator_bytes < 4096,
            "large native checksum table has bounded cache and small bitmap"
        );
        a.grow_pool(1);
        a.append(1, byte_buffer(512, 89));
    }
    {
        auto members = open_zoned_members(paths, false);
        auto store = checkpoint_store::assemble(members.metadata, false);
        check(store.payload().size() < 4096, "native checkpoint stores roots and counts instead of checksum contents");
        stripe_array a(std::move(store), members.data);
        check(
            a.read(24999, 1) == byte_buffer(512, 83) && a.read(a.report_zones()[1].start, 1) == byte_buffer(512, 89),
            "large native checksum table survives HDD-only reopen and growth"
        );
    }
    {
        auto members = open_zoned_members(paths, true);
        stripe_array a(checkpoint_store::assemble(members.metadata), members.data);
        a.manage(0, zone_op::reset);
        a.append(0, byte_buffer(512, 97));
        check(
            a.checksum_stats()->entries == 25001 && a.read(1, 1) == byte_buffer(512),
            "native reset reuses bounded keys and ignores stale stripe entries"
        );
        a.scrub();
    }
}

void native_checksum_rebuild()
{
    for (auto config : layouts)
    {
        native_rig source(config, 512, 6);
        {
            auto a = std::make_shared<stripe_array>(source.metadata.create(), source.devices, 5, 1024, true);
            a->create_volume("block", 5);
            block_volume b(a, "block", 4, true);
            b.write(0, byte_buffer(4 * 4096, 101));
        }
        native_replacement_rig rig(source);
        auto a =
            std::make_shared<stripe_array>(checkpoint_store::assemble(rig.base.metadata.devices), rig.base.devices);
        a->begin_replacement(rig.replacements);
        auto b = std::make_unique<block_volume>(a, "block");
        bool wrote = false;
        unsigned steps = 0;
        while (a->rebuild_status())
        {
            b->step_rebuild(1024);
            check(++steps < 1000, "both paged maps reconstruct before native rebuild completes");
            check(
                b->read(0, 1) == byte_buffer(4096, 101),
                "paged native checksum reconstruction preserves foreground reads"
            );
            if (b->writable() && !wrote)
            {
                b->write(2, byte_buffer(4096, 103));
                wrote = true;
            }
            if (steps < 35 && steps % 7 == 0)
            {
                b.reset();
                a.reset();
                rig.restart();
                a = rig.open(true);
                b = std::make_unique<block_volume>(a, "block");
            }
        }
        check(wrote && a->redundancy_restored(), "native checksum metadata prepares before foreground writes resume");
        b->scrub();
        auto roster = a->group_info().members;
        b.reset();
        a.reset();
        for (const auto& loss : checksum_losses(config))
        {
            std::set<std::string> missing;
            for (auto i : loss)
            {
                missing.insert(roster[i]);
            }
            rig.restart(missing);
            block_volume recovered(rig.open(), "block");
            check(
                recovered.read(0, 1) == byte_buffer(4096, 101) && recovered.read(2, 1) == byte_buffer(4096, 103),
                "both rebuilt paged maps survive new-roster erasures"
            );
        }
    }
}

void native_checksum_pool()
{
    for (auto config : layouts)
    {
        pool_rig rig({config, config}, 256);
        std::vector<byte_buffer> oracle(12, byte_buffer(4096));
        {
            std::shared_ptr<storage_pool> p = storage_pool::create(rig.create(0, true), "double-paged");
            p->add_group(rig.create(1, true));
            p->create_volume("v", 4);
            block_volume b(p, "v", 12, true);
            for (unsigned round = 0; round < 45; ++round)
            {
                auto lba = round % 12;
                oracle[lba] = byte_buffer(4096, static_cast<std::uint8_t>(round + 1));
                b.write(lba, oracle[lba]);
            }
            b.scrub();
        }
        for (const auto& first : checksum_losses(config))
        {
            for (const auto& second : checksum_losses(config))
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
                std::shared_ptr<storage_pool> p = rig.pool(2, false, false);
                block_volume b(p, "v");
                for (unsigned lba = 0; lba < 12; ++lba)
                {
                    check(
                        b.read(lba, 1) == oracle[lba],
                        "paged native checksums and pool block maps survive independent losses"
                    );
                }
            }
        }
    }
}

void native_checksum_rebuild_faults()
{
    std::size_t scenarios = 0;
    for (auto config : layouts)
    {
        native_rig source(config, 512, 6);
        for (auto& media : source.media)
        {
            media =
                std::make_shared<zoned_media_image>(media->data->identity, physical_geometry{512, 2048, 2048, 0, 0}, 6);
        }
        source.restart();
        {
            auto a = std::make_shared<stripe_array>(source.metadata.create(), source.devices, 5, 4096, true);
            a->create_volume("v", 5);
            block_volume b(a, "v", 128, true);
            b.write(0, byte_buffer(4096, 107));
            b.write(127, byte_buffer(4096, 109));
        }
        native_replacement_rig enrolled(source);
        {
            stripe_array a(checkpoint_store::assemble(enrolled.base.metadata.devices), enrolled.base.devices);
            a.begin_replacement(enrolled.replacements);
            while (a.group_info().members.size() != config.members)
            {
                a.step_rebuild(4096);
            }
            check(!a.writable(), "native writes remain fenced until checksum pages match the enrolled roster");
        }
        enrolled.restart();
        native_replacement_rig control(enrolled);
        {
            auto a = control.open();
            while (!a->prepare_index_step())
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
                    auto a = cut.open();
                    cut.base.metadata.scheduler->plan = fault_plan{point, fault, 511};
                    try
                    {
                        while (!a->prepare_index_step())
                        {
                        }
                    }
                    catch (const power_cut_event&)
                    {
                    }
                    catch (const error& e)
                    {
                        check(e.code == errc::io, "expected native checksum reconstruction I/O fault");
                    }
                }
                cut.restart();
                std::vector<std::string> roster;
                {
                    auto a = cut.open(true);
                    unsigned steps = 0;
                    while (a->rebuild_status())
                    {
                        a->step_rebuild(4096);
                        check(++steps < 1000, "double-paged reconstruction resumes");
                    }
                    roster = a->group_info().members;
                    block_volume b(std::move(a), "v");
                    b.scrub();
                }
                for (const auto& loss : checksum_losses(config))
                {
                    std::set<std::string> missing;
                    for (auto i : loss)
                    {
                        missing.insert(roster[i]);
                    }
                    cut.restart(missing);
                    block_volume b(cut.open(), "v");
                    check(
                        b.read(0, 1) == byte_buffer(4096, 107) && b.read(127, 1) == byte_buffer(4096, 109),
                        "interrupted reconstruction restores both checksum and block maps"
                    );
                    ++scenarios;
                }
            }
        }
    }
    std::cout << "  " << scenarios << " native checksum and block-map reconstruction crash-plus-loss scenarios\n";
}
