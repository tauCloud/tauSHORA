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

void sample(v9_rig& rig, const namespace_image& image, const char* label, unsigned count, bool bounded)
{
    const memory media;
    array_options options;
    options.io = std::make_shared<io::engine>(io::backend::inline_only);
    options.stripe_cache_bytes = 0;
    auto array = rig.open(false, options);
    const auto initial = array->index_stats(index);
    release_trace(rig);
    malloc_trim(0);
    const memory assembled;
    isolated(
        [&]
        {
            const memory before;
            const auto start = timer::now();
            std::unique_ptr<shora_fs::bounded_reader> reader;
            std::unique_ptr<shora_fs> resident;
            if (bounded)
            {
                reader = std::make_unique<shora_fs::bounded_reader>(*array, "bench");
            }
            else
            {
                resident = std::make_unique<shora_fs>(*array, "bench", shora_fs::mode::check);
            }
            const auto duration = timer::now() - start;
            const auto events = release_trace(rig);
            const memory mounted;
            const auto pages = array->index_stats(index);
            const auto entries = bounded ? reader->entry_count() : resident->entry_count();
            const auto missing = timer::now();
            check(!(bounded ? reader->lookup("missing") : resident->lookup("missing")), "found missing");
            const auto latency = timer::now() - missing;
            if (bounded)
            {
                image.verify(*reader);
            }
            else
            {
                image.verify(*resident);
            }
            release_trace(rig);
            const memory verified;
            std::cout << label << ',' << count << ',' << (bounded ? "bounded" : "check") << ',' << entries << ','
                      << image.directories << ',' << image.name_bytes << ',' << pages.entries / 2 << ','
                      << pages.used_pages << ',' << initial.cached_pages << ',' << pages.cached_pages << ',' << media
                      << ',' << assembled << ',' << before << ',' << mounted << ',' << verified << ',' << events << ','
                      << mounted.bytes - before.bytes << ','
                      << std::chrono::duration_cast<std::chrono::microseconds>(duration).count() << ','
                      << std::chrono::duration_cast<std::chrono::nanoseconds>(latency).count() << ','
                      << (bounded ? reader->anchors() : 0) << ',' << (bounded ? reader->stride() : 0) << ','
                      << (bounded ? reader->validation_passes() : 0) << '\n'
                      << std::flush;
        }
    );
}

void directories(v9_rig& rig, const namespace_image& image, unsigned handles, unsigned consume)
{
    constexpr auto root = shora_fs::root;
    array_options options;
    options.io = std::make_shared<io::engine>(io::backend::inline_only);
    options.stripe_cache_bytes = 0;
    auto array = rig.open(false, options);
    shora_fs fs(*array, "bench", shora_fs::mode::bounded_check);
    check(fs.entry_count() == image.records.size(), "unexpected entry count");
    check(!release_trace(rig), "mount wrote to media");
    malloc_trim(0);
    const auto baseline = heap();
    for (unsigned h = 0; h < handles; ++h)
    {
        fs.open_directory(root, h);
    }
    const auto positions = heap();
    {
        std::vector<shora_fs::directory_entry> page;
        for (unsigned h = 0; h < handles; ++h)
        {
            fs.read_directory(root, h, 0, page);
            check(page.size() == 66 && page[0].name == "." && page[1].name == "..", "bad root page");
        }
    }
    const auto primed = heap();
    // Keep the other handles open, without including their first replies
    // in the single-handle walk. A short caller resumes at its own cookie.
    const auto before = array->index_stats(index);
    std::size_t calls = 0;
    std::size_t offset = 0;
    const auto start = timer::now();
    {
        std::vector<shora_fs::directory_entry> page;
        for (;;)
        {
            ++calls;
            fs.read_directory(root, 0, offset, page);
            if (page.empty())
            {
                break;
            }
            const auto take = std::min<std::size_t>(page.size(), consume);
            for (std::size_t i = 0; i < take; ++i, ++offset)
            {
                if (offset < 2)
                {
                    continue;
                }
                const auto& expected = image.records.at(image.records.size() + 1 - offset);
                const auto& got = page[i];
                check(
                    expected.ino == got.ino && expected.name == got.name && expected.directory == got.directory,
                    "partial directory reply"
                );
            }
        }
    }
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(timer::now() - start).count();
    const auto after = array->index_stats(index);
    check(offset == image.records.size() + 2, "short directory scan");
    for (unsigned h = 0; h < handles; ++h)
    {
        fs.close_directory(root, h);
    }
    const auto closed = heap();
    check(!rig.metadata.scheduler->events, "read-only write");
    std::cout << handles << ',' << consume << ',' << fs.entry_count() << ',' << positions - baseline << ','
              << primed - baseline << ',' << closed - baseline << ',' << offset << ',' << calls << ','
              << after.reads - before.reads << ',' << after.hits - before.hits << ',' << elapsed << '\n'
              << std::flush;
    check(static_cast<bool>(std::cout), "directory report write failed");
}

void run(shape kind, const char* label, unsigned count, bool cursors = false)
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
    if (cursors)
    {
        for (const auto handles : {1U, 8U, 512U})
        {
            for (const auto consume : {66U, 14U, 1U})
            {
                isolated([&] { directories(rig, image, handles, consume); });
            }
        }
        return;
    }
    for (bool bounded : {false, true})
    {
        isolated([&] { sample(rig, image, label, count, bounded); });
    }
}
} // namespace

int main(int argc, char** argv)
{
    try
    {
        if (argc == 2 && std::string_view(argv[1]) == "--directories")
        {
            std::cout << "handles,consume,inodes,position_bytes,first_bytes,close_bytes,entries,calls,"
                         "index_reads,index_hits,elapsed_us\n";
            run(shape::long_names, "long", 65536, true);
            return 0;
        }
        require(argc == 1, errc::invalid, "usage: shora_fs_bounded [--directories]");
        std::cout << "shape,empty_files,access,nonroot_inodes,nonroot_dirs,name_bytes,slots,used_pages,cached_before,"
                     "cached_after,media_heap,media_rss_kib,media_peak_kib,"
                     "assembled_heap,assembled_rss_kib,assembled_peak_kib,before_heap,before_rss_kib,before_peak_kib,"
                     "mounted_heap,mounted_rss_kib,mounted_peak_kib,"
                     "verified_heap,verified_rss_kib,verified_peak_kib,mount_events,"
                     "mount_heap_delta_bytes,mount_us,negative_lookup_ns,anchors,stride,name_passes\n";
        run(shape::empty, "baseline", 0);
        for (const auto count : {1024U, 8192U, 65536U})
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
