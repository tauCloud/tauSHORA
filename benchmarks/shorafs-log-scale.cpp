// Linux/glibc. Run each fixture in a fresh process. The wrapped mutex
// is the actual guard passed to background_step, including retirement.
#include <tau/shora/device/timed_device.hpp>
#include <tau/shora/fs/logged_session.hpp>
#include "../src/fs/ownership.hpp"
#include "../tests/support/v9.hpp"

#include <atomic>
#include <barrier>
#include <chrono>
#include <ctime>
#include <future>
#include <numeric>
#include <random>

#include <malloc.h>

namespace
{
using namespace tau::shora;
using namespace tau::shora::test;
using timer = std::chrono::steady_clock;
using session = logged_session;
constexpr auto page = 4_KiB;
constexpr unsigned turns = 64;
thread_local pthread_mutex_t* watched = nullptr;
thread_local std::int64_t entered = 0;
thread_local std::int64_t held = 0, longest = 0;
thread_local bool opening = false;
thread_local std::size_t allocations = 0, requested = 0;

std::int64_t elapsed(timer::time_point start)
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(timer::now() - start).count();
}

std::int64_t heap()
{
    const auto info = mallinfo2();
    return static_cast<std::int64_t>(info.uordblks + info.hblkhd);
}

// Run just the production ownership check, without any simulated media.
void ownership(std::uint64_t tb)
{
    const auto pages = tb * 1'000'000'000'000ULL / page;
    const auto before = heap();
    detail::extent_ownership claims;
    const auto run = 8_MiB / page;
    opening = true;
    for (std::uint64_t first = 0; first < pages; first += run)
    {
        claims.claim(first, std::min<std::uint64_t>(pages - first, run));
        check(!claims.bitmap_bytes(), "bitmap for contiguous run");
    }
    opening = false;
    const auto retained = heap() - before;
    std::cout << "pages " << pages << " allocations " << allocations << " requested_bytes " << requested
              << " heap_bytes " << retained << " bitmap_bytes " << claims.bitmap_bytes() << '\n';
}

