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

// A cut on either scratch adapter keeps only the HDDs. Snapshot them
// here since a stripe adapter exception can be handled by RAM fallback.
struct scratch final : storage_device
{
    v9_media media;
    std::function<void()> cut;
    mutable unsigned reads = 0;
    unsigned writes = 0;

    explicit scratch(const char* id)
        : media(id, 1_MiB)
    {
    }

    const std::string& identity() const override
    {
        return media.identity;
    }

    std::uint64_t size() const override
    {
        return media.bytes;
    }

    byte_buffer read(std::uint64_t at, std::size_t n) const override
    {
        cut();
        ++reads;
        check(n == 4_KiB, "unexpected scratch read");
        auto data = media.read(at, n);
        cut();
        return data;
    }

    void write(std::uint64_t at, std::span<const std::uint8_t> data) override
    {
        cut();
        ++writes;
        check(data.size() == 4_KiB, "unexpected scratch write");
        media.overwrite(at, data);
        cut();
    }

    void flush() override
    {
        check(false, "scratch barrier");
    }
};

struct cuts
{
    std::size_t sites = 0, images = 0, assemblies = 0;
    bool staged = false;
    bool warmed = false;
    bool prefix = false;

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
                if (prefix)
                {
                    auto array = image.open(false);
                    shora_fs fs(*array, "files", shora_fs::mode::check);
                    const auto file = fs.lookup("prefix");
                    if (ack || (file && file->size))
                    {
                        check(
                            file && fs.read(file->ino, 0, 4_KiB) == byte_buffer(4_KiB, 0x37),
                            "lost earlier stripe patch during sync"
                        );
                    }
                }
                ++assemblies;
            }
        }
    }

    std::size_t exercise(const small_sync& edit, const v9_rig& seed, std::optional<fault_plan> fault)
    {
        v9_rig live(seed);
        array_options options;
        options.schedule_reclamation = true;
        options.retain_single_shards = true;
        options.io = std::make_shared<io::engine>(io::backend::simulated, 620);
        std::vector<v9_rig> snapshots;
        std::shared_ptr<scratch> file;
        std::shared_ptr<scratch> stripe;
        if (staged)
        {
            file = std::make_shared<scratch>("file");
            stripe = std::make_shared<scratch>("stripe");
            file->cut = stripe->cut = [&]
            {
                if (!fault)
                {
                    snapshots.emplace_back(live);
                }
            };
            options.stripe_stage = stripe;
        }
        auto array = live.open(true, options);
        shora_fs fs(*array, "files", shora_fs::mode::mount);
        if (staged)
        {
            fs.enable_staging(file);
        }
        if (warmed)
        {
            // Read one page of the same sealed proof before the edit.
            // Also snapshot immediately after demand and after the
            // relatime edit. Neither can publish file contents.
            const auto ino = fs.lookup("base").value().ino;
            const auto at = edit.offset / 64_KiB * 64_KiB;
            const auto count = array->read_stats().member_reads;
            check(
                std::ranges::equal(fs.read(ino, at, 4_KiB), std::span(edit.original).subspan(at, 4_KiB))
                    && array->read_stats().member_reads == count + 1,
                "cold page did not read one shard"
            );
            if (!fault)
            {
                verify(edit, live, false);
            }
            fs.touch_access(ino);
            if (!fault)
            {
                verify(edit, live, false);
            }
        }
        for (unsigned i = 0; i < 4; ++i)
        {
            auto& metadata = *live.metadata.simulated[i];
            auto& data = live.simulated[i]->data;
            metadata.reads = metadata.read_bytes = metadata.write_bytes = 0;
            data.reads = data.read_bytes = data.write_bytes = 0;
        }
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
            if (prefix)
            {
                // A bypass write owns a stripe slot before the file
                // drain switches the pending delta back to RAM.
                fs.write(fs.create("prefix").ino, 0, byte_buffer(4_KiB, 0x37));
                check(stripe->writes == 1, "missing earlier stripe patch");
            }
            edit.write(fs);
            if (!fault && staged)
            {
                snapshots.emplace_back(live);
            }
            fs.sync();
            check(!fault, "missed small sync fault");
            for (const auto& snapshot : snapshots)
            {
                verify(edit, snapshot, false);
            }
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
            if (live.metadata.config.layout == raid_layout::raid10)
            {
                std::cout << "  format " << fs.format_version() << (staged ? " staged " : " ordinary ")
                          << (edit.op == operation::overwrite ? "overwrite"
                              : edit.op == operation::append  ? "append"
                                                              : "create")
                          << (edit.seal ? " seal" : " tail") << (warmed ? " warm" : "") << (prefix ? " prefix" : "");
                if (staged)
                {
                    std::cout << " file W/R " << file->writes << '/' << file->reads << " stripe W/R " << stripe->writes
                              << '/' << stripe->reads;
                    const unsigned overwrite = edit.op == operation::overwrite;
                    check(file->writes == overwrite && file->reads == overwrite, "unexpected file staging I/O");
                    const unsigned patch = !edit.seal && !overwrite;
                    check(
                        stripe->writes == patch + prefix && stripe->reads == patch,
                        "redundant RAID scratch transfer"
                    );
                    const auto stats = array->concurrency_stats();
                    check(
                        !stats.stripe_stage_errors && !stats.stripe_stage_corrupt && !stats.stripe_stage_used_bytes,
                        "scratch fallback or leaked slot"
                    );
                }
                std::cout << " HDD data R/W and metadata R/W (KiB)";
                for (unsigned i = 0; i < 4; ++i)
                {
                    const auto& metadata = *live.metadata.simulated[i];
                    const auto& data = live.simulated[i]->data;
                    std::cout << "  " << data.read_bytes / 1_KiB << '/' << data.write_bytes / 1_KiB << ' '
                              << metadata.read_bytes / 1_KiB << '/' << metadata.write_bytes / 1_KiB;
                    check(data.write_bytes == (edit.seal ? 64_KiB : 0), "wrong seal size");
                    const unsigned old = !warmed && !edit.seal && edit.op != operation::create
                                         && (edit.op == operation::append || fs.format_version() == 4)
                                         && i == (edit.op == operation::append ? 1U : 0U);
                    check(data.reads == old && data.read_bytes == old * 64_KiB, "extra old data read");
                    const auto journal = edit.seal ? 4_KiB : prefix ? 12_KiB : 8_KiB;
                    check(!metadata.reads && metadata.write_bytes == (i % 2 ? journal : 0), "wrong journal I/O");
                }
                std::cout << '\n';
            }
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

static void run_barriers(unsigned layout, bool staged, bool warmed = false, bool prefix = false)
{
    if constexpr (per_request_durability)
    {
        return;
    }
    constexpr std::array layouts{raid_layout::raid10, raid_layout::raid5, raid_layout::raid6};
    cuts matrix;
    matrix.staged = staged;
    matrix.warmed = warmed;
    matrix.prefix = prefix;
    for (unsigned version : {3U, 4U})
    {
        if (staged && version == 4)
        {
            continue;
        }
        for (auto op : {operation::append, operation::overwrite, operation::create})
        {
            for (bool seal : {false, true})
            {
                if ((warmed && (seal || op == operation::create)) || (prefix && (seal || op != operation::overwrite)))
                {
                    continue;
                }
                v9_rig seed({layouts.at(layout), 4}, 12, 32_MiB);
                const small_sync edit(op, seal, seed.metadata.config);
                edit.seed(seed, version);
                if (!staged && !warmed && op == operation::overwrite && !seal)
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

void shorafs_barrier_tests(unsigned layout)
{
    run_barriers(layout, false);
}

void shorafs_stage_sync()
{
    run_barriers(0, true);
    run_barriers(0, true, true);
    run_barriers(0, true, false, true);
    run_barriers(0, false, true);
}
} // namespace tau::shora::test
