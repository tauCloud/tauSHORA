std::shared_ptr<storage_pool> balance_pool_open(pool_rig& rig, bool repair = false, bool writable = true)
{
    std::vector<std::shared_ptr<stripe_array>> arrays;
    for (std::size_t g = 0; g < rig.groups.size(); ++g)
    {
        auto array = rig.open(g, repair, writable);
        if (repair)
        {
            while (!array->prepare_index_step())
            {
            }
        }
        arrays.push_back(std::move(array));
    }
    return std::make_shared<storage_pool>(std::move(arrays));
}

long double pool_balance_potential(const storage_pool& pool)
{
    auto groups = pool.groups();
    std::vector<unsigned> counts(groups.size());
    for (const auto& [name, v] : pool.volumes())
    {
        (void)name;
        for (const auto& x : v.extents)
        {
            ++counts[x.group];
        }
    }
    long double total = 0;
    for (std::size_t i = 0; i < groups.size(); ++i)
    {
        total += static_cast<long double>(counts[i]) * counts[i] / groups[i].zones;
    }
    return total;
}

void pool_balance_tests()
{
    for (auto config : layouts)
    {
        pool_rig rig({config, config});
        std::shared_ptr<storage_pool> pool = storage_pool::create(rig.create(0, true), "balance");
        pool->create_volume("v", 5);
        for (unsigned z = 0; z < 5; ++z)
        {
            pool->append("v", z, byte_buffer(512, static_cast<std::uint8_t>(31 + z)));
            if (z == 1)
            {
                pool->manage("v", z, zone_op::close);
            }
        }
        check(pool->directory_version() == 1 && !pool->balance_plan(), "one-group balance is a v1 no-op");
        check(
            !pool->begin_balance(pool->sequence()) && pool->directory_version() == 1,
            "balanced start does not upgrade format"
        );
        pool->add_group(rig.create(1, true));
        auto original = pool->volumes().at("v");
        auto plan = pool->balance_plan();
        check(
            plan && plan->source == 0 && plan->target == 1 && plan->blocks == 1,
            "planner selects compatible underused group"
        );
        auto lease = pool->acquire_volume("v");
        storage_pool::volume_leases leases{{"v", lease}};
        rejects([&] { pool->begin_balance(pool->sequence()); });
        rejects([&] { pool->begin_balance(pool->sequence() + 1, leases); });
        check(pool->begin_balance(pool->sequence(), leases, true), "imbalanced pool starts persistent campaign");
        auto epoch = pool->balance_status()->epoch, sequence = pool->sequence();
        check(
            pool->directory_version() == 2 && !pool->move_status(),
            "paused campaign upgrades directory without freezing a zone"
        );
        pool->pause_balance(epoch, true);
        check(pool->sequence() == sequence && !pool->step_balance(4096, leases), "paused balance is idempotent");
        rejects([&] { pool->pause_balance(epoch + 1, false); });
        rejects([&] { pool->create_volume("extra", 1); });
        rejects([&] { pool->grow_volume("v", 1, lease); });
        rejects([&] { pool->begin_move("v", 0, pool->groups()[1].id, lease); });
        pool->append("v", 4, byte_buffer(512, 47), lease);
        lease.reset();
        leases.clear();
        pool.reset();
        rig.restart();
        pool = balance_pool_open(rig);
        check(
            pool->balance_status()->paused && pool->balance_status()->epoch == epoch,
            "balance pause/epoch survives HDD-only reopen"
        );
        rejects([&] { pool->acquire_volume("v", true); });
        lease = pool->acquire_volume("v");
        leases = {{"v", lease}};
        pool->pause_balance(epoch, false);
        auto potential = pool_balance_potential(*pool);
        unsigned steps = 0, moves = 0;
        bool paused_move = false;
        while (pool->balance_status())
        {
            auto before = pool->balance_status()->completed;
            pool->step_balance(4096, leases);
            if (auto move = pool->move_status(); move && !paused_move)
            {
                pool->pause_balance(epoch, true);
                check(pool->move_status()->paused, "campaign pause also freezes current copy");
                auto events = rig.scheduler->events;
                check(
                    !pool->step_balance(4096, leases) && rig.scheduler->events == events,
                    "paused copy emits no persistence work"
                );
                rejects([&] { pool->cancel_move(); });
                rejects([&] { pool->pause_move(false); });
                rejects([&] { pool->step_move(); });
                rejects([&] { pool->append("v", move->zone, byte_buffer(512, 99), lease); });
                auto outside = (move->zone + 1) % 5;
                check(
                    pool->read("v", pool->report_volume("v")[outside].start, 1)
                        == byte_buffer(512, static_cast<std::uint8_t>(31 + outside)),
                    "unrelated zone remains readable"
                );
                pool->pause_balance(epoch, false);
                paused_move = true;
            }
            if (auto job = pool->balance_status(); job && job->completed != before)
            {
                auto next = pool_balance_potential(*pool);
                check(next < potential, "every committed move strictly lowers independent capacity-weighted potential");
                potential = next;
                ++moves;
            }
            check(++steps < 1000, "automatic balance terminates");
        }
        check(
            moves == 3 && paused_move && !pool->balance_plan(),
            "unequal 6/10-zone groups reach a discrete capacity-weighted optimum"
        );
        check(
            pool->volumes().at("v").uuid == original.uuid && pool->directory_version() == 2,
            "balance retains identity and never downgrades format"
        );
        rejects([&] { pool->cancel_balance(epoch); });
        for (unsigned z = 0; z < 5; ++z)
        {
            check(
                pool->read("v", pool->report_volume("v")[z].start, 1)
                    == byte_buffer(512, static_cast<std::uint8_t>(31 + z)),
                "balance preserves every logical zone"
            );
        }
        check(
            pool->read("v", pool->report_volume("v")[4].start + 1, 1) == byte_buffer(512, 47),
            "foreground append survives campaign"
        );
        pool->scrub();
        lease.reset();
        leases.clear();
        pool.reset();
        rig.restart();
        pool = balance_pool_open(rig);
        check(
            !pool->balance_status() && !pool->balance_plan() && pool->directory_version() == 2,
            "completion survives another restart"
        );
    }
    // A stable translated view pins only its own extents. A campaign can move
    // ordinary data while metadata writes continue, then accept an offline run
    // after the translated view closes.
    pool_rig rig({layouts[2], layouts[2], layouts[0]});
    std::shared_ptr<storage_pool> pool = storage_pool::create(rig.create(0, true), "pinned-balance");
    pool->create_volume("metadata", 4);
    pool->create_volume("data", 1);
    auto block = std::make_unique<block_volume>(pool, "metadata", 8, true, true);
    block->write(0, byte_buffer(4096, 61));
    pool->append("data", 0, byte_buffer(512, 67));
    pool->add_group(rig.create(1, true));
    pool->add_group(rig.create(2, true));
    auto original = pool->volumes().at("metadata").extents;
    check(pool->begin_balance(pool->sequence()), "balance can exclude stable translated metadata");
    check(pool->balance_status()->volumes == std::vector<std::string>{"data"}, "durable scope omits stable views");
    unsigned steps = 0;
    while (pool->balance_status())
    {
        pool->step_balance(4096);
        block->write(1, byte_buffer(4096, 71));
        check(++steps < 1000, "pinned campaign terminates");
    }
    auto after = pool->volumes().at("metadata").extents;
    for (std::size_t i = 0; i < after.size(); ++i)
    {
        check(
            after[i].group == original[i].group && after[i].zone == original[i].zone,
            "stable metadata extents remain fixed"
        );
    }
    check(
        pool->volumes().at("data").extents[0].group == 1 && !pool->balance_plan(),
        "balance respects protection class and pinned scope"
    );
    check(
        block->read(0, 1) == byte_buffer(4096, 61) && block->read(1, 1) == byte_buffer(4096, 71),
        "translated foreground writes survive balance"
    );
    block->scrub();
    block.reset();
    check(pool->balance_plan().has_value(), "closed stable view becomes movable in a subsequent campaign");
    pool->begin_balance(pool->sequence());
    auto epoch = pool->balance_status()->epoch;
    pool->step_balance(4096);
    check(pool->move_status().has_value(), "campaign owns a durable move intent");
    pool->cancel_balance(epoch);
    check(
        !pool->move_status() && !pool->balance_status(),
        "campaign cancellation releases only its uncommitted destination"
    );
    block = std::make_unique<block_volume>(pool, "metadata");
    check(block->read(0, 1) == byte_buffer(4096, 61), "cancelled campaign permits reopening fixed block view");
}