// Keep the installer stopped until after the CPU sample. The sparse
// log device owns its media independently of each session.
void overlay(std::string_view mode, unsigned count)
{
    const bool pages = mode == "overwrites";
    const bool hidden = mode == "hidden";
    const unsigned dirs = mode == "spread" ? 100 : 1;
    const auto name = [](unsigned i) { return "f" + std::to_string(1000000 + i); };
    v9_rig rig({raid_layout::raid10, 4}, 134);
    {
        auto array = rig.create(130);
        array->create_volume("bench", 130);
        shora_fs fs(*array, "bench", shora_fs::mode::format, 65536, 3);
        fs.create("map");
        if (hidden)
        {
            for (unsigned i = 0; i < count; ++i)
            {
                fs.create(name(i));
            }
        }
        fs.sync();
        array->checkpoint();
    }
    rig.restart();
    zoned_file_set members{rig.metadata.devices, rig.devices};
    const auto log = std::make_shared<v9_device>(std::make_shared<v9_media>("log", 4_GiB), rig.metadata.scheduler);
    const write_log::devices logs{log, nullptr};
    write_log_fence::bind(members, "bench", logs, write_log_fence::mode::single);
    const auto model = std::make_shared<timing_model>(4, timing_parameters{250_MiB, 12'000'000, 8'333'333});
    for (unsigned i = 0; i < 4; ++i)
    {
        const auto disk = make_timed_member(model, i, members.metadata[i], members.data[i]);
        members.metadata[i] = disk.metadata;
        members.data[i] = disk.data;
    }
    const auto open = [&] { return std::make_unique<session>(members, "bench", logs, session::mode::writable); };
    auto owner = open();
    const auto empty = heap();
    owner.reset();
    const auto fixed = empty - heap();
    owner = open();
    const byte_buffer data(page, 13);
    std::vector<std::uint64_t> parents;
    std::vector<std::uint64_t> files;
    auto& fs = *owner;
    for (unsigned i = 0; i < dirs && !pages && !hidden; ++i)
    {
        parents.push_back(fs.mkdir(name(i)).ino);
    }
    for (unsigned i = 0; i < count; ++i)
    {
        if (pages)
        {
            fs.write(2, i * page, data);
        }
        else if (hidden)
        {
            fs.unlink(name(i));
        }
        else
        {
            files.push_back(fs.create(name(i), parents[i % dirs]).ino);
            fs.write(files.back(), 0, data);
        }
    }
    fs.sync();
    const auto bytes = heap();
    owner.reset();
    std::cout << mode << " count " << count << " fixed_heap " << fixed << " extra_heap " << bytes - heap() - fixed;
    owner = open();
    auto& view = *owner;
    const auto start = model->totals();
    unsigned writes = 0;
    unsigned barriers = 0;
    log->observe_write = [&](auto, auto) { ++writes; };
    log->before_barrier = [&] { ++barriers; };
    const auto reads = log->reads;
    auto measure = [](const char* label, unsigned n, auto op)
    {
        const auto before = std::clock();
        for (unsigned i = 0; i < n; ++i)
        {
            op(i);
        }
        const auto ns = (std::clock() - before) * 1'000'000'000LL / CLOCKS_PER_SEC;
        std::cout << ' ' << label << "_ns " << ns / n;
    };
    std::vector<shora_fs::directory_entry> out;
    if (pages)
    {
        std::mt19937 rng(4701); // NOLINT(bugprone-random-generator-seed): same offsets across builds
        check(view.stats().dirty_bytes == count * page, "missing dirty pages");
        measure("overwrite", 1024, [&](unsigned) { view.write(2, rng() % count * page, data); });
    }
    else if (hidden)
    {
        view.open_directory(1, 1);
        measure("first", 32, [&](unsigned) { view.read_directory(1, 1, 0, out); });
        check(out.size() == 3, "hidden names listed");
        view.close_directory(1, 1);
    }
    else
    {
        const auto index = [=](unsigned i) { return i * 7919U % count; };
        measure("stat", 16384, [&](unsigned i) { check(view.stat(files[index(i)]).has_value(), "missing file"); });
        measure(
            "lookup_open",
            16384,
            [&](unsigned i)
            {
                const auto k = index(i);
                const auto f = view.lookup(name(k), parents[k % dirs]);
                check(f && view.stat(f->ino) && !f->directory, "bad open");
            }
        );
        measure("service", 16384, [&](unsigned) { check(view.needs_service(), "lost backlog"); });
        measure("read", 1024, [&](unsigned i) { check(view.read(files[index(i)], 0, page) == data, "bad data"); });
        measure(
            "readdir",
            dirs,
            [&](unsigned i)
            {
                view.open_directory(parents[i], 1);
                std::size_t off = 0;
                do
                {
                    view.read_directory(parents[i], 1, off, out);
                    off += out.size();
                } while (!out.empty());
                check(off == count / dirs + 2, "wrong child count");
                view.close_directory(parents[i], 1);
            }
        );
        measure("create", 512, [&](unsigned i) { view.create(name(count + i), parents[i % dirs]); });
        measure(
            "rename",
            512,
            [&](unsigned i)
            { view.rename(name(count + i), name(count + 512 + i), parents[i % dirs], parents[i % dirs]); }
        );
        measure("unlink", 512, [&](unsigned i) { view.unlink(name(i), parents[i % dirs]); });
    }
    std::cout << " member_commands " << (model->totals() - start).commands << " log_r/w/barrier " << log->reads - reads
              << '/' << writes << '/' << barriers;
    view.sync();
    if (pages)
    {
        // Same serialization as the mount, excluding transport and the
        // background worker. Park 32 submitters before sampling process CPU.
        std::mutex guard;
        std::barrier ready(33);
        std::array<std::future<void>, 32> jobs;
        unsigned offset = 0;
        for (auto& job : jobs)
        {
            job = std::async(
                std::launch::async,
                [&, seed = ++offset]
                {
                    std::mt19937 rng(seed);
                    ready.arrive_and_wait();
                    for (unsigned i = 0; i < 32; ++i)
                    {
                        const std::scoped_lock hold(guard);
                        view.write(2, rng() % count * page, data);
                    }
                }
            );
        }
        const auto cpu = std::clock();
        ready.arrive_and_wait();
        for (auto& job : jobs)
        {
            job.get();
        }
        const auto ns = (std::clock() - cpu) * 1'000'000'000LL / CLOCKS_PER_SEC;
        std::cout << " qd32_cpu_ns " << ns / 1024;
        view.sync();
    }
    else if (!hidden)
    {
        measure(
            "create_sync",
            32,
            [&](unsigned i)
            {
                view.create(name(count + 1024 + i), parents[i % dirs]);
                view.sync();
            }
        );
    }
    std::cout << " through_sync_member " << (model->totals() - start).commands << " log_r/w/barrier "
              << log->reads - reads << '/' << writes << '/' << barriers;
    const auto before = model->totals();
    const auto at = model->sync();
    std::mutex mutex;
    longest = held = 0;
    watched = mutex.native_handle();
    unsigned slices = 0;
    session::drain_result step;
    {
        std::unique_lock lock(mutex);
        step = view.background_step(lock, view.background_budget(), true, [&] { ++slices; });
    }
    watched = nullptr;
    std::cout << " rewound " << step.rewound << " rebased " << step.rebased << " installed " << step.pages;
    const auto io = model->totals() - before;
    std::cout << " slices " << slices << " max_guard_ns " << longest << " model_ns " << model->sync() - at
              << " commands " << io.commands << " r/meta/data/flush " << io.reads << '/' << io.metadata_writes << '/'
              << io.data_writes << '/' << io.flushes << '\n';
}

