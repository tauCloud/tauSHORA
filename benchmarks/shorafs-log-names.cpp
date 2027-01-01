// Device work for the logged small-file packet experiment. Use a fixed
// arrival clock so that host speed cannot change the expiry schedule.
#include <tau/shora/fs/logged_session.hpp>
#include "../tests/support/v9.hpp"
#include "log-timing.hpp"

#include <iostream>

namespace
{
using namespace tau::shora;
using namespace tau::shora::test;

void model()
{
    v9_rig rig{{raid_layout::raid10, 4}, 16, 512_MiB, hc620_geometry};
    {
        auto array = rig.create(10, 64_KiB);
        array->create_volume("files", 8);
        shora_fs fs(*array, "files", shora_fs::mode::format, 16384, 3);
        fs.sync();
        array->checkpoint();
    }
    rig.restart();
    zoned_file_set members{rig.metadata.devices, rig.devices};
    const auto scheduler = rig.metadata.scheduler;
    auto leg = std::make_shared<v9_device>(std::make_shared<v9_media>("log", 4_GiB), scheduler);
    write_log::devices logs{leg};
    write_log_fence::bind(members, "files", logs, write_log_fence::mode::single);
    const auto disks = std::make_shared<timing_model>(4, log_member(false));
    for (unsigned i = 0; i < 4; ++i)
    {
        const auto disk = make_timed_member(disks, i, members.metadata[i], members.data[i]);
        members.metadata[i] = disk.metadata;
        members.data[i] = disk.data;
    }
    auto optane = log_leg;
    optane.realtime = false;
    const auto flash = std::make_shared<timing_model>(1, optane);
    auto dummy = std::make_shared<v9_zoned>(std::make_shared<v9_media>("unused", hc620_geometry, 1), scheduler);
    logs[0] = make_timed_member(flash, 0, leg, dummy).metadata;
    std::int64_t stamp = 100'000'000'000;
    logged_session fs(members, "files", logs, logged_session::mode::writable, {}, [&] { return stamp; });
    std::mutex mutex;
    fs.enable_pipeline(mutex, io::backend::inline_only);
    std::unique_lock lock(mutex);
    const byte_buffer page(4_KiB, 55);
    auto previous = disks->totals();
    auto log = flash->totals();
    auto visits = fs.stats().directory_visits;
    auto time = disks->sync();
    auto leg_time = flash->sync();
    std::uint64_t turns = 0;
    // Each log body has one flush. Head publication uses separate FUAs.
    auto report = [&](const char* phase)
    {
        auto disk = disks->totals() - previous;
        auto cost = flash->totals() - log;
        std::cout << phase << " visits=" << fs.stats().directory_visits - visits << " turns=" << turns
                  << " reads=" << disk.reads << " data=" << disk.data_reads << " member_flush=" << disk.flushes
                  << " commits=" << cost.flushes << " hdd_us=" << (disks->sync() - time) / 1000
                  << " log_us=" << (flash->sync() - leg_time) / 1000 << '\n';
        visits = fs.stats().directory_visits;
        previous = disks->totals();
        log = flash->totals();
        time = disks->sync();
        leg_time = flash->sync();
        turns = 0;
    };
    auto poll = [&]()
    {
        stamp += 50'000;
        if (fs.needs_service())
        {
            fs.background_step(lock, fs.background_budget());
            ++turns;
        }
    };
    constexpr unsigned count = 128;
    std::vector<std::uint64_t> dirs;
    std::vector<std::uint64_t> files;
    for (const bool tree : {false, true})
    {
        dirs.clear();
        files.clear();
        for (unsigned i = 0; i < count; ++i)
        {
            auto dir = fs.mkdir("dir-" + std::to_string(i)).ino;
            dirs.push_back(dir);
            for (unsigned j = 0; j < 8; ++j)
            {
                auto ino = fs.create("file-" + std::to_string(j), dir).ino;
                files.push_back(ino);
                fs.write(ino, 0, page);
                fs.sync();
            }
        }
        fs.drain();
        report("setup");
        if (!tree)
        {
            for (auto d : dirs)
            {
                fs.open_directory(d, 1);
                std::vector<shora_fs::directory_entry> out;
                fs.read_directory(d, 1, 0, out);
                check(out.size() == 10, "short listing");
                for (const auto& item : out)
                {
                    check(fs.stat(item.ino).has_value(), "missing child");
                }
                fs.read_directory(d, 1, 10, out);
                check(out.empty(), "missing EOF in first reply");
                fs.read_directory(d, 1, 10, out);
                check(out.empty(), "missing EOF on next request");
                fs.close_directory(d, 1);
            }
            report("list");
            for (auto f : files)
            {
                check(fs.read(f, 0, 4096) == page, "bad data");
            }
            report("prime");
            for (auto f : files)
            {
                check(fs.read(f, 0, 4096) == page, "bad data");
            }
            report("read");
        }
        for (unsigned i = 0; i < count; ++i)
        {
            for (unsigned j = 0; j < 8; ++j)
            {
                fs.unlink("file-" + std::to_string(j), dirs[i], true);
                poll();
                // Force the last FORGET to arrive just after fsyncdir.
                if (j == 7 && tree)
                {
                    fs.sync();
                }
                fs.reclaim(files[i * 8 + j]);
                poll();
            }
            if (tree)
            {
                fs.rmdir("dir-" + std::to_string(i));
            }
            fs.sync();
        }
        report(tree ? "delete-late-forget" : "unlink");
        if (!tree)
        {
            for (unsigned i = 0; i < count; ++i)
            {
                fs.rmdir("dir-" + std::to_string(i));
            }
        }
        fs.drain();
    }
    report("drain");
    for (unsigned i = 0; i < count; ++i)
    {
        auto f = fs.create("tmp").ino;
        fs.write(f, 0, page);
        fs.write(f, 0, byte_buffer{1});
        fs.rename("tmp", "final");
        check(fs.read(f, 0, 1) == byte_buffer{1}, "wrong change");
        fs.unlink("final", 1, true);
        fs.reclaim(f);
        if (i % 8 == 7)
        {
            fs.sync();
        }
        poll();
    }
    report("mixed-small");
    fs.drain();
    auto side = fs.create("side").ino;
    auto large = fs.create("large").ino;
    byte_buffer block(1_MiB);
    fs.write(side, 0, block, true);
    fs.sync();
    report("side");
    for (unsigned i = 0; i < count; ++i)
    {
        fs.write(large, i * 1_MiB, block, true);
        fs.write(side, (i * 137 % 256) * 4_KiB, page, true);
        if (i % 8 == 7)
        {
            fs.sync();
        }
        poll();
    }
    fs.sync();
    report("mixed-write");
}
} // namespace

int main()
{
    model();
}