void pool_balance_faults(unsigned layout, bool cancel)
{
    auto setting = [](const char* name, unsigned fallback)
    {
        const char* value = std::getenv(name);
        if (!value)
        {
            return fallback;
        }
        std::string_view text(value);
        unsigned result = 0;
        auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), result);
        require(error == std::errc{} && end == text.data() + text.size(), errc::invalid, "invalid balance fault shard");
        return result;
    };
    auto shard = setting("TAUSHORA_BALANCE_SHARD", 0), shards = setting("TAUSHORA_BALANCE_SHARDS", 1);
    require(shards && shards <= 64 && shard < shards, errc::bounds, "invalid balance fault shard bounds");
    std::size_t scenarios = 0, ordinal = 0, workflows = 0;
    {
        auto config = layouts.at(layout);
        pool_rig base({config, config});
        {
            auto pool = storage_pool::create(base.create(0, true), "balance-faults");
            pool->create_volume("v", 4);
            for (unsigned z = 0; z < 4; ++z)
            {
                pool->append("v", z, byte_buffer(512, static_cast<std::uint8_t>(41 + z)));
            }
            pool->add_group(base.create(1, true));
        }
        std::vector<std::set<std::string>> losses;
        std::vector<std::vector<std::set<std::string>>> choices(2);
        for (unsigned g = 0; g < 2; ++g)
        {
            choices[g].push_back({});
            for (unsigned a = 0; a < config.members; ++a)
            {
                if (config.parity() == 1)
                {
                    choices[g].push_back({base.groups[g].metadata[a]->identity});
                }
                else
                {
                    for (unsigned b = a + 1; b < config.members; ++b)
                    {
                        choices[g].push_back(
                            {base.groups[g].metadata[a]->identity, base.groups[g].metadata[b]->identity}
                        );
                    }
                }
            }
        }
        for (const auto& a : choices[0])
        {
            for (const auto& b : choices[1])
            {
                auto missing = a;
                missing.insert(b.begin(), b.end());
                losses.push_back(std::move(missing));
            }
        }
        auto verify = [](storage_pool& pool)
        {
            const auto zones = pool.report_volume("v");
            for (unsigned z = 0; z < 4; ++z)
            {
                check(
                    pool.read("v", zones[z].start, 1) == byte_buffer(512, static_cast<std::uint8_t>(41 + z)),
                    "balance fault/loss preserves every acknowledged source zone"
                );
            }
            if (auto job = pool.balance_status())
            {
                auto extents = pool.volumes().at("v").extents;
                auto moved = std::count_if(extents.begin(), extents.end(), [](const auto& x) { return x.group == 1; });
                check(
                    job->completed == static_cast<std::uint64_t>(moved),
                    "progress count commits atomically with moved extents"
                );
                check(
                    pool.directory_version() == 2 && job->volumes == std::vector<std::string>{"v"},
                    "v2 scope survives partial catalog publication"
                );
            }
        };
        {
            auto workflow = [&](storage_pool& pool)
            {
                pool.begin_balance(pool.sequence(), {}, true);
                auto epoch = pool.balance_status()->epoch;
                pool.pause_balance(epoch, false);
                pool.step_balance(4096);
                pool.step_balance(4096);
                pool.step_balance(4096);
                pool.pause_balance(epoch, true);
                pool.pause_balance(epoch, false);
                if (cancel)
                {
                    pool.cancel_balance(epoch);
                }
                else
                {
                    unsigned steps = 0;
                    while (pool.balance_status())
                    {
                        pool.step_balance(4096);
                        require(++steps < 1000, errc::resource, "balance fault control did not finish");
                    }
                }
            };
            pool_rig control(base);
            {
                auto pool = balance_pool_open(control);
                control.scheduler->events = 0;
                control.scheduler->trace.clear();
                workflow(*pool);
            }
            auto events = control.scheduler->events;
            std::cout << "  balance " << config.members << " members, " << (cancel ? "cancel" : "complete") << ": "
                      << events << " persistence boundaries, " << losses.size() << " independent loss sets"
                      << std::endl;
            for (auto fault :
                 {fault_kind::crash_before,
                  fault_kind::crash_after,
                  fault_kind::torn,
                  fault_kind::dropped,
                  fault_kind::io_error})
            {
                for (std::size_t point = 0; point <= events; ++point)
                {
                    if (ordinal++ % shards != shard)
                    {
                        continue;
                    }
                    ++workflows;
                    try
                    {
                        pool_rig cut(base);
                        bool ack = false;
                        {
                            auto pool = balance_pool_open(cut);
                            cut.scheduler->events = 0;
                            cut.scheduler->trace.clear();
                            cut.scheduler->plan = fault_plan{point, fault, 511};
                            try
                            {
                                workflow(*pool);
                                ack = true;
                            }
                            catch (const power_cut_event&)
                            {
                            }
                            catch (const error& e)
                            {
                                check(e.code == errc::io, "expected balance workflow I/O failure");
                            }
                        }
                        for (const auto& missing : losses)
                        {
                            cut.restart(missing);
                            auto pool = balance_pool_open(cut, false, false);
                            verify(*pool);
                            if (ack)
                            {
                                check(
                                    !pool->balance_status() && !pool->move_status() && pool->directory_version() == 2,
                                    "acknowledged completion/cancellation is retained with maximum independent member "
                                    "loss"
                                );
                            }
                            ++scenarios;
                        }
                        cut.restart();
                        auto pool = balance_pool_open(cut, true);
                        verify(*pool);
                        if (!pool->balance_status())
                        {
                            pool->begin_balance(pool->sequence());
                        }
                        if (auto job = pool->balance_status())
                        {
                            pool->pause_balance(job->epoch, false);
                        }
                        unsigned steps = 0;
                        while (pool->balance_status())
                        {
                            pool->step_balance(4096);
                            require(++steps < 1000, errc::resource, "faulted balance campaign did not resume");
                        }
                        check(!pool->balance_plan(), "recovered campaign reaches its weighted discrete optimum");
                        verify(*pool);
                        pool->append("v", 0, byte_buffer(512, 79));
                        pool->scrub();
                        check(
                            pool->read("v", 1, 1) == byte_buffer(512, 79),
                            "new foreground append succeeds after interrupted campaign recovery"
                        );
                    }
                    catch (...)
                    {
                        std::cerr << "balance fault layout=" << layout << " cancel=" << cancel
                                  << " fault=" << static_cast<unsigned>(fault) << " point=" << point << std::endl;
                        throw;
                    }
                }
            }
        }
    }
    std::cout << "  shard " << shard << '/' << shards << ": " << workflows << " workflows, " << scenarios
              << " balance workflow persistence-fault and independent member-loss scenarios\n";
}

