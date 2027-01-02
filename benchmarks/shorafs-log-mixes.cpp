// Replay the same requests on each implementation. Include all foreground
// HDD reads and the last retirement. The log itself is untimed.
#include <tau/shora/fs/logged_session.hpp>
#include "../tests/support/v9.hpp"
#include "log-timing.hpp"

#include <cstdlib>
#include <ctime>
#include <future>
#include <numeric>
#include <random>
#include <thread>

namespace
{
using namespace tau::shora;
using namespace tau::shora::test;
using timer = std::chrono::steady_clock;
using mode = logged_session::mode;
constexpr auto page = 4_KiB;
constexpr auto size = 32_GiB;

double ms(timer::time_point start)
{
    return std::chrono::duration<double, std::milli>(timer::now() - start).count();
}

v9_rig seed(std::uint64_t bytes = size, unsigned arena = 393216, unsigned zones = hc620_logical)
{
    v9_rig rig({raid_layout::raid10, 4}, zones + 4);
    auto array = rig.create(zones);
    array->create_volume("files", 130);
    shora_fs fs(*array, "files", shora_fs::mode::format, arena, 3);
    fs.create("random");
    fs.create("append");
    const byte_buffer chunk(1_MiB);
    for (std::uint64_t at = 0; at < bytes; at += chunk.size())
    {
        fs.write(2, at, chunk);
    }
    fs.sync();
    array->checkpoint();
    return rig;
}

struct load
{
    std::mt19937 generator{12345}; // NOLINT(bugprone-random-generator-seed) Identical samples on each build.
    std::vector<bool> used = std::vector<bool>(size / page);
    byte_buffer data = byte_buffer(64_KiB);
    std::uint64_t written = 0, requests = 0;

    void write(logged_session& fs, std::string_view mix)
    {
        const auto width = mix == "8k" ? 2U : mix == "16k" ? 4U : 1U;
        const auto bytes = std::span(data).first(width * page);
        ++requests;
        written += width;
        if (mix == "files")
        {
            fs.write(fs.create("n" + std::to_string(requests)).ino, 0, bytes);
            return;
        }
        auto pos = generator() % (used.size() / width);
        while (used[pos])
        {
            pos = generator() % (used.size() / width);
        }
        used[pos] = true;
        fs.write(2, pos * width * page, bytes);
        if (mix == "read")
        {
            const auto before = fs.stats().visible;
            check(fs.read(2, generator() % used.size() * page, page).size() == page, "short read");
            fs.touch_access(2);
            check(fs.stats().visible == before + 1, "missing relatime frame");
        }
        if (requests % 1000 == 0)
        {
            if (mix == "create")
            {
                fs.write(fs.create("n" + std::to_string(requests)).ino, 0, std::span(data).first(16_KiB));
                written += 4;
            }
            if (mix == "append")
            {
                fs.append(3, data);
                written += 16;
            }
        }
    }
};

struct fixture
{
    v9_rig rig;
    zoned_file_set members;
    std::shared_ptr<v9_media> storage = std::make_shared<v9_media>("log", 4_GiB);
    write_log::devices logs;
    std::shared_ptr<timing_model> clock = std::make_shared<timing_model>(4, log_member(false));
    std::mutex mutex;

    explicit fixture(v9_rig image)
        : rig(std::move(image))
        , members{rig.metadata.devices, rig.devices}
        , logs{std::make_shared<v9_device>(storage, rig.metadata.scheduler)}
    {
        write_log_fence::bind(members, "files", logs, write_log_fence::mode::single);
        for (unsigned i = 0; i < 4; ++i)
        {
            const auto disk = make_timed_member(clock, i, members.metadata[i], members.data[i]);
            members.metadata[i] = disk.metadata;
            members.data[i] = disk.data;
        }
    }