struct fixture
{
    v9_rig rig{{raid_layout::raid10, 4}, 24, 16_GiB, hc620_geometry};
    std::shared_ptr<v9_device> leg;
    write_log::devices logs{};
    zoned_file_set members{};

    stripe_journal_layout layout{};

    void build(unsigned count, bool extents, std::string_view operation = {})
    {
        {
            auto array = rig.create(20, 64_KiB);
            layout = array->journal_layout();
            array->create_volume("bench", 20);
            shora_fs fs(
                *array,
                "bench",
                shora_fs::mode::format,
                operation == "install" ? 12288 + count / 12
                : operation.empty()    ? 512 + count / 12
                                       : 4096,
                3
            );
            fs.configure_cache(0, false);
            if (extents)
            {
                array->set_index_cache_pages("fs/bench", 65536);
                fs.enable_append_batching(true);
                const auto ino = fs.create("map").ino;
                const byte_buffer zeros(page);
                for (unsigned i = 0; i < count; ++i)
                {
                    fs.write(ino, i * page * 2, zeros);
                    if (!(i % 10000))
                    {
                        rig.metadata.scheduler->trace.clear();
                    }
                }
                fs.sync();
                check(fs.extent_count(ino) == count, "wrong extent fixture");
            }
            else
            {
                for (unsigned i = 0; i < count; ++i)
                {
                    fs.create("f" + std::to_string(10000000 + i));
                }
            }
            if (!operation.empty() && !extents)
            {
                fs.write(2, 0, byte_buffer(64 * page - (operation == "append" ? 512 : 0), 3));
            }
            fs.sync();
            array->checkpoint();
        }
        rig.restart();
        if (operation.empty())
        {
            auto start = timer::now();
            auto array = rig.open();
            auto native = elapsed(start);
            start = timer::now();
            const shora_fs fs(*array, "bench", shora_fs::mode::mount);
            std::cout << "native_us " << native / 1000 << " ordinary_mount_us " << elapsed(start) / 1000 << '\n';
        }
        rig.restart();
        members = {rig.metadata.devices, rig.devices};
        leg = std::make_shared<v9_device>(std::make_shared<v9_media>("log", 4_GiB), rig.metadata.scheduler);
        logs[0] = leg;
        write_log_fence::bind(members, "bench", logs, write_log_fence::mode::single);
        rig.metadata.scheduler->trace.clear();
    }