void pool_balance_format_tests()
{
    pool_rig base({layouts[0], layouts[0]});
    {
        auto pool = storage_pool::create(base.create(0, true), "balance-format");
        pool->create_volume("v", 4);
        pool->add_group(base.create(1, true));
        pool->begin_balance(pool->sequence(), {}, true);
    }
    for (unsigned mode = 0; mode < 6; ++mode)
    {
        pool_rig cut(base);
        {
            auto array = cut.open(0);
            std::string name;
            for (const auto& id : array->volume_ids())
            {
                if (id.ends_with("/catalog"))
                {
                    name = id;
                }
            }
            block_volume catalog(array, name);
            auto pointer = unframe(catalog.read(0, 1));
            decoder d{pointer};
            auto magic = d.string();
            auto version = d.u32();
            auto id = d.string();
            auto sequence = d.u64();
            auto bank = d.u8();
            (void)d.u32();
            d.end();
            auto bytes = catalog.read(1 + bank * 8, 8);
            auto payload = unframe(bytes);
            if (mode == 0 || mode == 1)
            {
                std::fill(payload.end() - 8, payload.end(), 0);
                if (mode == 1)
                {
                    payload.back() = 0x80;
                }
            }
            else if (mode == 2)
            {
                payload[payload.size() - 9] = 2;
            }
            else if (mode == 3)
            {
                std::fill(payload.end() - 25, payload.end() - 17, 0);
            }
            else if (mode == 4)
            {
                std::fill(payload.end() - 17, payload.end() - 9, 0xff);
            }
            else
            {
                payload[4 + std::string("tauSHORA-native-pool").size()] = 3;
            }
            bytes = frame(payload);
            bytes.resize(8 * 4096);
            catalog.write(1 + bank * 8, bytes);
            encoder root;
            root.string(magic);
            root.u32(version);
            root.string(id);
            root.u64(sequence);
            root.u8(bank);
            root.u32(crc32c(bytes));
            auto updated = frame(root.bytes);
            updated.resize(4096);
            catalog.write(0, updated);
        }
        cut.restart();
        rejects([&] { (void)balance_pool_open(cut); });
    }
    // The full 64-volume scope occupies eight bytes, including its highest bit.
    pool_rig rig(std::vector<raid_config>(16, layouts[0]));
    std::shared_ptr<storage_pool> pool = storage_pool::create(rig.create(0, true), "full-balance-scope");
    for (unsigned g = 1; g < 16; ++g)
    {
        pool->add_group(rig.create(g, true));
    }
    for (unsigned i = 0; i < 64; ++i)
    {
        auto name = "volume-" + std::to_string(i);
        name.resize(128, 'x');
        pool->create_volume(name, 1);
    }
    auto last = pool->volumes().rbegin()->first;
    check(
        pool->begin_balance(pool->sequence(), {}, true),
        "maximum-size scope starts without repeating long names in the catalog"
    );
    pool.reset();
    rig.restart();
    std::vector<std::shared_ptr<stripe_array>> arrays;
    for (unsigned g = 0; g < 15; ++g)
    {
        arrays.push_back(rig.open(g));
    }
    pool = std::make_shared<storage_pool>(std::move(arrays));
    check(
        pool->balance_status()->volumes.size() == 64 && pool->balance_status()->volumes.back() == last,
        "scope bitmap retains bit 63 and 128-byte names"
    );
    pool->add_group(rig.open(15));
    check(pool->group_available(15), "paused balance permits reattaching a committed group at the 16-group limit");
    pool->cancel_balance(pool->balance_status()->epoch);
    pool.reset();
    rig.restart();
    pool = balance_pool_open(rig);
    check(
        pool->directory_version() == 2 && !pool->balance_status(),
        "empty v2 balance extension survives cancellation and restart"
    );
}
