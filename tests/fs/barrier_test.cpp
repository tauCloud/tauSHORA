#include <tau/shora/io/engine.hpp>
#include "../support/cases.hpp"
#include "../support/small_sync.hpp"

#include <bit>
#include <future>
#include <iostream>

namespace tau::shora::test
{
namespace
{
using operation = small_sync::operation;

// Synchronize the three native callers after they have taken the same
// target. Only the owner accesses shora_fs, as on the mount.
void group_commit(const v9_rig& seed)
{
    std::mutex mutex;
    std::condition_variable ready;
    unsigned arrived = 0;
    bool armed = false;
    array_options options;
    options.io = std::make_shared<io::engine>(io::backend::threads);
    options.test_hook = [&](std::string_view point, std::uint64_t)
    {
        if (armed && point == "flush.forced")
        {
            std::unique_lock lock(mutex);
            ++arrived;
            ready.notify_all();
            require(
                ready.wait_for(lock, std::chrono::seconds(10), [&] { return arrived >= 3; }),
                errc::io,
                "concurrent flush timeout"
            );
        }
        return false;
    };
    v9_rig live(seed);
    auto array = live.open(true, options);
    shora_fs fs(*array, "files", shora_fs::mode::mount);
    const auto prior = array->concurrency_stats().journal_transactions;
    const auto before = fs.tree_stats().payload_read;
    const auto ino = fs.lookup("base").value().ino;
    fs.write(ino, 512, byte_buffer(512, 0x72));
    check(fs.tree_stats().payload_read == before + 64_KiB, "prefix, suffix and split need one checked interval");
    armed = true;
    std::array<std::future<void>, 3> waiters;
    for (auto& waiter : waiters)
    {
        waiter = std::async(std::launch::async, [&] { array->flush(); });
    }
    for (auto& waiter : waiters)
    {
        waiter.get();
    }
    fs.sync();
    check(
        arrived == 3 && array->concurrency_stats().journal_transactions == prior + 1,
        "concurrent callers did not share one journal commit"
    );
}

// The simulated backend cannot complete anything until a waiting reap.
// Counting FLUSHes alone would miss a loop of one-member batches.
void check_rounds(const v9_rig& live, std::span<const io::sim_event> trace, bool seal)
{
    const auto phase = [&](io::opcode op, bool fua, unsigned slots)
    {
        for (bool completion : {false, true})
        {
            auto remaining = slots;
            while (remaining)
            {
                check(!trace.empty(), "missing member command");
                const auto& e = trace.front();
                check(e.op == op && e.fua == fua && e.completion == completion, "serialized or unordered member batch");
                unsigned member = 0;
                while (member < 4
                       && e.device != (fua ? live.metadata.devices[member].get() : live.devices[member].get()))
                {
                    ++member;
                }
                check(remaining & (1U << member), "wrong member or duplicate command");
                remaining &= ~(1U << member);
                trace = trace.subspan(1);
            }
        }
    };
    if (seal)
    {
        phase(io::opcode::write, false, 15);
        phase(io::opcode::zone_close, false, 15);
        phase(io::opcode::flush, false, 15);
    }
    const auto layout = live.metadata.config.layout;
    phase(
        io::opcode::write,
        true,
        layout == raid_layout::raid10  ? 0b1010U
        : layout == raid_layout::raid5 ? 0b1001U
                                       : 0b1011U
    );
    check(trace.empty(), "extra member commands after journal publication");
}

struct cuts
{
    std::size_t sites = 0, images = 0, assemblies = 0;

