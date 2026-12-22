// The engine's contract (an append is durable once a FLUSH completes after it, RFC 0023 2.2) under
// every simulator power-cut policy and pointer model (S1-2, rebased in S1-8a).
#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

namespace tau::shora::test
{
void native_power_cut_policies()
{
    using model = memory_zoned_device::pointer_model;
    const std::vector<std::pair<power_cut_policy, std::uint64_t>> cuts{
        {power_cut_policy::drop_all, 0},
        {power_cut_policy::persist_all, 0},
        {power_cut_policy::prefix, 0},
        {power_cut_policy::prefix, 1},
        {power_cut_policy::random_subset, 0},
        {power_cut_policy::random_subset, 1}
    };
    std::size_t scenarios = 0;
    for (auto pointers : {model::durable_at_submit, model::follows_data})
    {
        for (auto config : {raid_config{raid_layout::raid5, 3}, raid_config{raid_layout::mirror, 2}})
        {
            native_rig base(config, 512, 4, pointers);
            auto stripe = 1024 * config.data_members();
            byte_buffer old(stripe + 512, 81);
            byte_buffer suffix(2 * stripe + 512, 83);
            auto updated = old;
            updated.insert(updated.end(), suffix.begin(), suffix.end());
            {
                stripe_array array(base.metadata.create(), base.devices, 2, 1024);
                array.append(0, old);
                array.close();
            }
            native_rig control(base);
            {
                stripe_array array(checkpoint_store::assemble(control.metadata.devices), control.devices);
                array.append(0, suffix);
                array.flush();
            }
            auto events = control.metadata.scheduler->events;
            for (auto fault :
                 {fault_kind::crash_before, fault_kind::crash_after, fault_kind::torn, fault_kind::dropped})
            {
                for (std::size_t point = 0; point <= events; ++point)
                {
                    native_rig cut(base);
                    bool acknowledged = false;
                    {
                        stripe_array array(checkpoint_store::assemble(cut.metadata.devices), cut.devices);
                        cut.metadata.scheduler->plan = fault_plan{point, fault, 511};
                        try
                        {
                            array.append(0, suffix);
                            array.flush();
                            acknowledged = true;
                        }
                        catch (const power_cut_event&)
                        {
                        }
                    }
                    for (auto [policy, seed] : cuts)
                    {
                        auto crashed = cut.fork(policy, seed);
                        {
                            stripe_array recovered(
                                checkpoint_store::assemble(crashed.metadata.devices),
                                crashed.devices
                            );
                            auto report = recovered.report_zones();
                            auto visible = report[0].wp * 512;
                            check(
                                visible == old.size() || visible == updated.size(),
                                "a power cut under any policy publishes an atomic old/new range"
                            );
                            check(!acknowledged || visible == updated.size(), "a flushed append survives");
                            auto expected = visible == old.size() ? old : updated;
                            check(
                                recovered.read(0, static_cast<std::uint32_t>(report[0].wp)) == expected,
                                "recovered data matches the oracle under every policy"
                            );
                        }
                        crashed.restart();
                        auto store = checkpoint_store::assemble(crashed.metadata.devices);
                        if (!store.healthy())
                        {
                            store.begin_repair();
                            complete_maintenance(store);
                        }
                        stripe_array writable(std::move(store), crashed.devices);
                        auto before = writable.report_zones()[0].wp;
                        writable.append(0, byte_buffer(stripe, 97));
                        check(
                            writable.read(before, stripe / 512) == byte_buffer(stripe, 97),
                            "the recovered array accepts writes under every policy"
                        );
                        writable.scrub();
                        ++scenarios;
                    }
                }
            }
        }
    }
    check(scenarios > 200, "power-cut policy matrix covers its scenarios");
}

// S1.5-D software rehearsal. The oracle lives outside the rig. Never close
// the live array on a cut, and never let the new array reuse its RAM cache.
void four_member_power_cuts()
{
    using model = native_rig::pointer_model;
    constexpr std::size_t block = 4096;
    constexpr unsigned unit = 64_KiB;
    for (auto layout : {raid_layout::stripe, raid_layout::raid10, raid_layout::raid5, raid_layout::raid6})
    {
        const raid_config config{layout, 4};
        const unsigned width = unit / block * config.data_members();
        byte_buffer oracle((2 * width + 1) * block);
        for (std::size_t i = 0; i < oracle.size(); ++i)
        {
            oracle[i] = static_cast<std::uint8_t>(1 + (i / block + i % block * 13) % 251);
        }
        std::size_t scenarios = 0;
        std::size_t ahead = 0;
        std::size_t remapped = 0;
        std::size_t partial = 0;
        for (auto pointers : {model::durable_at_submit, model::follows_data})
        {
            native_rig base(config, block, 4, pointers);
            for (auto& member : base.media)
            {
                member = std::make_shared<zoned_media_image>(
                    member->data->identity,
                    physical_geometry{block, 128, 128, 2, 4},
                    4
                );
            }
            base.restart();
            array_options options;
            options.staging = false; // Expose the device cache before the final FLUSH.
            array_options cold;
            cold.stripe_cache_bytes = 0;
            {
                stripe_array fresh(base.metadata.create(), base.devices, 2, unit, false, options);
                fresh.create_volume("test", 1);
                fresh.close();
            }
            auto exercise = [&](native_rig& rig, std::optional<fault_plan> fault, unsigned& witness)
            {
                stripe_array a(checkpoint_store::assemble(rig.metadata.devices), rig.devices, options);
                auto& scheduler = *rig.metadata.scheduler;
                const auto first = scheduler.events;
                if (fault)
                {
                    fault->event += first;
                    scheduler.plan = fault;
                }
                auto append = [&](unsigned start, unsigned n, bool fua)
                {
                    auto part = std::span(oracle).subspan(start * block, n * block);
                    byte_buffer bytes(part.begin(), part.end());
                    auto result = dispatch(a, {opcode::append, "test", 0, n * 8, std::move(bytes), fua});
                    check(result.append_sector == start * 8ULL, "append position before cut");
                };
                append(0, width, false);
                dispatch(a, {opcode::flush, "test", 0, 0, {}});
                witness = width;
                append(width, 1, true);
                witness = width + 1;
                append(width + 1, width, false);
                dispatch(a, {opcode::flush, "test", 0, 0, {}});
                witness = 2 * width + 1;
                return scheduler.events - first;
            };
            auto verify = [&](native_rig& rig, unsigned witness)
            {
                const auto visible = [&]
                {
                    stripe_array ro(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices, cold);
                    const auto wp = ro.report_volume("test")[0].wp;
                    check(
                        wp >= witness && (wp == 0 || wp == width || wp == width + 1 || wp == 2 * width + 1),
                        "only a whole barrier prefix may survive"
                    );
                    check(
                        ro.read_volume("test", wp, 1) == byte_buffer(block),
                        "no uncommitted bytes past recovered WP"
                    );
                    if (wp)
                    {
                        check(
                            ro.read_volume("test", 0, static_cast<unsigned>(wp))
                                == byte_buffer(oracle.data(), oracle.data() + wp * block),
                            "replayed FLUSH and FUA bytes match the independent witness"
                        );
                    }
                    return static_cast<unsigned>(wp);
                }();
                const auto sealed = visible / width * unit;
                bool advanced = false;
                for (const auto& dev : rig.devices)
                {
                    for (const auto& zone : dev->report_zones())
                    {
                        advanced |= zone.wp > sealed;
                    }
                }
                if (witness == width + 1 && advanced)
                {
                    check(visible == witness, "an ahead device cannot expose its uncommitted suffix");
                }
                partial += witness == width + 1;
                ahead += advanced && witness == width + 1;
                rig.restart();
                auto store = checkpoint_store::assemble(rig.metadata.devices);
                if (!store.healthy())
                {
                    store.begin_repair();
                    complete_maintenance(store);
                }
                stripe_array recovered(std::move(store), rig.devices, cold);
                check(recovered.report_volume("test")[0].wp == visible, "cold assembly preserves the frontier");
                remapped += recovered.pending_remaps() != 0;
                for (unsigned tries = 0; !recovered.step_remap(); ++tries)
                {
                    check(tries < 8, "bounded remap");
                }
                check(!recovered.pending_remaps(), "all divergent write pointers reconciled");
                byte_buffer more(width * block, 0xa7);
                check(recovered.append_volume("test", 0, more) == visible, "resume after cut or advanced WP");
                recovered.flush();
                byte_buffer expected(oracle.data(), oracle.data() + visible * block);
                expected.insert(expected.end(), more.begin(), more.end());
                check(
                    recovered.read_volume("test", 0, visible + width) == expected,
                    "continued appends preserve the acknowledged partial stripe"
                );
                recovered.scrub();
            };
            native_rig control(base);
            unsigned ack = 0;
            const auto events = exercise(control, {}, ack);
            check(events && ack == 2 * width + 1, "control completes all barriers");
            const auto prior_ahead = ahead;
            for (auto fault :
                 {fault_kind::crash_before, fault_kind::crash_after, fault_kind::torn, fault_kind::dropped})
            {
                for (std::size_t point = 0; point < events; ++point)
                {
                    native_rig live(base);
                    unsigned witness = 0;
                    bool cut = false;
                    try
                    {
                        exercise(live, fault_plan{point, fault, 2048}, witness);
                    }
                    catch (const power_cut_event&)
                    {
                        cut = true;
                    }
                    check(cut, "each scheduled persistence fault actually fired");
                    for (auto policy :
                         {power_cut_policy::drop_all,
                          power_cut_policy::persist_all,
                          power_cut_policy::prefix,
                          power_cut_policy::random_subset})
                    {
                        auto rig = live.fork(policy, point + 71);
                        verify(rig, witness);
                        ++scenarios;
                    }
                }
            }
            check(ahead > prior_ahead, "observe an advanced pointer after the acknowledged FUA for each pointer model");
        }
        check(remapped && partial, "exercise partial stripes and actual recovery remaps");
        const auto* label = layout == raid_layout::stripe   ? "raid0"
                            : layout == raid_layout::raid10 ? "raid10"
                            : layout == raid_layout::raid5  ? "raid5"
                                                            : "raid6";
        std::cout << "  simulated " << label << " cases=" << scenarios << " after_fua=" << partial
                  << " ahead_after_fua=" << ahead << " remaps=" << remapped << '\n';
    }
}
} // namespace tau::shora::test
