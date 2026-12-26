// File-backed, metadata-only v9 checksum arena. A fresh child performs
// each phase so the cold-open RSS cannot include the builder's high water.
#include "../tests/support/dense_index.hpp"

#include <charconv>
#include <chrono>
#include <iostream>

#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace tau::shora;
using namespace tau::shora::test;
namespace dense = test::dense_index;

namespace
{
using timer = std::chrono::steady_clock;

double seconds(timer::time_point begin)
{
    return std::chrono::duration<double>(timer::now() - begin).count();
}

long peak_kib()
{
    rusage usage{};
    require(getrusage(RUSAGE_SELF, &usage) == 0, errc::io, "getrusage failed");
    return usage.ru_maxrss;
}

struct scratch
{
    std::string path;

    explicit scratch(const std::string& parent)
        : path(parent + "/shora-dense-XXXXXX")
    {
        require(mkdtemp(path.data()), errc::io, "cannot create scratch directory");
    }

    scratch(const scratch&) = delete;
    scratch& operator=(const scratch&) = delete;
    scratch(scratch&&) = delete;
    scratch& operator=(scratch&&) = delete;

    std::string member(unsigned i) const
    {
        return path + "/" + std::to_string(i);
    }

    ~scratch()
    {
        for (unsigned i = 0; i < dense::layout.members; ++i)
        {
            unlink(member(i).c_str());
        }
        rmdir(path.c_str());
    }
};

template <typename Work>
void phase(Work run)
{
    const auto pid = fork();
    require(pid >= 0, errc::io, "fork failed");
    if (!pid)
    {
        try
        {
            run();
            std::_Exit(0);
        }
        catch (const std::exception& e)
        {
            std::cerr << e.what() << '\n' << std::flush;
            std::_Exit(1);
        }
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0)
    {
        require(errno == EINTR, errc::io, "waitpid failed");
    }
    require(WIFEXITED(status) && WEXITSTATUS(status) == 0, errc::io, "benchmark phase failed");
}

void fill(const scratch& files, std::uint32_t zones)
{
    const auto g = dense::calibrate(zones);
    const auto capacity = g.bytes() * dense::layout.members;
    std::cout << "zones=" << zones << " keys=" << g.keys << " pages_per_member=" << g.pages
              << " used_when_full=" << dense::dense_pages(g.keys) << " dirty_limit=" << g.dirty
              << " cache_pages=" << g.cache << " file_bytes=" << capacity << '\n'
              << std::flush;
    require(std::filesystem::space(files.path).available > capacity + 64_MiB, errc::no_space, "scratch space");
    std::vector<std::shared_ptr<storage_device>> members;
    members.reserve(dense::layout.members);
    const auto start = timer::now();
    for (unsigned i = 0; i < dense::layout.members; ++i)
    {
        members.push_back(file_device::create(files.member(i), g.bytes()));
    }
    auto store = checkpoint_store::create(members, dense::layout, "native-v9-checksum-benchmark");
    auto report = dense::populate(
        store,
        g,
        [&](const dense::progress& p)
        {
            if (p.checkpoints == 1 || !(p.checkpoints % 16))
            {
                std::cout << "checkpoint=" << p.checkpoints << " entries=" << p.entries << " seconds=" << seconds(start)
                          << " peak_kib=" << peak_kib() << '\n'
                          << std::flush;
            }
        }
    );
    std::cout << "fill_s=" << seconds(start) << " checkpoints=" << report.checkpoints
              << " peak_dirty=" << report.peak_dirty
              << " page_bytes_written=" << report.pages_written * paged_index::page_size * members.size()
              << " peak_kib=" << peak_kib() << '\n'
              << std::flush;
}

void recover(const scratch& files, std::uint32_t zones, bool all)
{
    const auto initial = peak_kib();
    std::vector<std::shared_ptr<storage_device>> members;
    members.reserve(dense::layout.members);
    for (unsigned i = 0; i < dense::layout.members; ++i)
    {
        auto file = file_device::open(files.member(i));
        require(
            posix_fadvise(file->descriptor(), 0, 0, POSIX_FADV_DONTNEED) == 0,
            errc::io,
            "could not request file-cache eviction"
        );
        members.push_back(std::move(file));
    }
    const auto start = timer::now();
    auto store = checkpoint_store::assemble(members, false);
    const auto walk = timer::now();
    paged_index tree(store, 0, store.payload(), [](const byte_buffer&) {}, array_options{}.index_cache_pages);
    const auto elapsed = seconds(start);
    const auto stats = tree.stats();
    std::cout << "recover_s=" << elapsed << " radix_s=" << seconds(walk) << " initial_peak_kib=" << initial
              << " peak_kib=" << peak_kib() << " entries=" << stats.entries << " used=" << stats.used_pages
              << " bitmap_bytes=" << stats.allocator_bytes << " cached=" << stats.cached_pages
              << " read_pages=" << stats.reads << " height=" << static_cast<unsigned>(stats.height) << '\n'
              << std::flush;
    const auto verify = timer::now();
    const auto keys = std::uint64_t{zones} * dense::stripes;
    dense::verify(tree, keys, all);
    std::cout << "verified_keys=" << (all ? keys : 268) << " verify_s=" << seconds(verify) << '\n' << std::flush;
}
} // namespace

int main(int argc, char** argv)
try
{
    if (argc != 3 && (argc != 4 || std::string_view(argv[3]) != "--all"))
    {
        std::cerr << "usage: shora_native_v9_checksums SCRATCH_DIRECTORY LOGICAL_ZONES(1..51628) [--all]\n";
        return 2;
    }
    const std::string_view arg = argv[2];
    std::uint32_t zones = 0;
    const auto parsed = std::from_chars(arg.begin(), arg.end(), zones);
    require(
        parsed.ec == std::errc{} && parsed.ptr == arg.end() && zones && zones <= hc620_logical,
        errc::invalid,
        "invalid logical zone count"
    );
    scratch files(argv[1]);
    phase([&] { fill(files, zones); });
    phase([&] { recover(files, zones, zones <= 64 || argc == 4); });
}
catch (const std::exception& e)
{
    std::cerr << e.what() << '\n';
    return 1;
}