    // Park one real batch at its first member barrier. All operations,
    // including the first partial-page append, must finish before it returns.
    void synced(std::string_view operation, unsigned count)
    {
        build(2, false, operation);
        session fs(members, "bench", logs, session::mode::writable);
        for (unsigned i = 0; i < 4; ++i)
        {
            fs.write(3, i * page * 16, byte_buffer(16 * page, 6));
        }
        fs.sync();
        std::mutex mutex;
        std::atomic<unsigned> members_seen = 0;
        std::atomic<unsigned> batches = 0;
        std::promise<void> parked;
        std::promise<void> release;
        auto gate = release.get_future();
        auto barrier = [&]
        {
            if (++members_seen == 1)
            {
                parked.set_value();
                gate.wait();
            }
        };
        for (auto& device : rig.metadata.simulated)
        {
            device->before_barrier = barrier;
        }
        for (auto& device : rig.simulated)
        {
            device->data.before_barrier = barrier;
        }
        auto worker = std::async(
            std::launch::async,
            [&]
            {
                std::unique_lock lock(mutex);
                const auto step = fs.background_step(lock, 64, true);
                check(step.pages == 64, "short worker batch");
                batches += step.edits;
            }
        );
        std::atomic<unsigned> writes = 0;
        std::atomic<unsigned> barriers = 0;
        std::vector<std::int64_t> times;
        std::map<std::pair<unsigned, unsigned>, unsigned> traffic;
        const byte_buffer payload(operation == "append" ? 512 : page, 11);
        try
        {
            check(
                parked.get_future().wait_for(std::chrono::seconds(15)) == std::future_status::ready,
                "no member barrier"
            );
            leg->observe_write = [&](auto, auto) { ++writes; };
            leg->before_barrier = [&] { ++barriers; };
            watched = mutex.native_handle();
            for (unsigned i = 0; i < count; ++i)
            {
                held = 0;
                const auto before = std::pair{writes.load(), barriers.load()};
                {
                    std::unique_lock lock(mutex, std::try_to_lock);
                    entered = elapsed({}); // try_lock bypasses the lock wrapper.
                    check(lock.owns_lock(), "guard held at member barrier");
                    if (operation == "append")
                    {
                        fs.append(2, payload);
                    }
                    else
                    {
                        const auto ino = operation == "create" ? fs.create(std::to_string(i)).ino : 2;
                        fs.write(ino, operation == "create" ? 0 : i % 64 * page, payload);
                    }
                    fs.sync();
                }
                times.push_back(held);
                check(members_seen == 1 && !batches, "member progress during request");
                ++traffic[{writes - before.first, barriers - before.second}];
            }
            watched = nullptr;
        }
        catch (...)
        {
            release.set_value();
            worker.wait();
            throw;
        }
        const auto member_waits = members_seen.load() - 1;
        const auto batch_waits = batches.load();
        leg->observe_write = {};
        leg->before_barrier = {};
        release.set_value();
        worker.get();
        std::ranges::sort(times);
        check(batches == 1 && times.front() > 0, "missing batch or guard measurement");
        std::cout << operation << " ops " << count << " (writes,barriers)";
        for (const auto& [calls, n] : traffic)
        {
            std::cout << " (" << calls.first << ',' << calls.second << ")x" << n;
        }
        std::cout << " member_waits " << member_waits << " batch_waits " << batch_waits << " batch_barriers "
                  << members_seen << " guard_ns_p50 " << times[(count - 1) / 2] << " p99 "
                  << times[count - 1 - count / 100] << " max " << times.back() << '\n';
    }

    // Use the same stream for each budget. Finish each burst before
    // starting the next, counting both publication and retirement.
    void buffered(unsigned budget, bool sequential)
    {
        build(2, false, "buffered");
        session fs(members, "bench", logs, session::mode::writable);
        constexpr unsigned pages = 1024;
        const unsigned width = sequential ? 16 : 1;
        const unsigned count = 4 * pages / width;
        const byte_buffer payload(width * page, 11);
        std::vector<unsigned> offsets(count);
        std::iota(offsets.begin(), offsets.end(), 0U);
        if (!sequential)
        {
            for (unsigned i = 0; i < pages; i += 16)
            {
                fs.write(2, i * page, byte_buffer(16 * page, 3));
            }
            fs.drain();
            std::mt19937 rng(4701); // NOLINT(bugprone-random-generator-seed): repeat each budget
            for (auto part = std::span(offsets); !part.empty(); part = part.subspan(pages))
            {
                std::iota(part.begin(), part.begin() + pages, 0U);
                std::ranges::shuffle(part.first(pages), rng);
            }
        }
        std::uint64_t writes = 0;
        std::uint64_t barriers = 0;
        std::uint64_t batches = 0;
        std::uint64_t placed = 0;
        std::int64_t foreground = 0;
        leg->observe_write = [&](auto, auto) { ++writes; };
        leg->before_barrier = [&] { ++barriers; };
        std::mutex mutex;
        watched = mutex.native_handle();
        held = 0;
        const auto start = std::clock();
        for (unsigned i = 0; i < count; ++i)
        {
            const auto before = held;
            {
                std::unique_lock guard(mutex);
                fs.write(sequential ? 3 : 2, offsets[i] * payload.size(), payload);
            }
            foreground += held - before;
            if ((i + 1) * width % budget == 0)
            {
                std::unique_lock guard(mutex);
                while (fs.stats().applied != fs.stats().visible)
                {
                    const auto step = fs.background_step(guard, budget, true);
                    check(step.edits || step.remap, "buffered step stalled");
                    batches += step.edits;
                    placed += step.pages;
                }
            }
        }
        const auto cpu = std::clock() - start;
        watched = nullptr;
        leg->observe_write = {};
        leg->before_barrier = {};
        check(placed == std::uint64_t{count} * width && foreground && held > foreground, "short buffered fixture");
        std::cout << "bytes " << payload.size() << " ops " << count << " budget " << budget << " log_writes " << writes
                  << " log_barriers " << barriers << " batches " << batches << " pages " << placed << " cpu_ns/op "
                  << cpu * 1'000'000'000LL / CLOCKS_PER_SEC / count << " request_guard_ns/op " << foreground / count
                  << " worker_guard_ns/op " << (held - foreground) / count << '\n';
    }

