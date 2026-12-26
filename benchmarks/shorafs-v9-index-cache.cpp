#include <tau/shora/fs/shora_fs.hpp>
#include "../tests/support/v9.hpp"

#include <chrono>
#include <iomanip>
#include <iostream>
#include <random>

#include <malloc.h>

// Purely simulated devices. Every trial assembles a fresh durable image
// of the same native checkpoint, with no clean stripe cache.
namespace
{
using namespace tau::shora;
using namespace tau::shora::test;
using trace_clock = std::chrono::steady_clock;
constexpr std::uint64_t size = 32_GiB;
constexpr std::uint32_t arena_pages = 393216;
using stats = paged_index::statistics;

std::uint64_t allocated()
{
    const auto info = mallinfo2();
    return info.uordblks + info.hblkhd;
}

std::uint64_t offset(std::mt19937_64& rng)
{
    return (rng() % (size / 4_KiB)) * 4_KiB;
}

void trial(const v9_rig& source, std::uint64_t ino, unsigned count, unsigned pages, bool late)
{
    v9_rig rig(source);
    array_options options;
    options.stripe_cache_bytes = 0;
    if (!late)
    {
        options.index_cache_id = "fs/data";
        options.index_cache_pages = pages;
    }
    auto start = trace_clock::now();
    auto previous = allocated();
    auto a = rig.open(true, options);
    if (late)
    {
        a->set_index_cache_pages("fs/data", pages);
    }

    stats files;
    stats sums;
    const auto sample = [&](const char* phase)
    {
        const auto now = trace_clock::now();
        const auto bytes = allocated();
        const auto f = a->index_stats("fs/data");
        const auto c = a->checksum_stats().value();
        std::cout << count << ',' << (late ? "late" : "early") << ',' << pages << ',' << phase << ','
                  << std::chrono::duration<double>(now - start).count() << ','
                  << (static_cast<double>(bytes) - static_cast<double>(previous)) / 1_MiB << ',' << f.used_pages << ','
                  << f.cached_pages << ',' << f.reads - files.reads << ',' << c.used_pages << ',' << c.cached_pages
                  << ',' << c.reads - sums.reads << '\n';
        files = f;
        sums = c;
        previous = bytes;
        start = trace_clock::now();
    };
    sample("assembly");
    shora_fs fs(*a, "data", shora_fs::mode::mount);
    sample("mount");
    std::mt19937_64 rng(42); // NOLINT(bugprone-random-generator-seed) Reproducible trace.
    const byte_buffer zero(4_KiB, 0);
    for (unsigned i = 0; i < 1024; ++i)
    {
        require(fs.read(ino, offset(rng), zero.size()) == zero, errc::corrupt, "random read mismatch");
    }
    sample("read1024");
    const byte_buffer pattern(4_KiB, 0x42);
    std::uint64_t last{};
    for (unsigned i = 0; i < 1024; ++i)
    {
        last = offset(rng);
        fs.write(ino, last, pattern);
    }
    fs.sync();
    a->checkpoint();
    sample("overwrite1024");
    require(fs.read(ino, last, pattern.size()) == pattern, errc::corrupt, "overwrite mismatch");
    v9_rig copy(rig);
    auto check = copy.open(false);
    shora_fs recovered(*check, "data", shora_fs::mode::check);
    require(recovered.read(ino, last, pattern.size()) == pattern, errc::corrupt, "cold overwrite mismatch");
}

void run()
{
    v9_rig rig({raid_layout::raid10, 4});
    array_options options;
    options.index_cache_id = "fs/data";
    options.index_cache_pages = 16384;
    auto a = rig.create(130, 64_KiB, options);
    a->create_volume("data", 130);
    shora_fs fs(*a, "data", shora_fs::mode::format, arena_pages, 3);
    fs.enable_append_batching(true);
    const auto ino = fs.create("fio").ino;
    const byte_buffer append(8_MiB, 0);
    for (std::uint64_t pos = 0; pos < size; pos += append.size())
    {
        fs.write(ino, pos, append);
        if ((pos + append.size()) % (128_MiB) == 0)
        {
            fs.sync();
        }
    }
    fs.sync();
    a->checkpoint();
    std::mt19937_64 rng(2026); // NOLINT(bugprone-random-generator-seed) Reproducible trace.
    const byte_buffer zero(4_KiB, 0);
    for (unsigned n = 1; n <= 64000; ++n)
    {
        fs.write(ino, offset(rng), zero);
        if (n % 1024 == 0)
        {
            fs.sync();
        }
        if (n == 1000 || n == 10000 || n == 21000 || n == 64000)
        {
            fs.sync();
            a->checkpoint();
        }
        if (n == 21000 || n == 64000)
        {
            trial(rig, ino, n, 64, false);
            trial(rig, ino, n, 4096, true);
            for (const auto limit : {4096U, 8192U, 16384U, 65536U})
            {
                trial(rig, ino, n, limit, false);
            }
        }
    }
}
} // namespace

int main()
{
    std::cout << std::unitbuf << std::fixed << std::setprecision(3)
              << "overwrites,policy,pages,phase,seconds,heap_delta_MiB,fs_used,fs_cached,fs_reads,crc_used,crc_cached,"
                 "crc_reads\n";
    try
    {
        run();
    }
    catch (const std::exception& e)
    {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
