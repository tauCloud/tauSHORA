// Isolate device barriers from seek, transfer and host costs. The model
// uses deterministic inline queues. Wall samples use the mount's workers.
#include <tau/shora/device/timed_device.hpp>
#include <tau/shora/io/engine.hpp>
#include "../tests/support/small_sync.hpp"

#include <iostream>

using namespace tau::shora;
using namespace tau::shora::test;

namespace
{
using operation = small_sync::operation;
using timer = std::chrono::steady_clock;

enum class mode
{
    model,
    parallel,
    shared
};

void sample(const v9_rig& seed, const small_sync& edit, unsigned version, mode service, unsigned trial)
{
    std::mutex disk;
    v9_rig live(seed);
    auto model = std::make_shared<timing_model>(4);
    for (unsigned m = 0; m < 4; ++m)
    {
        auto member = make_timed_member(model, m, live.metadata.devices[m], live.devices[m]);
        live.metadata.devices[m] = member.metadata;
        live.devices[m] = member.data;
    }
    array_options options;
    options.schedule_reclamation = true;
    if (service != mode::model)
    {
        options.io = std::make_shared<io::engine>(io::backend::threads);
    }
    auto array = live.open(true, options);
    shora_fs fs(*array, "files", shora_fs::mode::mount);
    if (service != mode::model)
    {
        // Both views of a timed member flush its metadata cache. Charge
        // exactly once per FLUSH, and once per journal range FUA.
        for (auto& dev : live.metadata.simulated)
        {
            dev->before_barrier = [&]
            {
                std::unique_lock lock(disk, std::defer_lock);
                if (service == mode::shared)
                {
                    lock.lock();
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            };
        }
    }
    const auto before = model->counters();
    const auto prior = array->concurrency_stats();
    const auto start = model->sync();
    const auto begin = timer::now();
    // The prefix read and the split read (if any) are synchronous even
    // when the mirror selector chooses different slots. End the write
    // before issuing the sync regardless of replica placement.
    model->set_queued(true);
    edit.write(fs);
    model->sync();
    model->set_queued(false);
    fs.sync();
    const auto wall = std::chrono::duration_cast<std::chrono::nanoseconds>(timer::now() - begin).count();
    const auto elapsed = model->sync() - start;
    const auto after = model->counters();
    const auto stats = array->concurrency_stats();
    const auto* const name = edit.op == operation::overwrite ? "overwrite"
                             : edit.op == operation::append  ? "append"
                                                             : "create";
    const auto* const policy = service == mode::model ? "model" : service == mode::parallel ? "parallel" : "shared";
    std::cout << version << ',' << seed.metadata.config.name() << ',' << name << ',' << edit.offset << ','
              << (edit.seal ? "seal" : "tail") << ',' << policy << ',' << trial << ','
              << (service == mode::model ? elapsed : wall) << ','
              << stats.journal_transactions - prior.journal_transactions << ','
              << stats.journal_groups - prior.journal_groups << ',' << stats.full_checkpoints - prior.full_checkpoints;
    for (unsigned i = 0; i < 4; ++i)
    {
        const auto io = after[i] - before[i];
        std::cout << ',' << io.reads << ',' << io.read_bytes << ',' << io.data_writes << ',' << io.data_write_bytes
                  << ',' << io.zone_commands << ',' << io.flushes << ',' << io.metadata_writes << ','
                  << io.metadata_write_bytes << ',' << io.fua_writes;
    }
    std::cout << '\n';
    auto image = live.fork(power_cut_policy::drop_all);
    edit.verify(image, true);
}
} // namespace

int main()
{
    check(!per_request_durability, "barrier benchmark requires write-back");
    std::cout << "format,layout,op,offset,path,mode,trial,ns,transactions,groups,checkpoints";
    for (unsigned i = 0; i < 4; ++i)
    {
        for (const auto* field :
             {"reads", "read_bytes", "writes", "data_bytes", "zone_ops", "flush", "meta_writes", "meta_bytes", "fua"})
        {
            std::cout << ',' << field << i;
        }
    }
    std::cout << '\n';
    for (unsigned version : {3U, 4U})
    {
        for (auto layout : {raid_layout::raid10, raid_layout::raid5, raid_layout::raid6})
        {
            for (auto op : {operation::overwrite, operation::append, operation::create})
            {
                for (bool seal : {false, true})
                {
                    v9_rig seed({layout, 4}, 12, 32_MiB);
                    const small_sync edit(op, seal, seed.metadata.config);
                    edit.seed(seed, version);
                    sample(seed, edit, version, mode::model, 0);
                    for (unsigned trial = 0; trial < 5; ++trial)
                    {
                        sample(seed, edit, version, mode::parallel, trial);
                        sample(seed, edit, version, mode::shared, trial);
                    }
                }
            }
        }
    }
}
