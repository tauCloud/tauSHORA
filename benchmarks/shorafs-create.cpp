// Single-client foreground cost, without FUSE, tick or maintenance.
#include <tau/shora/device/timed_device.hpp>
#include <tau/shora/fs/shora_fs.hpp>
#include <tau/shora/io/engine.hpp>
#include <tau/shora/io/path_timing.hpp>
#include "v9-scratch.hpp"

#include <ctime>
#include <iostream>

using namespace tau::shora;
using namespace tau::shora::test;

namespace
{
constexpr raid_config layout{raid_layout::raid10, 4};
constexpr physical_geometry geometry{4096, 2048, 2048, 0, 0};
constexpr auto volume = "files";
constexpr unsigned members = 4, physical = 12, logical = 8;
constexpr unsigned count = 1024;

struct journal_io
{
    std::uint64_t writes = 0, bytes = 0;
};

struct trial
{
    stripe_array& array;
    shora_fs& fs;
    const timing_model* model = nullptr;
    const journal_io* journal = nullptr;
    unsigned directories = 0;

    void measure(const char* label, unsigned n, auto operation) const
    {
        const auto prior = journal ? *journal : journal_io{};
        const auto initial = array.concurrency_stats();
        const auto index = array.index_stats("fs/files");
        const auto work = fs.work_counters();
        const auto before = model ? model->totals() : member_io_counters{};
        io::path_timing path;
        using clock = std::chrono::steady_clock;
        const auto cpu = std::clock();
        const auto start = clock::now();
        {
            const io::path_timing::capture capture(path);
            for (unsigned i = 0; i < n; ++i)
            {
                operation(i);
            }
        }
        const auto elapsed = std::chrono::duration<double, std::micro>(clock::now() - start).count();
        const auto process = std::clock() - cpu;
        const auto stats = array.concurrency_stats();
        const auto after = fs.work_counters();
        std::cout << (model ? "memory" : "files") << ',' << label << ',' << n << ',' << elapsed / n << ','
                  << static_cast<double>(process) * 1e6 / CLOCKS_PER_SEC / n << ','
                  << stats.admissions - initial.admissions << ',' << after.placement_scans - work.placement_scans << ','
                  << after.tail_hits - work.tail_hits << ',' << array.index_stats("fs/files").writes - index.writes
                  << ',' << stats.budget_waits - initial.budget_waits << ','
                  << stats.journal_transactions - initial.journal_transactions << ','
                  << stats.full_checkpoints - initial.full_checkpoints << ','
                  << stats.journal_flush_ns - initial.journal_flush_ns << ','
                  << stats.journal_fua_ns - initial.journal_fua_ns;
        for (auto ns : path.ns)
        {
            std::cout << ',' << ns;
        }
        if (model)
        {
            const auto delta = model->totals() - before;
            std::cout << ',' << delta.data_writes << ',' << delta.metadata_writes << ',' << delta.flushes << ','
                      << delta.engine_zone_report_calls << ',' << delta.zone_commands;
        }
        else
        {
            std::cout << ",,,,,";
        }
        if (directories)
        {
            std::cout << ',' << fs.format_version() << ',' << directories;
            if (model)
            {
                const auto delta = model->totals() - before;
                const auto writes = journal->writes - prior.writes;
                const auto bytes = journal->bytes - prior.bytes;
                std::cout << ',' << delta.data_write_bytes << ',' << writes << ',' << bytes << ','
                          << delta.metadata_writes - writes << ',' << delta.metadata_write_bytes - bytes << ','
                          << delta.fua_writes;
            }
            else
            {
                std::cout << ",,,,,,";
            }
        }
        std::cout << '\n';
    }
};

void workload(stripe_array& array, const timing_model* model)
{
    const byte_buffer payload(16_KiB, 73);
    array.create_volume(volume, logical);
    {
        shora_fs fs(array, volume, shora_fs::mode::format, 2048, 3);
        const trial run{array, fs, model};
        run.measure(
            "create-write",
            count,
            [&](unsigned i)
            {
                const auto ino = fs.create("f" + std::to_string(i)).ino;
                fs.write(ino, 0, payload);
            }
        );
        run.measure("sync", 1, [&](unsigned) { fs.sync(); });
        const auto saved = fs.lookup("f17");
        check(saved && fs.read(saved->ino, 0, payload.size()) == payload, "bad first write");
        run.measure("unlink", count, [&](unsigned i) { fs.unlink("f" + std::to_string(i)); });
        fs.sync();
        const auto empty = [&](unsigned i) { fs.create("e" + std::to_string(i)); };
        run.measure("empty", 1000, empty);
        run.measure("grow", 9000, [&](unsigned i) { empty(i + 1000); });
        check(fs.entry_count() == 10000, "short directory");
        run.measure("unlink-empty", 10000, [&](unsigned i) { fs.unlink("e" + std::to_string(i)); });
        fs.sync();
    }
    for (bool stage : {false, true})
    {
        for (bool pipeline : {false, true})
        {
            shora_fs fs(array, volume, shora_fs::mode::mount);
            if (stage)
            {
                fs.enable_staging(std::make_shared<v9_scratch>("stage", 4_MiB));
            }
            if (pipeline)
            {
                fs.enable_append_batching(true);
            }
            std::array<std::uint64_t, 256> files{};
            for (unsigned i = 0; i < files.size(); ++i)
            {
                files[i] = fs.create("w" + std::to_string(i)).ino;
            }
            fs.sync();
            const trial run{array, fs, model};
            const auto* label = stage ? (pipeline ? "both" : "stage") : (pipeline ? "pipeline" : "first");
            run.measure(label, files.size(), [&](unsigned i) { fs.write(files[i], 0, payload); });
            check(!fs.staging_stats().dirty && !fs.work_counters().append_calls, "buffered extension");
            for (unsigned i = 0; i < files.size(); ++i)
            {
                fs.unlink("w" + std::to_string(i));
            }
            fs.sync();
        }
    }
}

// Measure the same short names and fanout as shorafs-create.py. A
// separate barrier between phases keeps earlier work out of the next one.
void matrix(
    stripe_array& array,
    const timing_model* model,
    const journal_io& journal,
    unsigned version,
    unsigned n,
    unsigned dirs
)
{
    array.create_volume(volume, logical);
    shora_fs fs(array, volume, shora_fs::mode::format, 8192, version);
    const trial run{array, fs, model, &journal, dirs};
    std::vector<std::uint64_t> parents;
    parents.reserve(dirs);
    for (unsigned i = 0; i < dirs; ++i)
    {
        parents.push_back(fs.mkdir("d" + std::to_string(i)).ino);
    }
    const byte_buffer payload(4_KiB, 'x');
    std::vector<std::string> names;
    names.reserve(n);
    for (unsigned i = 0; i < n; ++i)
    {
        names.push_back("f" + std::to_string(i));
    }
    const auto phase = [&](const char* label, auto operation)
    { run.measure(label, n, [&](unsigned i) { operation(names[i], parents[i % dirs]); }); };
    fs.sync();
    phase("create", [&](const auto& name, auto parent) { fs.create(name, parent); });
    fs.sync();
    for (unsigned i = 0; i < n; ++i)
    {
        fs.unlink(names[i], parents[i % dirs]);
    }
    fs.sync();
    const auto write = [&](const auto& name, auto parent)
    {
        const auto ino = fs.create(name, parent).ino;
        fs.write(ino, 0, payload);
    };
    phase("write", write);
    run.measure("barrier", 1, [&](unsigned) { fs.sync(); });
    phase(
        "stat",
        [&](const auto& name, auto parent)
        { check(fs.lookup(name, parent).value().size == payload.size(), "wrong size"); }
    );
    phase(
        "read",
        [&](const auto& name, auto parent)
        {
            const auto ino = fs.lookup(name, parent).value().ino;
            check(fs.stat(ino) && fs.read(ino, 0, payload.size()) == payload, "bad read");
            fs.touch_access(ino);
        }
    );
    fs.sync();
    phase("rename", [&](const auto& name, auto parent) { fs.rename(name, "r" + name, parent, parent); });
    fs.sync();
    phase("unlink", [&](const auto& name, auto parent) { fs.unlink("r" + name, parent); });
    fs.sync();
    phase(
        "fsync",
        [&](const auto& name, auto parent)
        {
            write(name, parent);
            fs.sync();
        }
    );
}

void run(bool files, unsigned version = 3, unsigned n = 0, unsigned dirs = 0, unsigned budget = 4)
{
    constexpr physical_geometry large{4096, 4096, 4096, 0, 0};
    const auto& shape = dirs ? large : geometry;
    const auto metadata = dirs ? 128_MiB : 64_MiB;
    array_options options;
    options.schedule_reclamation = true;
    options.format_version = 9;
    options.commit_hard_bytes = budget * 1_MiB;
    journal_io journal;
    const auto execute = [&](stripe_array& array, const timing_model* model)
    {
        if (dirs)
        {
            matrix(array, model, journal, version, n, dirs);
        }
        else
        {
            workload(array, model);
        }
    };
    if (files)
    {
        temp_directory scratch;
        std::array<std::string, members> paths;
        for (unsigned i = 0; i < members; ++i)
        {
            paths[i] = (scratch.path / std::to_string(i)).string();
            file_zoned_device::create(paths[i], shape, physical, metadata);
        }
        const auto disks = open_zoned_files(paths, true, true);
        options.io = std::make_shared<io::engine>(io::backend::threads);
        auto store = checkpoint_store::create(disks.metadata, layout, "create");
        stripe_array array(std::move(store), disks.data, logical, 64_KiB, false, options);
        execute(array, nullptr);
        return;
    }
    v9_rig rig(layout, physical, metadata, shape);
    auto model = std::make_shared<timing_model>(members);
    for (unsigned i = 0; i < members; ++i)
    {
        auto disk = make_timed_member(model, i, rig.metadata.devices[i], rig.devices[i]);
        rig.metadata.devices[i] = disk.metadata;
        rig.devices[i] = disk.data;
    }
    auto array = rig.create(logical, 64_KiB, options);
    const auto ring = array->journal_layout();
    const auto first = checkpoint_store::media_size + ring.region_offset;
    for (auto& device : rig.metadata.simulated)
    {
        device->observe_write = [&](auto offset, auto size)
        {
            if (offset >= first && offset < first + ring.region_bytes)
            {
                ++journal.writes;
                journal.bytes += size;
            }
        };
    }
    execute(*array, model.get());
}
} // namespace