    void prepare(logged_session& fs, std::unique_lock<std::mutex>& guard)
    {
        fs.enable_pipeline(mutex, io::backend::inline_only);
        while (fs.remap_pending())
        {
            fs.background_step(guard, 16384, true);
        }
    }
};

// The same dense file and scatter size as shorafs-random-writes.py.
// Report device service and command counts separately from host time.
void detach()
{
    constexpr unsigned pages = 131072;
    fixture disk(seed(pages * page));
    {
        logged_session fs(disk.members, "files", disk.logs, mode::writable);
        std::unique_lock guard(disk.mutex);
        disk.prepare(fs, guard);
        std::vector<unsigned> order(pages);
        std::iota(order.begin(), order.end(), 0);
        std::mt19937 rng(12345); // NOLINT(bugprone-random-generator-seed) Same scatter on each build.
        std::shuffle(order.begin(), order.end(), rng);
        const byte_buffer image(page, 42);
        for (unsigned i = 0; i < pages / 2; ++i)
        {
            fs.write(2, order[i] * page, image);
        }
        fs.sync();
        while (fs.stats().visible != fs.stats().applied)
        {
            const auto result = fs.background_step(guard, fs.background_budget(), true);
            check(result.edits || result.fold, "stalled scatter");
        }
        guard.unlock();
        fs.drain();
    }
    const auto begin = disk.clock->sync();
    auto start = begin;
    auto before = disk.clock->totals();
    write_log_fence::detach(
        disk.members,
        "files",
        disk.logs,
        [&](std::string_view stage)
        {
            const auto now = disk.clock->sync();
            const auto io = disk.clock->totals() - before;
            std::cout << stage << " model_ms=" << (now - start) / 1000000 << " reads=" << io.reads
                      << " read_KiB=" << io.read_bytes / 1024 << " seeks=" << io.other_seeks + io.readback_seeks << '\n'
                      << std::flush;
            start = now;
            before = disk.clock->totals();
        }
    );
    std::cout << "detach model_ms=" << (start - begin) / 1000000 << '\n';
}

void measure(const v9_rig& image, std::string_view mix, std::size_t pages)
{
    fixture disk(image);
    logged_session fs(disk.members, "files", disk.logs, mode::writable);
    std::unique_lock guard(disk.mutex);
    disk.prepare(fs, guard);
    load work;
    const auto start = disk.clock->sync();
    const auto before = disk.clock->totals();
    const auto target = mix == "files" ? 100000U : pages;
    std::uint64_t installed = 0;
    std::uint64_t turns = 0;
    std::uint64_t largest = 0;
    do
    {
        while (work.written < target && work.written < installed + 32768)
        {
            work.write(fs, mix);
        }
        fs.sync();
        disk.rig.metadata.scheduler->trace.clear();
        const auto step = fs.background_step(guard, fs.background_budget(), true);
        if (step.fold)
        {
            continue;
        }
        check(step.edits && !step.carried, "stalled mixed turn");
        installed += step.pages;
        largest = std::max(largest, step.pages);
        ++turns;
    } while (work.written < target || fs.stats().visible != fs.stats().applied);
    fs.drain();
    check(installed == work.written, "lost pages");
    const auto elapsed = disk.clock->sync() - start;
    const auto io = disk.clock->totals() - before;
    std::cout << mix << " pages=" << installed << " turns=" << turns << " largest=" << largest
              << " model_ms=" << elapsed / 1000000
              << " pages_s=" << static_cast<double>(installed) * 1e9 / static_cast<double>(elapsed)
              << " meta=" << static_cast<double>(io.metadata_write_bytes) / static_cast<double>(4 * page * installed)
              << '\n'
              << std::flush;
}

// Isolate service after the last write. Age the burst over 15 seconds
// with the worker parked. Two of eight lanes share a random sequence.
void burst(std::string_view mix, unsigned count)
{
    check(count && count <= 510 * 1819, "burst must fit in a 4 GiB log");
    fixture disk(seed(size, 1048576, 130));
    const auto now = [&] { return static_cast<std::int64_t>(disk.clock->now()); };
    logged_session fs(disk.members, "files", disk.logs, mode::writable, {}, now);
    std::unique_lock guard(disk.mutex);
    disk.prepare(fs, guard);
    const auto begin = disk.clock->sync();
    load work;
    const byte_buffer image(page);
    std::uint64_t previous = 0;
    for (unsigned i = 0; i < count; ++i)
    {
        disk.clock->wait_until(begin + i * 15'000'000'000ULL / count);
        if (mix == "burst")
        {
            if (i % 8 != 1)
            {
                previous = work.generator() % (size / page);
            }
            fs.write(2, previous * page, image);
        }
        else
        {
            work.write(fs, "4k");
        }
    }
    fs.sync();
    const auto start = disk.clock->sync();
    const auto before = fs.stats();
    std::cout << mix << " frames=" << count << " dirty=" << before.dirty_bytes / page
              << " retained=" << before.retained_bytes / page << " room=" << fs.write_room() << '\n'
              << std::flush;
    std::uint64_t turns = 0;
    std::uint64_t small = 0;
    std::uint64_t wide = 0;
    std::uint64_t copies = 0;
    std::uint64_t placed = 0;
    std::uint64_t idle = 0;
    if (mix == "serial")
    {
        // One drain can issue thousands of checkpoints. Discard the
        // fault injector's strings between barriers, as between turns.
        disk.rig.metadata.simulated.front()->before_barrier = [scheduler = disk.rig.metadata.scheduler]
        {
            const std::scoped_lock lock(scheduler->mutex);
            scheduler->trace.clear();
        };
        const auto step = fs.drain();
        turns = step.edits;
        placed = step.pages;
    }
    else
    {
        const bool force = mix == "unmount";
        while (fs.stats().visible != fs.stats().applied)
        {
            const auto delay = force ? 0 : fs.service_delay_ms();
            check(delay < 2000000, "no next deadline");
            idle += delay;
            disk.clock->wait_until(disk.clock->sync() + delay * 1000000);
            disk.rig.metadata.scheduler->trace.clear();
            const auto at = disk.clock->sync();
            const auto space = fs.stats();
            const auto* reason = force ? "unmount" : fs.turn_reason();
            const auto step = fs.background_step(guard, fs.background_budget(), force);
            if (std::getenv("SHORA_LOG_TRACE"))
            {
                std::cout << "turn=" << turns << " reason=" << (step.fold ? "fold" : reason) << " wait_ms=" << delay
                          << " ms=" << (disk.clock->sync() - at) / 1000000
                          << " frames=" << fs.stats().applied - space.applied << " pages=" << step.pages
                          << " copies=" << step.carried << " hot=" << space.retained_bytes / page << '\n';
            }
            check(step.edits || step.fold || fs.service_delay_ms(), "no progress");
            turns += step.edits;
            small += step.edits && step.pages <= 64;
            wide += step.pages > 4096;
            placed += step.pages;
            copies += step.carried;
        }
    }
    check(placed * page == before.dirty_bytes, "wrong scatter count");
    std::cout << mix << " turns=" << turns;
    if (mix != "serial")
    {
        std::cout << " small=" << small << " wide=" << wide << " copies=" << copies << " idle_ms=" << idle;
    }
    std::cout << " model_ms=" << (disk.clock->sync() - start) / 1000000 << '\n';
}

// Use the same request mutex, off-lock device work and queued direct
// references as the worker. Bound the suffix at reopen so the next
// ordinary edit must fold the exact tree just measured.
void overlap(fixture& disk)
{
    auto members = zoned_file_set{disk.rig.metadata.devices, disk.rig.devices};
    auto drives = std::make_shared<timing_model>(4, log_member(true));
    for (unsigned i = 0; i < 4; ++i)
    {
        const auto member = make_timed_member(drives, i, members.metadata[i], members.data[i]);
        members.metadata[i] = member.metadata;
        members.data[i] = member.data;
    }
    const auto flash = std::make_shared<timing_model>(1, log_leg);
    const auto dummy = std::make_shared<v9_zoned>(
        std::make_shared<v9_media>("unused", hc620_geometry, 1),
        disk.rig.metadata.scheduler
    );
    write_log::devices logs{make_timed_member(flash, 0, disk.logs[0], dummy).metadata};
    logged_index_cache cache;
    cache.suffix_pairs = 1;
    logged_session fs(members, "files", logs, mode::writable, {}, shora_fs::unix_ns, 0, cache);
    std::unique_lock guard(disk.mutex);
    fs.enable_pipeline(disk.mutex);
    while (fs.remap_pending())
    {
        fs.background_step(guard, 64, true);
    }
    const byte_buffer block(page, 37);
    const byte_buffer stream(128_KiB, 83);
    fs.write(2, 0, block);
    fs.sync();
    std::atomic<bool> stop = false;
    using sample = std::pair<timer::time_point, double>;
    const auto client = [&](unsigned kind)
    {
        std::vector<sample> samples;
        while (!stop && samples.size() < 2048)
        {
            const auto at = timer::now();
            std::unique_lock lock(disk.mutex);
            if (kind == 0)
            {
                fs.write(2, 0, block);
                fs.sync();
            }
            else if (kind == 1)
            {
                for (;;)
                {
                    try
                    {
                        fs.write(3, samples.size() * stream.size(), stream);
                        break;
                    }
                    catch (const logged_session::append_retry&)
                    {
                        lock.unlock();
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                        lock.lock();
                    }
                }
            }
            else
            {
                check(fs.read(2, size - (samples.size() + 1) * page, page) == byte_buffer(page), "bad fold read");
            }
            samples.emplace_back(at, ms(at));
            lock.unlock();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return samples;
    };
    std::array<std::future<std::vector<sample>>, 3> clients;
    for (unsigned i = 0; i < clients.size(); ++i)
    {
        clients[i] = std::async(std::launch::async, client, i);
    }
    const auto start = timer::now();
    auto end = start;
    unsigned slices = 0;
    double largest = 0;
    try
    {
        for (;;)
        {
            const auto at = timer::now();
            const auto step = fs.background_step(guard, 64, true);
            if (!step.fold)
            {
                break;
            }
            end = timer::now();
            largest = std::max(largest, ms(at));
            ++slices;
        }
    }
    catch (...)
    {
        stop = true;
        guard.unlock();
        throw;
    }
    stop = true;
    guard.unlock();
    std::cout << "slices=" << slices << " fold_ms=" << std::chrono::duration<double, std::milli>(end - start).count()
              << " max_step_ms=" << largest;
    constexpr std::array names{"sync", "direct", "read"};
    for (unsigned i = 0; i < clients.size(); ++i)
    {
        double longest = 0;
        unsigned count = 0;
        for (const auto& [at, cost] : clients[i].get())
        {
            if (at >= start && at < end)
            {
                ++count;
                longest = std::max(longest, cost);
            }
        }
        check(count, "no requests during fold");
        std::cout << ' ' << names[i] << '=' << count << " max_ms=" << longest;
    }
    guard.lock();
    std::cout << " references=" << fs.stats().referenced_pages << '\n' << std::flush;
    fs.sync();
    check(fs.read(3, 0, stream.size()) == stream && fs.read(2, 0, page) == block, "lost racing write");
}

void profile(const v9_rig& image, unsigned groups, bool fold)
{
    fixture disk(image);
    load work;
    {
        logged_session fs(disk.members, "files", disk.logs, mode::writable);
        std::unique_lock guard(disk.mutex);
        disk.prepare(fs, guard);
        for (unsigned i = 0; i < groups; ++i)
        {
            for (unsigned p = 0; p < 16384; ++p)
            {
                work.write(fs, "4k");
            }
            fs.sync();
            disk.rig.metadata.scheduler->trace.clear();
            check(fs.background_step(guard, 16384, true).pages == 16384, "short seed");
            if (i % 8 == 7)
            {
                std::cout << "seeded=" << work.written << '\n' << std::flush;
            }
        }
        if (fold)
        {
            fs.truncate(3, 256_MiB);
            check(fs.drain().deltas, "lost suffix before pressure");
        }
    }
    if (fold)
    {
        overlap(disk);
        return;
    }
    const auto start = timer::now();
    const auto before = disk.clock->sync();
    logged_session fs(disk.members, "files", disk.logs, mode::writable);
    const auto opened = ms(start);
    std::unique_lock guard(disk.mutex);
    disk.prepare(fs, guard);
    const auto ready = ms(start);
    const auto open_io = disk.clock->sync() - before;
    double longest = 0;
    double first = 0;
    for (unsigned i = 0; i < 64; ++i)
    {
        const auto at = timer::now();
        work.write(fs, "4k");
        fs.sync();
        const auto duration = ms(at);
        if (!i)
        {
            first = duration;
        }
        longest = std::max(longest, duration);
    }
    std::cout << "reopen_ms=" << opened << " ready_ms=" << ready << " model_ms=" << open_io / 1000000
              << " first_sync_write_ms=" << first << " longest_ms=" << longest << '\n'
              << std::flush;
    for (auto width : {16384U, 1U, 16384U, 64U, 16384U, 2560U})
    {
        while (fs.stats().visible < fs.stats().applied + 32768)
        {
            work.write(fs, "4k");
        }
        fs.sync();
        const auto at = std::clock();
        const auto result = fs.background_step(guard, width, true);
        const auto cpu = std::clock() - at;
        std::cout << "budget=" << width << " installed=" << result.pages
                  << " cpu_ms=" << static_cast<double>(cpu) * 1000.0 / CLOCKS_PER_SEC << '\n'
                  << std::flush;
    }
}
} // namespace

int main(int argc, char** argv)
try
{
    if (argc > 1 && std::string_view(argv[1]) == "detach")
    {
        detach();
        return 0;
    }
    const auto count = argc > 2 ? static_cast<unsigned>(std::stoul(argv[2])) : 131072U;
    const std::string_view command = argc > 1 ? argv[1] : "all";
    if (command == "burst" || command == "single" || command == "serial" || command == "unmount")
    {
        burst(command, argc > 2 ? count : command == "burst" ? 645000 : command == "single" ? 580000 : 786432);
        return 0;
    }
    const auto image = seed();
    if (command == "profile" || command == "fold")
    {
        profile(image, argc > 2 ? count : 73, command == "fold");
        return 0;
    }
    for (const auto* mix : {"4k", "create", "append", "8k", "16k", "read", "files"})
    {
        if (command == "all" || command == mix)
        {
            measure(image, mix, count);
        }
    }
}
catch (const std::exception& e)
{
    std::cerr << e.what() << '\n';
    return 1;
}
