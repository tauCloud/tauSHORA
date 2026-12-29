// Linux/glibc. Measure writable startup separately from native recovery.
// One process per fixture. Sample glibc heap only during the filesystem open.
#include <tau/shora/fs/shora_fs.hpp>
#include <tau/shora/io/engine.hpp>
#include "../tests/support/v9.hpp"

#include <chrono>
#include <cstdlib>
#include <ctime>
#include <random>
#include <thread>

#include <malloc.h>

namespace
{
using namespace tau::shora;
using namespace tau::shora::test;
using timer = std::chrono::steady_clock;
constexpr unsigned probes = 16384, edits = 1024;

std::int64_t heap()
{
    const auto info = mallinfo2();
    return static_cast<std::int64_t>(info.uordblks + info.hblkhd);
}

std::int64_t cpu_ns()
{
    timespec ts{};
    check(clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0, "missing thread clock");
    return ts.tv_sec * 1000000000 + ts.tv_nsec;
}

std::uint64_t reads(const v9_rig& rig)
{
    std::uint64_t bytes = 0;
    for (std::size_t i = 0; i < rig.media.size(); ++i)
    {
        bytes += rig.metadata.simulated[i]->read_bytes + rig.simulated[i]->data.read_bytes;
    }
    return bytes;
}

std::int64_t elapsed(timer::time_point start)
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(timer::now() - start).count();
}

struct layout
{
    unsigned format, count, group, length, points, pages;

    unsigned dirs() const
    {
        return group ? count / group : 0;
    }

    unsigned parent(unsigned i) const
    {
        return group ? 2 + i / group : shora_fs::root;
    }

    std::string name(unsigned i, char prefix = 'f') const
    {
        return std::string(length - 8, prefix) + std::to_string(10000000 + i);
    }

    void build(v9_rig& rig) const
    {
        auto array = rig.create(8);
        array->create_volume("bench", 8);
        const auto slots = (count + 4 * edits) * (length == 255 ? 7 : 2) + 2 * dirs();
        shora_fs fs(*array, "bench", shora_fs::mode::format, 1024 + slots / 24, format);
        for (unsigned i = 0; i < dirs(); ++i)
        {
            check(fs.mkdir(name(i, 'd').substr(length - 9)).ino == i + 2, "directory ID");
        }
        for (unsigned i = 0; i < count; ++i)
        {
            check(fs.create(name(i), parent(i)).ino == dirs() + 2 + i, "file ID");
        }
        if (points)
        {
            fs.sample(1);
        }
        fs.sync();
        array->checkpoint();
    }

    void enumerate(shora_fs& fs) const
    {
        std::vector<shora_fs::directory_entry> page;
        for (unsigned dir = 1; dir <= dirs() + 1; ++dir)
        {
            fs.open_directory(dir, 1);
            const bool root_dirs = dir == 1 && group;
            const auto children = root_dirs ? dirs() : (group ? group : count);
            const auto first = root_dirs ? 2 : dirs() + 2 + (group ? (dir - 2) * group : 0);
            unsigned offset = 0;
            for (;;)
            {
                fs.read_directory(dir, 1, offset, page);
                if (page.empty())
                {
                    break;
                }
                for (const auto& f : page)
                {
                    if (offset >= 2)
                    {
                        check(f.ino == first + offset - 2 && f.directory == root_dirs, "readdir order");
                    }
                    ++offset;
                }
            }
            check(offset == children + 2, "readdir count");
            fs.close_directory(dir, 1);
        }
    }

