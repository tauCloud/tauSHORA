// Linux/glibc. Use separate process high-water marks for array assembly
// and filesystem mount. The simulated devices use only synchronous I/O.
#include "../tests/support/fs_namespace.hpp"
#include "../tests/support/v9.hpp"

#include <chrono>

#include <sys/wait.h>
#include <unistd.h>

#include <malloc.h>

namespace
{
using namespace tau::shora;
using namespace tau::shora::test;
using timer = std::chrono::steady_clock;
using shape = namespace_image::shape;
constexpr auto index = "fs/bench";

std::int64_t heap()
{
    const auto info = mallinfo2();
    return static_cast<std::int64_t>(info.uordblks + info.hblkhd);
}

struct memory
{
    std::int64_t bytes = heap(), rss_kib = 0, peak_kib = 0;

    memory()
    {
        std::ifstream input("/proc/self/status");
        std::string key;
        while (input >> key)
        {
            if (key == "VmRSS:")
            {
                input >> rss_kib;
            }
            if (key == "VmHWM:")
            {
                input >> peak_kib;
            }
            std::getline(input, key);
        }
        check(rss_kib > 0 && peak_kib >= rss_kib, "cannot read process RSS");
    }
};

std::ostream& operator<<(std::ostream& out, const memory& m)
{
    return out << m.bytes << ',' << m.rss_kib << ',' << m.peak_kib;
}

// A simulated member logs a string per event. Release the trace at each
// measurement boundary so it cannot inflate the retained heap estimate.
std::size_t release_trace(v9_rig& rig)
{
    const std::scoped_lock lock(rig.metadata.scheduler->mutex);
    std::vector<std::string> events;
    events.swap(rig.metadata.scheduler->trace);
    return events.size();
}

void isolated(const std::function<void()>& work)
{
    std::cout.flush();
    const auto pid = fork();
    check(pid >= 0, "fork failed");
    if (!pid)
    {
        try
        {
            work();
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
        check(errno == EINTR, "waitpid failed");
    }
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "namespace verification failed");
}

void sample(v9_rig& rig, const namespace_image& image, const char* label, unsigned count, bool writable)
{
    const memory media;
    array_options options;
    options.io = std::make_shared<io::engine>(io::backend::inline_only);
    options.stripe_cache_bytes = 0;
    auto array = rig.open(writable, options);
    const auto initial = array->index_stats(index);
    release_trace(rig);
    malloc_trim(0);
    const memory assembled;
    isolated(
        [&]
        {
            const memory before;
            const auto start = timer::now();
            shora_fs fs(*array, "bench", writable ? shora_fs::mode::mount : shora_fs::mode::check);
            const auto duration = timer::now() - start;
            const auto with_trace = heap();
            const auto events = release_trace(rig);
            const memory mounted;
            const auto pages = array->index_stats(index);
            const auto tree = fs.tree_stats();
            const auto entries = fs.entry_count();
            check(fs.writable() == writable, "bad access mode");
            image.verify(fs);
            release_trace(rig);
            const memory verified;
            std::cout << label << ',' << count << ',' << (writable ? "rw" : "ro") << ',' << entries << ','
                      << image.directories << ',' << image.name_bytes << ',' << pages.entries / 2 << ','
                      << pages.used_pages << ',' << initial.cached_pages << ',' << pages.cached_pages << ','
                      << tree.overlap_bitmap_bytes << ',' << tree.payload_read << ',' << media << ',' << assembled
                      << ',' << before << ',' << mounted << ',' << verified << ',' << events << ',' << with_trace << ','
                      << mounted.bytes - before.bytes << ','
                      << std::chrono::duration_cast<std::chrono::microseconds>(duration).count() << '\n'
                      << std::flush;
        }
    );
}

void run(shape kind, const char* label, unsigned count)
{
    v9_rig rig({raid_layout::raid10, 4}, 12, 256_MiB, {4096, 512, 512, 0, 0});
    const auto image = [&]
    {
        auto array = rig.create(8);
        array->create_volume("bench", 8);
        shora_fs fs(*array, "bench", shora_fs::mode::format, 24576, 3);
        namespace_image expected(fs, kind, count);
        array->checkpoint();
        return expected;
    }();
    rig.restart();
    malloc_trim(0);
    for (bool writable : {false, true})
    {
        isolated([&] { sample(rig, image, label, count, writable); });
    }
}
} // namespace

int main()
{
    try
    {
        std::cout << "shape,empty_files,access,nonroot_inodes,nonroot_dirs,name_bytes,slots,used_pages,cached_before,"
                     "cached_after,overlap_bytes,payload_verified_bytes,media_heap,media_rss_kib,media_peak_kib,"
                     "assembled_heap,assembled_rss_kib,assembled_peak_kib,before_heap,before_rss_kib,before_peak_kib,"
                     "mounted_heap,mounted_rss_kib,mounted_peak_kib,"
                     "verified_heap,verified_rss_kib,verified_peak_kib,mount_events,mounted_heap_with_trace,"
                     "mount_heap_delta_bytes,mount_us\n";
        run(shape::empty, "baseline", 0);
        for (const auto count : {1024U, 8192U, 32768U, 65536U})
        {
            run(shape::empty, "short", count);
            run(shape::long_names, "long", count);
            run(shape::nested, "nested", count);
        }
    }
    catch (const std::exception& e)
    {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
