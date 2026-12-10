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
} // namespace tau::shora::test