    void install(unsigned count, bool shared)
    {
        build(count, true, "install");
        const auto clock = std::make_shared<timing_model>(4);
        for (unsigned i = 0; i < 4; ++i)
        {
            const auto disk = make_timed_member(clock, i, members.metadata[i], members.data[i]);
            members.metadata[i] = disk.metadata;
            members.data[i] = disk.data;
        }
        session fs(members, "bench", logs, session::mode::writable);
        std::mutex mutex;
        // Fold any pre-bind journal and start on a stripe boundary.
        for (unsigned i = 0; i < 32; ++i)
        {
            fs.write(2, i * page * 2, byte_buffer(page, 9));
        }
        fs.drain();
        if (shared)
        {
            fs.enable_pipeline(mutex, io::backend::inline_only);
        }
        std::vector<unsigned> offsets(count);
        std::iota(offsets.begin(), offsets.end(), 0U);
        std::mt19937 rng(4701); // NOLINT(bugprone-random-generator-seed): identical positions on both builds
        std::cout << "extents,pages,member,edits,model_ns,max_guard_ns,data_w,tail_w,sum_w,map_w,fs_w,journal_w,root_w,"
                     "flush,fua,leaf,branch,sum_lookup,post_leaf,post_branch,post_sum,cow_compare,root_r,tail_r,data_r,"
                     "read_bytes,meta_bytes\n";
        for (unsigned n : {64U, 128U, 512U, 2048U, 8192U})
        {
            std::ranges::shuffle(offsets, rng);
            const byte_buffer image(page, 17);
            for (auto i : std::span(offsets).first(n))
            {
                fs.write(2, i * page * 2, image);
            }
            fs.sync();
            const auto start = clock->sync();
            const auto before = clock->counters();
            std::array<std::array<unsigned, 6>, 4> writes{};
            std::array<std::array<unsigned, 9>, 4> reads{};
            std::array<std::map<std::uint64_t, std::size_t>, 4> pending;
            std::array<bool, 4> published{};
            std::array<std::uint64_t, 4> packs{};
            for (unsigned i = 0; i < 4; ++i)
            {
                packs[i] = rig.simulated[i]->data.reads;
                auto& dev = *rig.metadata.simulated[i];
                dev.observe_write = [&, i](auto at, auto size)
                {
                    auto kind = region(at);
                    ++writes[i][kind];
                    if (kind != 5)
                    {
                        pending[i][at] = size;
                    }
                    else
                    {
                        published[i] = true;
                    }
                };
                dev.observe_read = [&, i](auto at, std::span<const std::uint8_t> bytes)
                {
                    auto& r = reads[i];
                    auto kind = region(at);
                    if (kind == 5)
                    {
                        ++r[7];
                    }
                    else if (auto it = pending[i].find(at); it != pending[i].end() && it->second == bytes.size())
                    {
                        pending[i].erase(it);
                        ++r[6];
                    }
                    else if (kind == 0)
                    {
                        ++r[8];
                    }
                    else
                    {
                        check((kind == 1 || kind == 3) && bytes.size() == page, "unexpected metadata read");
                        const auto body = unframe(bytes);
                        decoder d{body};
                        check(d.string() == "tauSHORA-index-page" && d.u32() == 2, "unexpected index");
                        (void)d.string();
                        (void)d.string();
                        (void)d.u32();
                        (void)d.u64();
                        ++r[(published[i] ? 3 : 0) + (kind == 1 ? 2 : d.u8() != 0)];
                    }
                };
            }
            unsigned edits = 0;
            std::uint64_t placed = 0;
            longest = 0;
            watched = mutex.native_handle();
            while (fs.stats().applied != fs.stats().visible)
            {
                published.fill(false);
                std::unique_lock guard(mutex);
                const auto step = fs.background_step(guard, fs.background_budget(), true);
                check(step.edits && !step.carried, "stalled install");
                edits += step.edits;
                placed += step.pages;
            }
            watched = nullptr;
            check(placed == n, "short install");
            const auto duration = clock->sync() - start;
            const auto after = clock->counters();
            for (unsigned i = 0; i < 4; ++i)
            {
                rig.metadata.simulated[i]->observe_write = {};
                rig.metadata.simulated[i]->observe_read = {};
                const auto stats = after[i] - before[i];
                const auto pack = rig.simulated[i]->data.reads - packs[i];
                const auto& w = writes[i];
                const auto& r = reads[i];
                check(
                    std::accumulate(w.begin(), w.end(), 0ULL) == stats.metadata_writes && pending[i].empty(),
                    "unverified writes"
                );
                check(std::accumulate(r.begin(), r.end(), pack) == stats.reads, "unclassified reads");
                std::cout << count << ',' << n << ',' << i << ',' << edits << ',' << duration << ',' << longest << ','
                          << stats.data_writes;
                for (auto k : w)
                {
                    std::cout << ',' << k;
                }
                std::cout << ',' << stats.flushes << ',' << stats.fua_writes;
                for (auto k : r)
                {
                    std::cout << ',' << k;
                }
                std::cout << ',' << pack << ',' << stats.read_bytes << ',' << stats.metadata_write_bytes << '\n';
            }
            std::cout.flush();
        }
    }

