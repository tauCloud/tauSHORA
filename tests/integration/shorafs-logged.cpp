// Test helper for shorafs-logged.py. Run only inside the disposable fixture.
#include <tau/shora/fs/logged_session.hpp>
#include "../support/harness.hpp"

#include <algorithm>
#include <chrono>
#include <iostream>
#include <map>
#include <random>

namespace
{
using namespace tau::shora;

void restart(const std::vector<std::string>& paths, std::string_view phase)
{
    using clock = std::chrono::steady_clock;
    const auto start = clock::now();
    const auto members = open_zoned_files(paths, true, true);
    const write_log::devices logs{file_device::open("write-log-0", true)};
    logged_session fs(members, "files", logs, logged_session::mode::writable);
    const auto elapsed = std::chrono::duration<double>(clock::now() - start).count();
    constexpr auto size = 32_GiB;
    if (phase == "dense" || phase == "sparse")
    {
        const auto ino = fs.create("file").ino;
        if (phase == "dense")
        {
            const byte_buffer data(1_MiB, 17);
            for (std::size_t i = 0; i < size / data.size(); ++i)
            {
                fs.append(ino, data);
                if ((i + 1) % 512 == 0)
                {
                    fs.drain();
                    std::cout << i + 1 << " MiB\n" << std::flush;
                }
            }
        }
        else
        {
            fs.truncate(ino, size);
            fs.drain();
        }
        fs.close();
        return;
    }
    if (phase == "fill")
    {
        const auto ino = fs.lookup("file").value().ino;
        std::mt19937 rng(4701); // NOLINT(bugprone-random-generator-seed): repeat the same trace
        byte_buffer data(4_KiB);
        const auto count = fs.stats().free_frames;
        std::map<std::uint64_t, unsigned> samples;
        for (std::size_t i = 0; i < count; ++i)
        {
            const auto offset = rng() % (size / data.size()) * data.size();
            std::ranges::fill(data, static_cast<std::uint8_t>(1 + i % 251));
            fs.write(ino, offset, data);
            if (i % 65536 == 0 || i + 1 == count || samples.contains(offset))
            {
                samples[offset] = data.front();
            }
        }
        fs.sync();
        test::check(!fs.stats().free_frames && fs.stats().dirty_bytes > 3_GiB, "short write log");
        for (const auto& [at, byte] : samples)
        {
            std::cout << "sample " << at << ' ' << byte << '\n';
        }
    }
    const auto stats = fs.stats();
    std::cout << "open " << elapsed << " frames " << stats.visible - stats.applied << " dirty " << stats.dirty_bytes
              << " occupied " << stats.occupied_bytes << '\n';
}
} // namespace

