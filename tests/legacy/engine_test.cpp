#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

namespace tau::shora::test
{
void engine_tests()
{
    for (auto config : layouts)
    {
        test_rig rig(config);
        legacy_engine e(rig.create(), device_geometry{}, 8);
        e.create_volume("a", volume_mode::zoned, 2);
        e.create_volume("b", volume_mode::zoned, 1);
        e.create_volume("c", volume_mode::conventional, 2);
        check(e.append("a", 0, byte_buffer(512, 1)) == 0, "append address");
        e.write("a", 1, byte_buffer(512, 2));
        rejects([&] { e.write("a", 0, byte_buffer(512, 3)); });
        e.append("b", 0, byte_buffer(512, 4));
        e.manage("a", 0, zone_op::reset);
        check(e.read("a", 0, 1) == byte_buffer(512) && e.read("b", 0, 1) == byte_buffer(512, 4), "reset isolation");
        e.manage("a", 0, zone_op::open);
        e.manage("a", 0, zone_op::close);
        e.manage("a", 0, zone_op::finish);
        check(e.read("a", 0, 28) == byte_buffer(512 * 28), "finished unwritten ranges read zero");
        rejects([&] { e.append("a", 0, byte_buffer(512)); });
        e.manage("a", 0, zone_op::reset);
        e.write("a", 0, byte_buffer(512 * 28, 5));
        rejects([&] { e.write("a", 28, byte_buffer(512)); });
        check(e.read("a", 28, 4) == byte_buffer(512 * 4), "capacity hole zero reads");
        e.set_cache_capacity(2);
        e.write("c", 2, byte_buffer(512, 8));
        check(e.read("c", 2, 1) == byte_buffer(512, 8), "block write");
        e.write("c", 2, byte_buffer(512, 9));
        check(e.read("c", 2, 1) == byte_buffer(512, 9), "latest version cache invalidation");
        e.destage("c", 1);
        e.discard("c", 2, 1);
        check(e.read("c", 2, 1) == byte_buffer(512), "discard shadows destaged data");
        e.gc("c");
        e.destage("c", 1);
        e.write("c", 4, byte_buffer(512, 6));
        e.drop_cache();
        e.flush();
        e.grow_pool(2);
        e.grow_volume("b", 1);
        e.start_job(legacy_job_kind::rebalance, "a");
        check(!e.step_job(), "bounded job progress");
        e.pause_job(true);
        check(!e.step_job(), "paused job");
        rig.restart();
        legacy_engine recovered(checkpoint_store::assemble(rig.devices));
        check(recovered.state().job->progress == 1 && recovered.state().job->paused, "persistent job state");
        recovered.pause_job(false);
        check(recovered.step_job(), "resumed job completion");
        check(recovered.read("a", 0, 28) == byte_buffer(512 * 28, 5), "rebalance data preservation");
        check(
            recovered.read("c", 2, 1) == byte_buffer(512) && recovered.read("c", 4, 1) == byte_buffer(512, 6),
            "cache-free HDD recovery"
        );
        recovered.start_job(legacy_job_kind::scrub, "a");
        while (!recovered.step_job())
        {
        }
        recovered.start_job(legacy_job_kind::rebalance, "a");
        recovered.step_job();
        recovered.cancel_job();
        rejects([&] { recovered.step_job(); });
        rig.restart();
        legacy_engine after_cancel(checkpoint_store::assemble(rig.devices));
        check(
            !after_cancel.state().job && after_cancel.read("a", 0, 28) == byte_buffer(512 * 28, 5),
            "durable cancellation preserves completed moves"
        );
        rejects([&] { recovered.create_volume("too-large", volume_mode::zoned, 20); });
    }
    test_rig rig({raid_layout::mirror, 2});
    device_geometry g;
    g.max_open = 1;
    g.max_active = 1;
    legacy_engine e(rig.create(), g, 4);
    e.create_volume("v", volume_mode::zoned, 3);
    e.append("v", 0, byte_buffer(512));
    rejects([&] { e.manage("v", 1, zone_op::open); });
    e.manage("v", 0, zone_op::close);
    rejects([&] { e.manage("v", 1, zone_op::open); });
    e.manage("v", 0, zone_op::finish);
    e.manage("v", 1, zone_op::open);
}

void block_pressure()
{
    test_rig rig({raid_layout::raid5, 3});
    legacy_engine e(rig.create(), device_geometry{}, 6);
    e.create_volume("v", volume_mode::conventional, 4);
    for (std::uint32_t i = 0; i < legacy_engine::log_limit; ++i)
    {
        e.write("v", i, byte_buffer(512, static_cast<std::uint8_t>(i)));
    }
    rejects([&] { e.write("v", 33, byte_buffer(512)); });
    e.destage("v", 16);
    e.write("v", 33, byte_buffer(512, 7));
    e.write_zeroes("v", 3, 1);
    e.destage("v", 32);
    e.gc("v");
    check(
        e.read("v", 3, 1) == byte_buffer(512) && e.read("v", 33, 1) == byte_buffer(512, 7),
        "pressure/destage/zeroes"
    );
}

void engine_crashes()
{
    for (auto config : layouts)
    {
        test_rig base(config);
        {
            legacy_engine e(base.create(), device_geometry{}, 7);
            e.create_volume("z", volume_mode::zoned, 2);
            e.create_volume("b", volume_mode::conventional, 2);
            e.append("z", 0, byte_buffer(512, 42));
            e.write("b", 3, byte_buffer(512, 19));
        }
        std::vector<std::function<void(legacy_engine&)>> operations{
            [](legacy_engine& e) { e.manage("z", 0, zone_op::reset); },
            [](legacy_engine& e) { e.write("b", 3, byte_buffer(512, 23)); },
            [](legacy_engine& e) { e.destage("b", 1); },
            [](legacy_engine& e) { e.grow_volume("z", 1); },
            [](legacy_engine& e) { e.start_job(legacy_job_kind::rebalance, "z"); },
            [](legacy_engine& e)
            {
                e.start_job(legacy_job_kind::rebalance, "z");
                e.step_job();
            }
        };
        for (std::size_t operation = 0; operation < operations.size(); ++operation)
        {
            test_rig count(base);
            legacy_engine c(checkpoint_store::assemble(count.devices));
            operations[operation](c);
            auto events = count.scheduler->events;
            for (std::size_t point = 0; point <= events; ++point)
            {
                test_rig cut(base);
                legacy_engine e(checkpoint_store::assemble(cut.devices));
                cut.scheduler->plan = fault_plan{point, fault_kind::crash_after, 0};
                bool ack = false;
                try
                {
                    operations[operation](e);
                    ack = true;
                }
                catch (const power_cut_event&)
                {
                }
                cut.restart({0});
                legacy_engine r(checkpoint_store::assemble(cut.devices));
                auto z = r.read("z", 0, 1), b = r.read("b", 3, 1);
                check(z == byte_buffer(512, 42) || (operation == 0 && z == byte_buffer(512)), "reset atomicity");
                check(b == byte_buffer(512, 19) || (operation == 1 && b == byte_buffer(512, 23)), "block atomicity");
                if (ack && operation == 0)
                {
                    check(z == byte_buffer(512), "acknowledged reset survives");
                }
                if (ack && operation == 1)
                {
                    check(b == byte_buffer(512, 23), "acknowledged overwrite survives");
                }
            }
        }
    }
}

void oracle_histories()
{
    // Oracle records only API-visible block values, never physical mappings,
    // checkpoint generations, parity, or the engine's recovery decisions.
    for (auto config : layouts)
    {
        for (std::uint32_t seed = 0; seed < 4; ++seed)
        {
            std::mt19937 rng(seed);
            test_rig rig(config);
            auto e = std::make_unique<legacy_engine>(rig.create(), device_geometry{}, 5);
            e->create_volume("v", volume_mode::conventional, 3);
            std::vector<byte_buffer> oracle(20, byte_buffer(512));
            for (int step = 0; step < 60; ++step)
            {
                auto address = rng() % oracle.size();
                auto op = rng() % 6;
                if (op < 3)
                {
                    byte_buffer data(512, static_cast<std::uint8_t>(rng()));
                    e->write("v", address, data);
                    oracle[address] = data;
                }
                else if (op == 3)
                {
                    e->discard("v", address, 1);
                    oracle[address] = byte_buffer(512);
                }
                else if (op == 4)
                {
                    e->destage("v", 3);
                }
                else
                {
                    e.reset();
                    rig.restart();
                    e = std::make_unique<legacy_engine>(checkpoint_store::assemble(rig.devices));
                }
                for (std::size_t i = 0; i < oracle.size(); ++i)
                {
                    check(e->read("v", i, 1) == oracle[i], "seeded logical oracle mismatch");
                }
            }
        }
    }
}

void frontend_tests()
{
    test_rig rig({raid_layout::mirror, 2});
    device_geometry g;
    g.block_size = 4096;
    legacy_engine e(rig.create(), g, 4);
    e.create_volume("v", volume_mode::zoned, 2);
    frontend_request r{opcode::append, "v", 0, 8, byte_buffer(4096, 5)};
    check(dispatch(e, r).append_sector == 0, "append frontend units");
    check(dispatch(e, r).append_sector == 8, "append frontend offset");
    r = {opcode::report, "v", 0, 0, {}};
    auto report = dispatch(e, r).zones;
    check(
        report.size() == 2 && report[0].wp_sector == 16 && report[1].start_sector == 256
            && report[0].capacity_sectors == 224,
        "zone report units"
    );
    r = {opcode::read, "v", 8, 8, {}};
    check(dispatch(e, r).data == byte_buffer(4096, 5), "read frontend units");
    r.sector = 1;
    rejects([&] { dispatch(e, r); });
    r = {opcode::reset, "v", 0, 8, {}};
    rejects([&] { dispatch(e, r); });
    r.sectors = 256;
    dispatch(e, r);
    check(e.read("v", 0, 1) == byte_buffer(4096), "frontend reset");
}
} // namespace tau::shora::test