    void measure(v9_rig& rig, stripe_array& array, std::int64_t assembly) const
    {
        const auto media = reads(rig);
        std::int64_t high = 0;
        // Walking free lists can stall allocation on fragmented heaps.
        // Use a separate run for sampled peaks.
        std::jthread monitor;
        if (std::getenv("SHORA_SAMPLE_HEAP"))
        {
            monitor = std::jthread(
                [&](std::stop_token stop)
                {
                    while (!stop.stop_requested())
                    {
                        high = std::max(high, heap());
                        std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    }
                }
            );
        }
        const auto before = heap();
        const auto cpu = cpu_ns();
        auto start = timer::now();
        shora_fs fs(array, "bench", shora_fs::mode::mount);
        const auto mount = elapsed(start);
        const auto used = cpu_ns() - cpu;
        const auto retained = heap() - before;
        std::int64_t peak = 0;
        if (monitor.joinable())
        {
            monitor.request_stop();
            monitor.join();
            peak = std::max(retained, high - before);
        }
        const auto bytes = reads(rig) - media;
        check(fs.entry_count() == count + dirs() && fs.format_version() == format, "mount");
        check(array.index_stats("fs/bench").cached_pages <= pages, "index cache over budget");
        check(rig.metadata.scheduler->trace.empty(), "unexpected mount writes");

        std::mt19937 rng(41); // NOLINT(bugprone-random-generator-seed) Replayable probes.
        std::vector<unsigned> ids;
        std::vector<std::string> names;
        for (unsigned i = 0; i < probes; ++i)
        {
            ids.push_back(rng() % count);
            names.push_back(name(ids.back()));
        }
        start = timer::now();
        for (unsigned i = 0; i < probes; ++i)
        {
            const auto f = fs.lookup(names[i], parent(ids[i]));
            check(f && f->ino == dirs() + 2 + ids[i] && !f->directory && !f->size, "lookup");
        }
        const auto lookup = elapsed(start);
        start = timer::now();
        for (unsigned i = 0; i < probes; ++i)
        {
            const auto f = fs.stat(dirs() + 2 + ids[i]);
            check(f && f->name == names[i] && f->parent == parent(ids[i]), "stat");
        }
        const auto stat = elapsed(start);
        start = timer::now();
        enumerate(fs);
        const auto scan = elapsed(start);

        std::vector<std::string> from;
        std::vector<std::string> to;
        for (unsigned i = 0; i < edits; ++i)
        {
            from.push_back(name(i, 'g'));
            to.push_back(name(i, 'h'));
        }
        start = timer::now();
        for (unsigned i = 0; i < edits; ++i)
        {
            check(fs.create(from[i], parent(ids[i])).ino == count + dirs() + 2 + i, "create");
        }
        const auto create = elapsed(start);
        start = timer::now();
        for (unsigned i = 0; i < edits; ++i)
        {
            fs.rename(from[i], to[i], parent(ids[i]), parent(ids[i + 1]));
        }
        const auto rename = elapsed(start);
        for (unsigned i = 0; i < edits; ++i)
        {
            const auto f = fs.lookup(to[i], parent(ids[i + 1]));
            check(f && f->ino == count + dirs() + 2 + i && !fs.lookup(from[i], parent(ids[i])), "rename");
        }
        start = timer::now();
        for (unsigned i = 0; i < edits; ++i)
        {
            fs.unlink(to[i], parent(ids[i + 1]));
        }
        const auto unlink = elapsed(start);
        fs.sync();
        check(fs.entry_count() == count + dirs(), "unlink");
        std::cout << format << ',' << count << ',' << dirs() << ',' << length << ',' << points << ',' << pages << ','
                  << assembly / 1000 << ',' << media << ',' << mount / 1000 << ',' << used / 1000 << ',' << bytes << ','
                  << retained << ',' << peak << ',' << lookup / probes << ',' << stat / probes << ',' << scan / 1000
                  << ',' << create / edits << ',' << rename / edits << ',' << unlink / edits << '\n'
                  << std::flush;
    }

    void run() const
    {
        check(
            (format == 3 || format == 4) && count && count <= 10000000 && (!group || count % group == 0)
                && (length == 9 || length == 255) && points <= (format == 4),
            "invalid fixture"
        );
        v9_rig rig({raid_layout::mirror, 2}, 12, 16_GiB, {4096, 512, 512, 0, 0});
        build(rig);
        rig.restart();
        array_options options;
        options.io = std::make_shared<io::engine>(io::backend::inline_only);
        options.stripe_cache_bytes = 0;
        options.index_cache_id = "fs/bench";
        options.index_cache_pages = pages;
        const auto start = timer::now();
        auto array = rig.open(true, options);
        const auto assembly = elapsed(start);
        rig.metadata.scheduler->trace.clear();
        measure(rig, *array, assembly);
    }
};
} // namespace

int main(int argc, char** argv)
try
{
    if (argc == 1)
    {
        std::cout << "format,files,dirs,name_bytes,points,index_pages,assembly_us,assembly_read_bytes,"
                     "mount_us,mount_cpu_us,mount_read_bytes,"
                     "mount_heap_bytes,sampled_heap_bytes,lookup_ns,stat_ns,readdir_us,create_ns,rename_ns,unlink_ns\n";
        return 0;
    }
    check(argc == 6 || argc == 7, "usage: shora_fs_scale FORMAT FILES FILES_PER_DIR NAME_BYTES POINTS [INDEX_PAGES]");
    const auto number = [&](unsigned i) { return static_cast<unsigned>(std::stoul(argv[i])); };
    layout{number(1), number(2), number(3), number(4), number(5), argc == 7 ? number(6) : 64}.run();
}
catch (const std::exception& e)
{
    std::cerr << e.what() << '\n';
    return 1;
}