    void verify(const small_sync& edit, const v9_rig& live, bool ack)
    {
        // Only dirty caches make distinct choices. Each data cache has
        // at most one pending write here. FUA bypasses the metadata cache.
        unsigned dirty = 0;
        for (unsigned m = 0; m < 4; ++m)
        {
            check(!live.metadata.simulated[m]->dirty(), "unexpected buffered journal writes");
            if (live.simulated[m]->data.dirty())
            {
                dirty |= 1U << m;
            }
        }
        const auto layout = live.metadata.config.layout;
        for (unsigned keep = 0; keep < 16; ++keep)
        {
            if (keep & ~dirty)
            {
                continue;
            }
            v9_rig image(live);
            ++images;
            for (unsigned m = 0; m < 4; ++m)
            {
                if (keep & (1U << m))
                {
                    live.simulated[m]->data.cut_into(*image.media[m], power_cut_policy::persist_all, 0);
                }
            }
            for (unsigned lost = 0; lost < 16; ++lost)
            {
                const bool double_parity = layout == raid_layout::raid6 && std::popcount(lost) == 2;
                const bool mirrored = layout == raid_layout::raid10 && !(lost & (lost >> 2));
                if (std::popcount(lost) > 1 && !double_parity && !mirrored)
                {
                    continue;
                }
                std::set<std::uint32_t> missing;
                for (unsigned m = 0; m < 4; ++m)
                {
                    if (lost & (1U << m))
                    {
                        missing.insert(m);
                    }
                }
                image.restart(missing);
                edit.verify(image, ack);
                ++assemblies;
            }
        }
    }

    std::size_t exercise(const small_sync& edit, const v9_rig& seed, std::optional<fault_plan> fault)
    {
        v9_rig live(seed);
        array_options options;
        options.schedule_reclamation = true;
        options.io = std::make_shared<io::engine>(io::backend::simulated, 620);
        auto array = live.open(true, options);
        shora_fs fs(*array, "files", shora_fs::mode::mount);
        auto& scheduler = *live.metadata.scheduler;
        const auto first = scheduler.events;
        const auto start = options.io->trace().size();
        if (fault)
        {
            scheduler.plan = fault;
            scheduler.plan->event += first;
        }
        try
        {
            const auto prior = fs.tree_stats().payload_read;
            edit.write(fs);
            fs.sync();
            check(!fault, "missed small sync fault");
            const auto events = scheduler.events;
            fs.sync();
            check(events == scheduler.events, "clean sync issued a barrier");
            const auto trace = options.io->trace();
            auto commands = std::span(trace).subspan(start);
            while (!commands.empty() && commands.front().op == io::opcode::read)
            {
                commands = commands.subspan(1);
            }
            check_rounds(live, commands, edit.seal);
            if (edit.op == operation::append)
            {
                check(fs.tree_stats().payload_read - prior <= 64_KiB, "read the append interval twice");
            }
        }
        catch (const power_cut_event&)
        {
            check(fault && fault->fault != fault_kind::io_error, "unexpected sync cut");
        }
        catch (const error& e)
        {
            if (!fault || fault->fault != fault_kind::io_error || e.code != errc::io)
            {
                throw;
            }
            check(array->poisoned(), "failed member did not poison sync");
            rejects([&] { fs.sync(); });
        }
        verify(edit, live, !fault);
        return scheduler.events - first;
    }
};
} // namespace

void shorafs_barrier_tests(unsigned layout)
{
    if constexpr (per_request_durability)
    {
        return;
    }
    constexpr std::array layouts{raid_layout::raid10, raid_layout::raid5, raid_layout::raid6};
    cuts matrix;
    for (unsigned version : {3U, 4U})
    {
        for (auto op : {operation::append, operation::overwrite, operation::create})
        {
            for (bool seal : {false, true})
            {
                v9_rig seed({layouts.at(layout), 4}, 12, 32_MiB);
                const small_sync edit(op, seal, seed.metadata.config);
                edit.seed(seed, version);
                if (op == operation::overwrite && !seal)
                {
                    group_commit(seed);
                }
                const auto sites = matrix.exercise(edit, seed, {});
                check(sites == (seal ? 16 : 0) + seed.metadata.config.parity() + 1, "unexpected persistence sites");
                matrix.sites += sites;
                for (std::size_t i = 0; i < sites; ++i)
                {
                    for (auto kind :
                         {fault_kind::crash_before,
                          fault_kind::crash_after,
                          fault_kind::torn,
                          fault_kind::dropped,
                          fault_kind::io_error})
                    {
                        matrix.exercise(edit, seed, fault_plan{i, kind, 511});
                    }
                }
            }
        }
    }
    std::cout << "  " << matrix.sites << " sites x 5 faults, including successful controls " << matrix.images
              << " images, " << matrix.assemblies << " assemblies\n";
}
} // namespace tau::shora::test