int main(int argc, char** argv)
{
    using namespace tau::shora;
    using test::check;
    try
    {
        check(argc == 2, "expected fixture phase");
        const std::string_view phase(argv[1]);
        const std::vector<std::string> paths{"a", "b", "c", "d"};
        using mode = logged_session::mode;
        if (phase == "dense" || phase == "sparse" || phase == "fill" || phase == "open")
        {
            restart(paths, phase);
            return 0;
        }
        if (phase == "dirty")
        {
            const auto members = open_zoned_files(paths, true);
            const write_log::devices logs{file_device::open("write-log-0", true)};
            logged_session fs(members, "files", logs, mode::writable);
            const auto ino = fs.create("backlog").ino;
            // No mounted worker during seeding. Interleave distant pages
            // so every install edits scattered parts of the same file.
            constexpr auto pages = 1331_MiB / 4_KiB;
            byte_buffer block(4_KiB);
            for (std::size_t i = 0; i < pages; ++i)
            {
                const auto pos = i * 7919 % pages;
                std::ranges::fill(block, static_cast<std::uint8_t>(1 + pos % 251));
                fs.write(ino, pos * block.size(), block);
            }
            fs.close();
            check(fs.stats().dirty_bytes == 1331_MiB, "short dirty log");
            return 0;
        }
        if (phase == "backlog")
        {
            const auto members = open_zoned_files(paths, true);
            const write_log::devices logs{file_device::open("write-log-0", true)};
            logged_session fs(members, "files", logs, mode::writable);
            const auto ino = fs.create("file").ino;
            for (unsigned i = 0; i < 16; ++i)
            {
                fs.append(ino, byte_buffer(1_MiB, 61));
            }
            fs.drain();
            for (unsigned i = 0; i < 256; ++i)
            {
                fs.write(ino, i * 64_KiB, byte_buffer(4_KiB, 62));
            }
            fs.close();
            return 0;
        }
        if (phase == "batch" || phase == "finish")
        {
            const auto members = open_zoned_files(paths, true);
            const write_log::devices logs{file_device::open("left", true), file_device::open("right", true)};
            logged_session fs(members, "files", logs, mode::writable, {}, [] { return 1000; });
            if (phase == "batch")
            {
                // Two 64 KiB data units per stripe. Earlier wraps may
                // have left a partial tail on the destination.
                const auto tail = (32 - fs.stats().free_pages % 32) % 32;
                const auto ino = fs.create("scatter").ino;
                fs.write(ino, 0, byte_buffer(1, 3));
                fs.write(ino, 0, byte_buffer(1, 4));
                for (unsigned i = 1; i <= 64; ++i)
                {
                    fs.write(ino, i * 8_KiB, byte_buffer(4096, static_cast<std::uint8_t>(i)));
                    if (i == 63)
                    {
                        check(!fs.drain_step().edits, "early scatter drain");
                    }
                }
                const auto step = fs.drain_step();
                check(step.pages == 64 - tail && step.carried == 1, "wrong scatter batch");
            }
            else
            {
                const auto ino = fs.lookup("scatter").value().ino;
                check(fs.read(ino, 0, 1) == byte_buffer(1, 4), "lost hot page after restart");
                const auto left = fs.stats().reserved_pages;
                check(left && left <= 32 && fs.drain().pages == left, "wrong final scatter placement");
                fs.audit();
            }
            return 0;
        }
        const bool publish = phase == "publish" || phase == "seed";
        const bool drain = phase == "drain";
        const bool step = phase == "step";
        const bool wrap = phase == "wrap";
        check(publish || drain || step || wrap || phase == "verify" || phase == "reused", "unknown fixture phase");
        const bool writable = publish || drain || step || wrap;
        const auto members = open_zoned_files(paths, writable);
        const write_log::devices logs{file_device::open("first", writable), file_device::open("second", writable)};
        logged_session fs(members, "files", logs, writable ? mode::writable : mode::read_only);
        if (step)
        {
            const auto result = fs.drain_step(1, true);
            check(result.edits == 1 && result.pages == 1 && result.carried == 1, "expected a partial placement");
            check(fs.stats().committed > fs.stats().applied, "released the carried page");
        }
        if (drain)
        {
            const auto result = fs.drain();
            check(result.edits == 1 && result.appends == 1 && result.pages == 1, "wrong drain batch");
        }
        auto f = fs.lookup("source");
        if (publish)
        {
            if (phase == "seed")
            {
                f = fs.create("source");
                fs.write(f->ino, 0, byte_buffer(8192, 19));
            }
            check(f && fs.read(f->ino, 0, 8192) == byte_buffer(8192, 19), "wrong initial file");
            fs.write(f->ino, 4095, byte_buffer(2, 71));
            fs.rename("source", "destination");
            logged_session::attribute_change change{};
            change.mode = 0640;
            change.mtime_ns = 1'700'000'000'123'456'789;
            fs.set_attributes(f->ino, change);
            fs.sync();
            fs.unlink("destination");
        }
        else
        {
            const auto dest = fs.lookup("destination");
            check(!f && dest && fs.list().size() == 1, "rename did not replay");
            check(dest->attrs.mode == 0640 && dest->attrs.mtime_ns == 1'700'000'000'123'456'789, "wrong attributes");
            byte_buffer expected(8192, 19);
            expected[4095] = expected[4096] = 71;
            if (phase == "reused")
            {
                expected[7001] = 193;
            }
            check(fs.read(dest->ino, 0, 8193) == expected, "wrong replayed contents");
            if (wrap)
            {
                for (unsigned i = 0; i < 24; ++i)
                {
                    expected[7001] = static_cast<std::uint8_t>(170 + i);
                    fs.write(dest->ino, 7001, byte_buffer(1, expected[7001]));
                    logged_session::attribute_change change{};
                    change.mtime_ns = dest->attrs.mtime_ns;
                    fs.set_attributes(dest->ino, change);
                    fs.sync();
                    check(fs.drain().pages == 1 && fs.stats().free_frames == 16384, "lost ring credit");
                    check(fs.read(dest->ino, 0, 8192) == expected, "lost wrapped write");
                }
                fs.audit();
            }
        }
    }
    catch (const std::exception& e)
    {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
