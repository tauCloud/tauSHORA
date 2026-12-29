// Deterministic request order at the filesystem guard. No host latency or
// background maintenance. Each CSV row ends at a completed durability point.
#include <tau/shora/device/timed_device.hpp>
#include <tau/shora/fs/shora_fs.hpp>
#include "v9-scratch.hpp"

#include <future>
#include <iostream>
#include <random>

using namespace tau::shora;
using namespace tau::shora::test;

namespace
{
constexpr auto volume = "files";

struct sample
{
    stripe_array& array;
    timing_model& model;
    const metadata_counts& cmr;
    const char* layout;

    void measure(const char* name, unsigned count, auto operation)
    {
        for (unsigned i = 0; i < count; ++i)
        {
            const auto before = model.totals();
            const auto metadata = cmr;
            const auto initial = array.concurrency_stats();
            const auto start = model.sync();
            operation(i);
            const auto elapsed = model.sync() - start;
            const auto io = model.totals() - before;
            const auto stats = array.concurrency_stats();
            const auto transactions = stats.journal_transactions - initial.journal_transactions;
            const auto checkpoints = stats.full_checkpoints - initial.full_checkpoints;
            // Only journal writes use FUA here. The timed adapter counts
            // checkpoint write_durable as a normal CMR write and FLUSH.
            const auto journal = cmr.fua - metadata.fua;
            const auto pages = cmr.writes - metadata.writes;
            check(journal == io.fua_writes && journal + pages == io.metadata_writes, "member write accounting");
            check((journal != 0) == (transactions != 0) && (pages != 0) == (checkpoints != 0), "CMR attribution");
            std::cout << layout << ',' << name << ',' << i << ',' << io.commands << ',' << io.reads << ','
                      << io.read_bytes << ',' << io.data_writes + io.metadata_writes << ','
                      << io.data_write_bytes + io.metadata_write_bytes << ',' << io.data_writes << ','
                      << io.data_write_bytes << ',' << io.flushes << ',' << io.dirty_flushes << ',' << io.fua_writes
                      << ',' << io.readback_seeks + io.other_seeks << ',' << transactions << ','
                      << stats.journal_groups - initial.journal_groups << ',' << journal << ',' << checkpoints << ','
                      << pages << ',' << io.zone_commands << ',' << io.drive_zone_reports << ',' << elapsed << '\n';
        }
    }
};

void probe(raid_layout layout, auto workload)
{
    const raid_config config{layout, 4};
    v9_rig rig(config, 12);
    auto model = std::make_shared<timing_model>(config.members);
    auto cmr = std::make_shared<metadata_counts>();
    for (unsigned m = 0; m < config.members; ++m)
    {
        auto metadata = std::make_shared<counted_metadata>(rig.metadata.devices[m], cmr);
        auto disk = make_timed_member(model, m, metadata, rig.devices[m]);
        rig.metadata.devices[m] = disk.metadata;
        rig.devices[m] = disk.data;
    }
    array_options options;
    options.schedule_reclamation = true;
    options.journal_bytes = 4_MiB;
    auto array = rig.create(8, 64_KiB, options);
    array->create_volume(volume, 8);
    shora_fs fs(*array, volume, shora_fs::mode::format, 4096, 3);
    sample run{*array, *model, *cmr, config.name()};
    workload(run, fs);
    auto image = rig.fork(power_cut_policy::drop_all);
    auto recovered = image.open(false);
    shora_fs cold(*recovered, volume, shora_fs::mode::check);
    check(cold.entry_count() == fs.entry_count(), "lost files");
    for (const auto& f : fs.list())
    {
        const auto saved = cold.lookup(f.name);
        check(
            saved && saved->size == f.size && cold.read(saved->ino, 0, f.size) == fs.read(f.ino, 0, f.size),
            "cold readback"
        );
    }
}

void publish(raid_layout layout, const char* name, std::size_t bytes, bool rename, bool file_sync)
{
    probe(
        layout,
        [&](sample& run, shora_fs& fs)
        {
            run.measure(
                name,
                64,
                [&](unsigned i)
                {
                    const auto dest = "file-" + std::to_string(i);
                    const auto ino = fs.create(rename ? "pending" : dest).ino;
                    run.model.sync();
                    fs.write(ino, 0, byte_buffer(bytes, i + 1));
                    run.model.sync();
                    if (file_sync)
                    {
                        fs.sync();
                        run.model.sync();
                    }
                    if (rename)
                    {
                        fs.rename("pending", dest);
                        run.model.sync();
                    }
                    fs.sync(); // fsyncdir uses the same global barrier
                }
            );
        }
    );
}

void appends(raid_layout layout, unsigned files)
{
    probe(
        layout,
        [&](sample& run, shora_fs& fs)
        {
            std::vector<std::uint64_t> logs;
            logs.reserve(files);
            for (unsigned i = 0; i < files; ++i)
            {
                logs.push_back(fs.create("log-" + std::to_string(i)).ino);
            }
            fs.sync();
            run.measure(
                files == 1 ? "append" : "append3",
                64,
                [&](unsigned i)
                {
                    // Admit the writes in file order. All three syncs are then
                    // interchangeable, serialized just like the mount callbacks.
                    std::mutex guard;
                    std::vector<std::future<void>> syncs;
                    std::unique_lock hold(guard);
                    for (auto ino : logs)
                    {
                        fs.write(ino, i * 4_KiB, byte_buffer(4_KiB, i + ino));
                        run.model.sync();
                        if (files == 1)
                        {
                            fs.sync();
                            return;
                        }
                        syncs.push_back(
                            std::async(
                                std::launch::async,
                                [&]
                                {
                                    const std::scoped_lock lock(guard);
                                    fs.sync();
                                    run.model.sync();
                                }
                            )
                        );
                    }
                    hold.unlock();
                    for (auto& done : syncs)
                    {
                        done.get();
                    }
                }
            );
        }
    );
}

enum class policy
{
    ordinary,
    split,
    staged
};

void overwrites(raid_layout layout, const char* name, bool mixed, unsigned batch, policy mode = policy::ordinary)
{
    probe(
        layout,
        [&](sample& run, shora_fs& fs)
        {
            if (mode == policy::split)
            {
                fs.configure_split_cache(1_MiB);
            }
            if (mode == policy::staged)
            {
                fs.enable_staging(std::make_shared<v9_scratch>("scratch", 1_MiB));
            }
            const auto side = fs.create("side").ino;
            fs.write(side, 0, byte_buffer(1_MiB, 1));
            const auto stream = mixed ? fs.create("stream").ino : 0;
            fs.sync();
            std::mt19937 rng(620); // NOLINT(bugprone-random-generator-seed) Fixed workload.
            run.measure(
                name,
                (mixed ? 16 : 64) / batch,
                [&](unsigned i)
                {
                    for (unsigned j = 0; j < batch; ++j)
                    {
                        const auto step = i * batch + j;
                        if (mixed)
                        {
                            fs.write(stream, step * 1_MiB, byte_buffer(1_MiB, step + 2));
                            run.model.sync();
                        }
                        fs.write(side, (rng() % 256) * 4_KiB, byte_buffer(4_KiB, step + 2));
                        run.model.sync();
                    }
                    fs.sync();
                    check(!fs.staging_stats().dirty, "sync left staged data");
                    if (mixed && (i + 1) * batch == 16)
                    {
                        run.model.sync();
                        fs.sync(); // stream's final sync
                    }
                }
            );
            check(mode != policy::staged || fs.staging_stats().staged == 64 * 4_KiB, "unexercised stage");
            check(mode != policy::split || fs.tree_stats().split_cache_hits, "unexercised split cache");
        }
    );
}

void boundary(sample& run, shora_fs& fs)
{
    const auto ino = fs.create("log").ino;
    const auto stripe = run.array.stripe_bytes();
    run.measure(
        "checkpoint",
        1,
        [&](unsigned)
        {
            fs.write(ino, 0, byte_buffer(stripe, 1));
            run.model.sync();
            run.array.checkpoint();
        }
    );
    run.measure(
        "after-checkpoint",
        1,
        [&](unsigned)
        {
            fs.write(ino, stripe, byte_buffer(4_KiB, 2));
            run.model.sync();
            fs.sync();
        }
    );
    run.measure("clean", 1, [&](unsigned) { fs.sync(); });
}
} // namespace

int main()
{
    check(!per_request_durability, "sync benchmark requires write-back");
    std::cout << "layout,op,index,commands,reads,read_bytes,writes,write_bytes,data_writes,data_bytes,flushes,"
                 "dirty_flushes,fua,seeks,transactions,groups,journal_writes,checkpoints,checkpoint_writes,"
                 "zone_commands,reports,virtual_ns\n";
    for (auto layout : {raid_layout::stripe, raid_layout::raid10, raid_layout::raid5, raid_layout::raid6})
    {
        publish(layout, "create4", 4_KiB, false, true);
        publish(layout, "create64", 64_KiB, false, true);
        publish(layout, "rename", 4_KiB, true, false);
        publish(layout, "sync-rename", 4_KiB, true, true);
        appends(layout, 1);
        appends(layout, 3);
        overwrites(layout, "random8", false, 8);
        overwrites(layout, "mixed", true, 1);
        overwrites(layout, "mixed8", true, 8);
        overwrites(layout, "random8-staged", false, 8, policy::staged);
        overwrites(layout, "random8-split", false, 8, policy::split);
        overwrites(layout, "mixed-split", true, 1, policy::split);
        overwrites(layout, "mixed8-split", true, 8, policy::split);
        probe(layout, boundary);
    }
}