int main(int argc, char** argv)
{
    const bool files = argc >= 2 && std::string_view(argv[1]) == "--files";
    const auto first = files ? 2 : 1;
    const bool all = argc == first + 2 && std::string_view(argv[first]) == "--matrix";
    check(
        !per_request_durability && (argc == first || all),
        "usage in write-back mode: shora_fs_create [--files] [--matrix 4|8]"
    );
    std::cout << "backend,op,count,us_per_op,cpu_us_per_op,edits,scans,tail_hits,index_writes,waits,transactions,"
                 "checkpoints,flush_ns,fua_ns";
    for (auto name : io::path_timing::names)
    {
        std::cout << ',' << name << "_ns";
    }
    std::cout << ",data_writes,metadata_writes,flushes,reports,zone_commands";
    if (all)
    {
        const std::string_view budget = argv[first + 1];
        check(budget == "4" || budget == "8", "expected 4 or 8 MiB");
        std::cout << ",format,dirs,data_bytes,journal_writes,journal_bytes,checkpoint_writes,checkpoint_bytes,fua\n";
        for (auto version : {3U, 4U})
        {
            for (auto n : {1000U, 20000U})
            {
                for (auto dirs : {1U, 64U})
                {
                    run(files, version, n, dirs, budget == "4" ? 4 : 8);
                }
            }
        }
        return 0;
    }
    std::cout << '\n';
    run(files);
}
