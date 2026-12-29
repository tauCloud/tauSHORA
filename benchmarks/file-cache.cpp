// Replay identical traces against a deterministic reader or a read-only
// direct-I/O snapshot. The scratch directory must be new.
#include <tau/shora/cache/file_cache.hpp>
#include "../apps/lab/direct_cache.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <random>
#include <utility>

using namespace tau::shora;
namespace fs = std::filesystem;
using timer = std::chrono::steady_clock;
constexpr auto page = file_cache::page_size;

int main(int argc, char** argv)
try
{
    require(argc == 2 || argc == 3, errc::invalid, "usage: shora_file_cache NEW_DIR [READ_ONLY_SNAPSHOT]");
    const bool direct = argc == 3;
    const int fd = direct ? ::open(argv[2], O_RDONLY | O_DIRECT | O_CLOEXEC) : -1;
    require(!direct || fd >= 0, errc::io, "snapshot open");
    const fs::path scratch(argv[1]);
    require(fs::create_directory(scratch), errc::invalid, "scratch directory exists");
    // A separate trusted manifest, taken outside the timed interval.
    constexpr unsigned pages = 512;
    std::size_t bytes = 0;
    alignas(page) std::array<std::uint8_t, page> buf{};
    auto reader = [&](std::uint64_t off, std::size_t n)
    {
        bytes += n;
        byte_buffer out(n);
        for (std::size_t i = 0; i < n; i += page)
        {
            if (direct)
            {
                const auto count = ::pread(fd, buf.data(), page, off + i);
                require(std::cmp_equal(count, page), errc::io, "short snapshot read");
                std::copy(buf.begin(), buf.end(), out.begin() + i);
            }
            else
            {
                std::fill_n(out.begin() + i, page, (off + i) / page % 251);
            }
        }
        return out;
    };
    std::vector<std::uint32_t> manifest;
    manifest.reserve(pages);
    for (unsigned i = 0; i < pages; ++i)
    {
        manifest.push_back(crc32c(reader(i * page, page)));
    }
    file_cache::file source{1, 1, page * pages, reader, [&](auto i) { return manifest.at(i); }};
    std::cout << "source,round,workload,mode,requests,ram_hits,tier_hits,tier_puts,backing_bytes,warm_bytes,evictions,"
                 "resident_bytes,pinned_bytes,p99_us,warm_us\n";
    const std::array<std::string, 4> modes{"off", "auto", "pin", "tier"};
    for (unsigned rep = 0; rep < 3; ++rep)
    {
        for (std::string work : {"scan", "hot", "selected", "mixed"})
        {
            for (unsigned m = 0; m < modes.size(); ++m)
            {
                const auto& mode = modes[(m + rep) % modes.size()];
                std::shared_ptr<record_cache> tier;
                const auto path = (scratch / "tier").string();
                if (mode == "tier")
                {
                    record_cache::create_empty(file_device::create(path, record_cache::media_size(2048)), 2048);
                    if (direct)
                    {
                        tier = record_cache::open(std::make_shared<lab::direct_cache_file>(path));
                    }
                    else
                    {
                        tier = record_cache::open(file_device::open(path, true));
                    }
                }
                file_cache cache(mode == "off" ? 0 : 64 * page, mode != "pin", tier);
                bytes = 0;
                const auto start = timer::now();
                if (mode == "pin" && work != "scan")
                {
                    cache.pin(source, 0, 32 * page);
                }
                const auto warm = std::chrono::duration<double, std::micro>(timer::now() - start).count();
                const auto warm_bytes = bytes;
                bytes = 0;
                std::mt19937 rng(47011 + rep);
                std::vector<double> lat;
                for (unsigned i = 0; i < (work == "scan" ? pages : 1024); ++i)
                {
                    const auto index = work == "scan"       ? i
                                       : work == "hot"      ? rng() % 96
                                       : work == "selected" ? rng() % 32
                                       : i % 4              ? rng() % 32
                                                            : 32 + rng() % (pages - 32);
                    const auto at = timer::now();
                    auto data = cache.read(source, page * index, page);
                    lat.push_back(std::chrono::duration<double, std::micro>(timer::now() - at).count());
                    require(crc32c(data) == manifest[index], errc::corrupt, "wrong file page");
                }
                std::sort(lat.begin(), lat.end());
                const auto s = cache.stats();
                const auto t = tier ? tier->stats() : record_cache::statistics{};
                require(
                    !t.errors && !t.corrupt && bytes / page + s.hits + t.hits == lat.size(),
                    errc::io,
                    "accounting"
                );
                std::cout << (direct ? "direct" : "synthetic") << ',' << rep + 1 << ',' << work << ',' << mode << ','
                          << lat.size() << ',' << s.hits << ',' << t.hits << ',' << t.writes << ',' << bytes << ','
                          << warm_bytes << ',' << s.evictions << ',' << s.resident_bytes << ',' << s.pinned_bytes << ','
                          << lat[(lat.size() * 99 - 1) / 100] << ',' << warm << '\n'
                          << std::flush;
                if (tier)
                {
                    fs::remove(path);
                }
            }
        }
    }
    fs::remove(scratch);
    if (direct)
    {
        ::close(fd);
    }
}
catch (const std::exception& e)
{
    std::cerr << e.what() << '\n';
    return 1;
}