    unsigned region(std::uint64_t at) const
    {
        if (at < checkpoint_store::media_size)
        {
            return 5;
        }
        at -= checkpoint_store::media_size;
        const auto end = layout.region_offset + layout.region_bytes;
        if (at < 24ULL * 2 * 132_KiB)
        {
            return 0;
        }
        if (at < layout.region_offset)
        {
            return 1;
        }
        if (at < end)
        {
            return 4;
        }
        return at < end + stripe_array::map_region_size(24) ? 2 : 3;
    }

    void scale(unsigned count, bool extents)
    {
        build(count, extents);
        const auto bytes = heap();
        opening = true;
        auto start = timer::now();
        auto owner = std::make_unique<session>(members, "bench", logs, session::mode::writable);
        auto& fs = *owner;
        const auto open = elapsed(start);
        opening = false;
        const auto retained = heap() - bytes;
        const auto& tree = fs.open_tree_stats();
        std::cout << "open_allocations " << allocations << " requested_bytes " << requested << " nodes "
                  << tree.nodes_read << " slot_loads " << tree.slot_loads << " proofs " << tree.proofs_read
                  << " bitmap_peak " << tree.overlap_bitmap_bytes << '\n';
        if (extents)
        {
            check(tree.nodes_read == count && !tree.proofs_read, "extra extent walk");
            check(count < 1000000 || allocations < count, "per-extent allocation on open");
            check(!tree.overlap_bitmap_bytes, "contiguous placement needed a bitmap");
        }
        std::mutex mutex;
        const byte_buffer image(page, 17);
        std::array<std::int64_t, turns> admit{};
        std::array<std::int64_t, turns> guard{};
        std::array<std::int64_t, turns> stats{};
        std::int64_t first = 0;
        std::int64_t other = 0;
        for (unsigned turn = 0; turn < turns; ++turn)
        {
            const unsigned index = (turn * 7919U) % count;
            const auto ino = extents ? 2U : index + 2;
            start = timer::now();
            fs.write(ino, extents ? index * page * 2 : 0, image);
            admit[turn] = elapsed(start);
            start = timer::now();
            check(fs.stat(ino) && fs.usage().files && fs.stats().dirty_bytes, "missing page");
            stats[turn] = elapsed(start);
            fs.sync();
            watched = mutex.native_handle();
            held = 0;
            start = timer::now();
            {
                std::unique_lock lock(mutex);
                const auto step = fs.background_step(lock, 1, true);
                check(step.pages == 1 && step.rewound == 1 && step.rebased == 1, "unbounded single-page step");
            }
            (turn ? other : first) += elapsed(start);
            guard[turn] = held;
            watched = nullptr;
        }
        const auto final_heap = heap();
        std::cout << "open_us " << open / 1000 << " heap_bytes " << retained << " first_us " << first / 1000
                  << " later_us " << other / (turns - 1) / 1000;
        const auto report = [](std::string_view name, auto& samples)
        {
            std::ranges::sort(samples);
            std::cout << ' ' << name << "_ns "
                      << std::accumulate(samples.begin(), samples.end(), std::int64_t{}) / turns << " " << name
                      << "_p50 " << samples[(turns - 1) / 2] << " " << name << "_max " << samples.back();
        };
        report("guard", guard);
        report("admit", admit);
        report("stats", stats);
        std::cout << '\n';
        if (extents)
        {
            start = timer::now();
            fs.truncate(2, count * page);
            std::cout << "truncate_admission_us " << elapsed(start) / 1000 << " range_nodes " << fs.stats().range_nodes
                      << '\n';
            check(fs.stats().range_nodes <= tree.max_height, "clean truncate took a second path");
            const auto clipped = fs.stat(2);
            check(clipped && clipped->allocated == (count + 1) / 2 * page, "wrong clipped allocation");
        }
        owner.reset();
        std::cout << "retained_after_steps " << final_heap - heap() << '\n';
    }
};
} // namespace

