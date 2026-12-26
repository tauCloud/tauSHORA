// Replay the original FUSE snapshot and the paged cursor on identical
// simulated RAID10 images. Handles overlap, requests remain serialized.
#include "../tests/support/fs_namespace.hpp"
#include "../tests/support/v9.hpp"

#include <chrono>
#include <iostream>

#include <malloc.h>

namespace
{
using namespace tau::shora;
using namespace tau::shora::test;
using timer = std::chrono::steady_clock;
using listing = std::vector<shora_fs::file>;
constexpr auto root = shora_fs::root;
constexpr unsigned handles = 16;

std::int64_t allocated()
{
    const auto info = mallinfo2();
    return static_cast<std::int64_t>(info.uordblks + info.hblkhd);
}

listing eager(const shora_fs& fs)
{
    auto files = fs.list(root);
    files.insert(files.begin(), {{root, 0, ".", root, true}, {root, 0, "..", root, true}});
    return files;
}

void sample(const v9_rig& source, const char* kind, unsigned count, bool cursor)
{
    v9_rig rig(source);
    auto array = rig.open();
    shora_fs fs(*array, "bench", shora_fs::mode::mount);
    const auto expected = eager(fs);
    check(expected.size() == count + 3, "directory fixture size");
    std::map<std::uint64_t, listing> snapshots;
    const auto baseline = allocated();
    const auto report = [&](const char* label, unsigned open, timer::duration elapsed)
    {
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count();
        const auto delta = allocated() - baseline;
        std::cout << kind << ',' << count << ',' << (cursor ? "cursor" : "eager") << ',' << label << ',' << open << ','
                  << baseline << ',' << delta << ',' << us << '\n';
    };
    timer::duration open_time{};
    for (unsigned i = 1; i <= handles; ++i)
    {
        const auto begin = timer::now();
        if (cursor)
        {
            fs.open_directory(root, i);
        }
        else
        {
            snapshots.emplace(i, eager(fs));
        }
        open_time += timer::now() - begin;
        if (i == 1 || i == 8 || i == handles)
        {
            report("open", i, open_time);
        }
    }
    auto verify = [&]
    {
        for (unsigned i = 1; i <= handles; ++i)
        {
            std::size_t off = 0;
            const auto consume = [&](const auto& page)
            {
                for (const auto& actual : page)
                {
                    const auto& want = expected.at(off++);
                    check(
                        actual.name == want.name && actual.ino == want.ino && actual.directory == want.directory,
                        "old handle changed"
                    );
                }
            };
            if (cursor)
            {
                std::vector<shora_fs::directory_entry> page;
                for (;;)
                {
                    fs.read_directory(root, i, off, page);
                    if (page.empty())
                    {
                        break;
                    }
                    consume(page);
                }
            }
            else
            {
                consume(snapshots.at(i));
            }
            check(off == expected.size(), "cursor ended early");
        }
    };
    auto start = timer::now();
    verify();
    report("scan", handles, timer::now() - start);

    // Keep names and counts identical, but replace one inode at each
    // of 64 different ordinals. The original handles retain all old IDs.
    start = timer::now();
    for (unsigned i = 0; i < 64; ++i)
    {
        const auto& old = expected.at(2 + i * (count / 64));
        fs.unlink(old.name);
        check(fs.create(old.name).ino != old.ino, "reused inode");
    }
    fs.sync();
    report("replace", handles, timer::now() - start);
    start = timer::now();
    verify();
    report("rescan", handles, timer::now() - start);
    start = timer::now();
    if (cursor)
    {
        for (unsigned i = 1; i <= handles; ++i)
        {
            fs.close_directory(root, i);
        }
    }
    else
    {
        snapshots.clear();
    }
    report("close", 0, timer::now() - start);
}

void run(unsigned count, bool long_name)
{
    v9_rig rig({raid_layout::raid10, 4}, 12, 256_MiB, {4096, 512, 512, 0, 0});
    {
        auto array = rig.create(8);
        array->create_volume("bench", 8);
        shora_fs fs(*array, "bench", shora_fs::mode::format, 24576, 3);
        using shape = namespace_image::shape;
        const namespace_image image(fs, long_name ? shape::long_names : shape::empty, count);
        array->checkpoint();
    }
    rig.restart();
    for (bool cursor : {false, true})
    {
        sample(rig, long_name ? "long" : "short", count, cursor);
    }
}
} // namespace

int main()
{
    try
    {
        std::cout << "layout,empty_files,policy,phase,open_handles,baseline_heap_bytes,heap_delta_bytes,elapsed_us\n";
        for (auto n : {1024U, 8192U, 65536U})
        {
            run(n, false);
            run(n, true);
        }
    }
    catch (const std::exception& e)
    {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