// LP64 Linux. Count scalar operator new calls on the opening thread,
// including temporaries freed before the retained heap sample.
extern "C" void* wrap_new(std::size_t) asm("__wrap__Znwm");
extern "C" void* real_new(std::size_t) asm("__real__Znwm");

void* wrap_new(std::size_t size)
{
    if (opening)
    {
        ++allocations;
        requested += size;
    }
    return real_new(size);
}

extern "C" int wrap_lock(pthread_mutex_t*) asm("__wrap_pthread_mutex_lock");
extern "C" int wrap_unlock(pthread_mutex_t*) asm("__wrap_pthread_mutex_unlock");
extern "C" int real_lock(pthread_mutex_t*) asm("__real_pthread_mutex_lock");
extern "C" int real_unlock(pthread_mutex_t*) asm("__real_pthread_mutex_unlock");

int wrap_lock(pthread_mutex_t* mutex)
{
    const int code = real_lock(mutex);
    if (mutex == watched)
    {
        entered = elapsed({});
    }
    return code;
}

int wrap_unlock(pthread_mutex_t* mutex)
{
    if (mutex == watched)
    {
        const auto duration = elapsed({}) - entered;
        held += duration;
        longest = std::max(longest, duration);
    }
    return real_unlock(mutex);
}

int main(int argc, char** argv)
try
{
    check(
        argc == 3,
        "usage: shora_fs_log_scale files|extents|sync|install|shared|pending|spread|hidden|overwrites COUNT, buffered "
        "PAGES "
        "or ownership TB"
    );
    const std::string_view mode(argv[1]);
    const auto count = std::stoul(argv[2]);
    if (mode == "pending" || mode == "spread" || mode == "hidden" || mode == "overwrites")
    {
        check(count >= 1000 && count <= (mode == "overwrites" ? 400000U : 100000U) && count % 100 == 0, "bad count");
        overlay(mode, static_cast<unsigned>(count));
        return 0;
    }
    if (mode == "ownership")
    {
        check(count && count <= 100, "bad volume size");
        ownership(count);
        return 0;
    }
    if (mode == "buffered")
    {
        check(count == 64 || count == 128 || count == 256, "bad page budget");
        for (bool sequential : {false, true})
        {
            fixture{}.buffered(static_cast<unsigned>(count), sequential);
        }
        return 0;
    }
    if (mode == "install" || mode == "shared")
    {
        check(count == 16384 || count == 1000000, "bad fixture");
        fixture{}.install(static_cast<unsigned>(count), mode == "shared");
        return 0;
    }
    if (mode == "sync")
    {
        check(count && count <= 1000, "bad operation count");
        for (const auto* op : {"overwrite", "create", "append"})
        {
            fixture{}.synced(op, static_cast<unsigned>(count));
        }
        return 0;
    }
    check((mode == "files" || mode == "extents") && count >= 10000 && count <= 1000000, "bad fixture");
    fixture bench;
    bench.scale(static_cast<unsigned>(count), mode == "extents");
}
catch (const std::exception& e)
{
    std::cerr << e.what() << '\n';
    return 1;
}
