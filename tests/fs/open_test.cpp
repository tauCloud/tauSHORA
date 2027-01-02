#include <tau/shora/fs/logged_session.hpp>
#include "../support/cases.hpp"
#include "../support/v9.hpp"

#include <numeric>

namespace tau::shora::test
{
namespace
{
constexpr auto id = "fs/v";
constexpr auto page = 4_KiB;
constexpr auto first = 2_MiB;
using mode = shora_fs::mode;

std::uint64_t data_reads(const v9_rig& rig)
{
    std::uint64_t calls = 0;
    for (const auto& disk : rig.simulated)
    {
        if (disk)
        {
            calls += disk->data.reads;
        }
    }
    return calls;
}

struct counts
{
    std::array<std::size_t, 4> calls{}, last{};
    std::size_t bytes = 0, backwards = 0, merged = 0, peak = 0, active = 0;
    std::uint64_t arena = 0;
    std::size_t index_calls = 0, index_peak = 0, index_active = 0;
    std::array<std::size_t, 4> runs{};
    std::mutex mutex;
    std::condition_variable ready;

    std::size_t print(const char* phase, const v9_rig& rig)
    {
        const auto total = std::accumulate(calls.begin(), calls.end(), std::size_t{});
        std::cout << "  " << phase << " metadata " << total << " (" << calls[0] << ' ' << calls[1] << ' ' << calls[2]
                  << ' ' << calls[3] << ") pages " << bytes / page << " backwards " << backwards << " merged " << merged
                  << " peak " << peak << " fs calls " << index_calls << " fs peak " << index_peak << " data "
                  << data_reads(rig) << '\n'
                  << std::flush;
        return total;
    }
};

// Count at the device boundary. Hold the first large read briefly outside
// the shared simulator lock to detect actual overlap on distinct members.
class counted final : public storage_device
{
    std::shared_ptr<storage_device> device_;
    std::size_t member_;
    counts& log_;

public:
    counted(std::shared_ptr<storage_device> dev, std::size_t member, counts& log)
        : device_(std::move(dev))
        , member_(member)
        , log_(log)
    {
    }

    const std::string& identity() const override
    {
        return device_->identity();
    }

    std::uint64_t size() const override
    {
        return device_->size();
    }

    bool independent_member_io() const override
    {
        return true;
    }

    void write(std::uint64_t at, std::span<const std::uint8_t> bytes) override
    {
        device_->write(at, bytes);
    }

    void flush() override
    {
        device_->flush();
    }

    void write_fua(std::uint64_t at, std::span<const std::uint8_t> bytes) override
    {
        device_->write_fua(at, bytes);
    }

    byte_buffer read(std::uint64_t at, std::size_t n) const override
    {
        {
            std::unique_lock lock(log_.mutex);
            ++log_.calls[member_];
            log_.backwards += at < std::exchange(log_.last[member_], at);
            log_.bytes += n;
            log_.peak = std::max(log_.peak, ++log_.active);
            log_.merged += n > page && at >= checkpoint_store::media_size;
            if (at >= log_.arena)
            {
                ++log_.index_calls;
                log_.index_peak = std::max(log_.index_peak, ++log_.index_active);
                log_.ready.notify_all();
                if (n >= 64_KiB && !log_.runs[member_]++ && log_.index_peak < 2)
                {
                    log_.ready.wait_for(lock, std::chrono::seconds(1), [&] { return log_.index_peak > 1; });
                }
            }
        }
        auto bytes = device_->read(at, n);
        std::scoped_lock lock(log_.mutex);
        if (at >= log_.arena)
        {
            --log_.index_active;
        }
        --log_.active;
        return bytes;
    }
};

void trace(v9_rig& rig, counts& log)
{
    rig.restart();
    auto& devices = rig.metadata.devices;
    for (std::size_t i = 0; i < devices.size(); ++i)
    {
        devices[i] = std::make_shared<counted>(devices[i], i, log);
    }
}

struct workload
{
    std::uint64_t arena, count, allocated;
    std::uint8_t pattern;
};

workload populate(v9_rig& rig, unsigned count)
{
    array_options options;
    options.index_cache_pages = paged_index::max_array_cache_pages;
    options.index_cache_id = id;
    options.journal_bytes = 16_MiB;
    auto a = rig.create(48, page, options);
    a->create_volume("v", 48);
    const auto arena = a->metadata_bytes();
    shora_fs fs(*a, "v", shora_fs::mode::format, count / 16 + 512, 3);
    const auto ino = fs.create("file").ino;
    fs.write(ino, 0, byte_buffer(1_MiB, 7));
    std::vector<unsigned> order(count - 1);
    std::iota(order.begin(), order.end(), 0U);
    std::mt19937 rng(7123); // NOLINT(bugprone-random-generator-seed) Replayable permutation.
    std::shuffle(order.begin(), order.end(), rng);
    const byte_buffer zeros(page);
    unsigned done = 0;
    std::uint64_t writes = 0;
    std::uint64_t pages = 0;
    rig.metadata.simulated.front()->observe_write = [&](std::uint64_t offset, std::size_t n)
    {
        if (offset >= arena)
        {
            ++writes;
            pages += n / page;
        }
    };
    for (auto i : order)
    {
        fs.write(ino, first + 2 * page * i, zeros);
        if (++done % 4096 == 0)
        {
            fs.sync();
            rig.metadata.scheduler->trace.clear();
            if (done % 131072 == 0)
            {
                std::cout << "  inserted " << done << '\n' << std::flush;
            }
        }
    }
    fs.sync();
    a->checkpoint();
    rig.metadata.simulated.front()->observe_write = {};
    std::cout << "  fs checkpoint writes " << writes << " pages " << pages << '\n';
    check(fs.extent_count(ino) == count, "fragmented open fixture");
    return {arena, count, 1_MiB + (count - 1) * page, 7};
}

// Use the same append and random overwrite pattern as the index cache
// benchmark. Sparse members elide zeroes after normal publication.
workload overwrites(v9_rig& rig)
{
    constexpr auto size = 32_GiB;
    array_options options;
    options.index_cache_id = id;
    options.index_cache_pages = 16384;
    auto a = rig.create(130, 64_KiB, options);
    a->create_volume("v", 130);
    const auto arena = a->metadata_bytes();
    shora_fs fs(*a, "v", shora_fs::mode::format, 393216, 3);
    fs.enable_append_batching(true);
    const auto ino = fs.create("file").ino;
    const byte_buffer append(8_MiB);
    for (std::uint64_t pos = 0; pos < size; pos += append.size())
    {
        fs.write(ino, pos, append);
        if ((pos + append.size()) % 128_MiB == 0)
        {
            fs.sync();
            rig.metadata.scheduler->trace.clear();
        }
    }
    a->checkpoint();
    std::mt19937_64 rng(2026); // NOLINT(bugprone-random-generator-seed) Reproducible trace.
    const byte_buffer zero(page);
    for (unsigned n = 1; n <= 180000; ++n)
    {
        fs.write(ino, rng() % (size / page) * page, zero);
        if (n % 1024 == 0)
        {
            fs.sync();
            rig.metadata.scheduler->trace.clear();
        }
        if (n % 30000 == 0)
        {
            std::cout << "  overwritten " << n << '\n' << std::flush;
        }
    }
    fs.sync();
    a->checkpoint();
    return {arena, fs.extent_count(ino), size, 0};
}

// Reap in seeded order. Count one wait per group of submissions,
// plus every synchronous member call outside the queues.
void waves(const v9_rig& rig, const io::engine& engine, const char* phase)
{
    std::size_t calls = 0;
    std::size_t queued = 0;
    std::size_t waits = 0;
    std::size_t active = 0;
    std::size_t peak = 0;
    std::uint64_t last = 0;
    for (const auto& disk : rig.metadata.simulated)
    {
        calls += disk->reads;
    }
    for (const auto& e : engine.trace())
    {
        if (std::ranges::none_of(rig.metadata.devices, [&](const auto& d) { return d.get() == e.device; }))
        {
            continue;
        }
        check(e.op == io::opcode::read, "metadata write during open");
        if (e.completion)
        {
            check(active, "unexpected metadata completion");
            --active;
            continue;
        }
        check(!active || last < e.offset, "unsorted metadata batch");
        last = e.offset;
        waits += !active;
        peak = std::max(peak, ++active);
        ++queued;
    }
    check(!active && peak > 1 && peak <= 32 && queued <= calls, "unbounded or serial metadata queue");
    std::cout << "  " << phase << " queued " << queued << " waits " << waits << " direct " << calls - queued << " peak "
              << peak << '\n'
              << std::flush;
}

void reordered(v9_rig& rig, std::uint8_t pattern)
{
    rig.restart();
    array_options options;
    options.io = std::make_shared<io::engine>(io::backend::simulated, 71);
    auto array = rig.open(false, options);
    std::cout << "  fs pages " << array->index_stats(id).used_pages << " checksum pages "
              << array->checksum_stats()->used_pages << '\n';
    waves(rig, *options.io, "native");
    shora_fs fs(*array, "v", shora_fs::mode::read_only);
    waves(rig, *options.io, "read-only total");
    check(!data_reads(rig), "queued mount read data");
    check(fs.read(2, 64_KiB, page) == byte_buffer(page, pattern), "reordered verification");
    check(data_reads(rig) && fs.tree_stats().payload_read, "missing demand verification");
}

void replay(v9_rig rig)
{
    const byte_buffer changed(page, 73);
    {
        auto array = rig.open();
        shora_fs fs(*array, "v", shora_fs::mode::mount);
        fs.write(2, first, changed);
        fs.create("late");
        fs.sync();
    }
    rig.restart({0});
    array_options options;
    options.index_cache_pages = 1;
    options.index_cache_id = id;
    auto array = rig.open(false, options);
    shora_fs fs(*array, "v", shora_fs::mode::read_only);
    check(fs.lookup("late") && fs.read(2, first, page) == changed, "scan hid journal replay");
    check(array->index_stats(id).cached_pages <= 1 && array->checksum_stats()->cached_pages <= 1, "opened cache limit");
}

// Damage a required leaf after native assembly. A failed speculative
// read must leave the ordinary demand path and its error intact.
void late_damage(v9_rig rig, std::uint64_t arena)
{
    array_options options;
    options.index_cache_pages = 1;
    options.index_cache_id = id;
    auto array = rig.open(false, options);
    const auto part = array->index_get(id, 0).value();
    check(array->index_get(id, 4096).has_value(), "evict inode leaf");
    for (auto& member : rig.metadata.media)
    {
        bool found = false;
        for (const auto& [slot, bytes] : member->pages)
        {
            if (slot * page >= arena && !std::ranges::search(*bytes, part).empty())
            {
                member->corrupt(slot * page + page - 1);
                found = true;
            }
        }
        check(found, "missing cold inode leaf");
    }
    bool unavailable = false;
    try
    {
        shora_fs fs(*array, "v", shora_fs::mode::read_only);
    }
    catch (const error& e)
    {
        unavailable = e.code == errc::unavailable;
    }
    check(unavailable, "lost inode replicas must fail open as unavailable");
}

template <class F>
void unavailable(F&& operation)
{
    try
    {
        operation();
    }
    catch (const error& e)
    {
        check(e.code == errc::unavailable, "wrong error for lost RAID10 copies");
        return;
    }
    check(false, "accepted lost RAID10 copies");
}

// Put a distinctive last page on a sealed stripe. A migrated mapping
// has only a whole-run CRC, so even a read of byte zero needs that page.
void demand_reads(unsigned format)
{
    v9_rig rig({raid_layout::raid10, 4}, 12, 128_MiB, {4096, 1024, 1024, 0, 0});
    byte_buffer data(128_KiB, 37);
    data.back() = 94;
    {
        auto a = rig.create(8, page);
        a->create_volume("v", 8);
        shora_fs fs(*a, "v", mode::format, 384, format);
        fs.write(fs.create("file").ino, 0, data);
        if (format == 2)
        {
            fs.upgrade_format(1, 1);
        }
        fs.sync();
        a->checkpoint();
        check(fs.extent_count(2) == 1, "single extent for demand verification");
    }
    std::vector<std::pair<std::size_t, std::uint64_t>> copies;
    for (std::size_t i = 0; i < rig.media.size(); ++i)
    {
        for (const auto& [slot, bytes] : rig.media[i]->pages)
        {
            if (std::ranges::equal(*bytes, std::span(data).last(page)))
            {
                copies.emplace_back(i, slot * page);
            }
        }
    }
    check(copies.size() == 2, "missing RAID10 replicas");
    std::uint64_t reconstructed = 0;
    v9_rig bad(rig);
    for (const auto& [i, offset] : copies)
    {
        bad.media[i]->corrupt(offset);
        v9_rig single(rig);
        single.media[i]->corrupt(offset);
        auto a = single.open(false);
        shora_fs fs(*a, "v", mode::read_only);
        check(!data_reads(single) && fs.read(2, 0, data.size()) == data, "failed to recover a damaged copy");
        reconstructed += a->read_stats().degraded;
        check(!single.metadata.scheduler->events, "read-only reconstruction wrote media");
    }
    check(reconstructed, "did not exercise reconstruction");
    for (bool bounded : {false, true})
    {
        if (bounded && format == 4)
        {
            continue;
        }
        const auto mount = bounded ? mode::bounded_read_only : mode::read_only;
        const auto verify = bounded ? mode::bounded_check : mode::check;
        rig.restart();
        {
            auto a = rig.open(false);
            shora_fs fs(*a, "v", verify);
            check(data_reads(rig) && fs.tree_stats().payload_read == data.size(), "short full check");
        }
        rig.restart();
        {
            auto a = rig.open(false);
            shora_fs fs(*a, "v", mount);
            check(!data_reads(rig) && !fs.writable() && fs.lookup("file").value().ino == 2, "read during mount");
            check(fs.read(2, 0, 1) == byte_buffer(1, 37), "first byte");
            check(fs.tree_stats().payload_read == (format == 2 ? data.size() : 64_KiB), "wrong checksum interval");
        }
        bad.restart();
        {
            auto a = bad.open(false);
            shora_fs fs(*a, "v", mount);
            check(!data_reads(bad), "mount read damaged extent");
            if (!bounded)
            {
                fs.configure_cache(128_KiB);
            }
            if (format != 2)
            {
                check(fs.read(2, 0, 1) == byte_buffer(1, 37), "unrelated interval unavailable");
            }
            unavailable([&] { fs.read(2, format == 2 ? 0 : data.size() - 1, 1); });
        }
        bad.restart();
        auto a = bad.open(false);
        unavailable([&] { shora_fs fs(*a, "v", verify); });
        const auto report = shora_fs::fsck(*a, "v");
        check(!report.complete && !report.findings.empty(), "fsck missed lost file data");
    }
}

// fsck reads across the dead blocks between two live extents. Losing
// both copies of a dead block must not condemn the live neighbours.
void dead_gap()
{
    v9_rig rig({raid_layout::raid10, 4}, 12, 128_MiB, {4096, 1024, 1024, 0, 0});
    const byte_buffer dead(64_KiB, 94);
    {
        auto a = rig.create(8, page);
        a->create_volume("v", 8);
        shora_fs fs(*a, "v", mode::format, 384, 3);
        const auto ino = fs.create("file").ino;
        byte_buffer data(512_KiB, 37);
        std::ranges::copy(dead, data.begin() + 192_KiB);
        fs.write(ino, 0, data);
        fs.sync();
        fs.write(ino, 192_KiB, byte_buffer(64_KiB, 11));
        fs.sync();
        a->checkpoint();
        check(fs.extent_count(ino) == 3, "overwrite did not split the extent");
    }
    std::vector<std::pair<std::size_t, std::uint64_t>> copies;
    for (std::size_t i = 0; i < rig.media.size(); ++i)
    {
        for (const auto& [slot, bytes] : rig.media[i]->pages)
        {
            if (std::ranges::equal(*bytes, std::span(dead).first(page)))
            {
                copies.emplace_back(i, slot * page);
            }
        }
    }
    check(copies.size() == 32, "missing copies of the dead blocks");
    for (const auto& [i, offset] : copies)
    {
        rig.media[i]->corrupt(offset);
    }
    rig.restart();
    auto a = rig.open(false);
    const auto report = shora_fs::fsck(*a, "v");
    check(report.clean() && report.extents == 3 && report.data_bytes == 512_KiB, "dead block condemned live data");
}

} // namespace

void shorafs_open_tests()
{
    const bool random = std::getenv("SHORA_OVERWRITES") != nullptr;
    v9_rig rig = random ? v9_rig({raid_layout::raid10, 4})
                        : v9_rig({raid_layout::raid10, 4}, 52, 1_GiB, {4096, 16384, 16384, 0, 0});
    const auto [arena, count, allocated, pattern] =
        random ? overwrites(rig) : populate(rig, std::getenv("SHORA_MILLION") ? 1000000 : 16384);
    std::cout << "  extents " << count << '\n' << std::flush;
    reordered(rig, pattern);
    counts ordinary;
    ordinary.arena = arena;
    trace(rig, ordinary);
    std::size_t total = 0;
    {
        auto array = rig.open(false);
        ordinary.print("native", rig);
        shora_fs fs(*array, "v", shora_fs::mode::read_only);
        total = ordinary.print("read-only total", rig);
        const auto stats = fs.tree_stats();
        check(stats.nodes_read == count && stats.proofs_read && !stats.payload_read, "mount skipped tree validation");
        check(!fs.writable() && !data_reads(rig) && !rig.metadata.scheduler->events, "read-only mount touched data");
    }
    counts checked;
    checked.arena = arena;
    trace(rig, checked);
    {
        auto array = rig.open(false);
        shora_fs fs(*array, "v", shora_fs::mode::check);
        const auto calls = checked.print("check", rig);
        const auto stats = fs.tree_stats();
        check(
            stats.nodes_read == count && stats.proofs_read && stats.payload_read == allocated && data_reads(rig),
            "incomplete extent, proof or data check"
        );
        check(calls < count / 10 && checked.index_peak > 1, "serial filesystem check");
        check(rig.metadata.scheduler->events == 0, "read-only open wrote media");
    }
    rig.restart();
    if (count == 16384)
    {
        counts offline;
        offline.arena = arena;
        trace(rig, offline);
        {
            auto array = rig.open(false);
            offline.runs.fill(0);
            offline.index_peak = 0;
            check(array->scrub_media().clean(), "fragmented replica and shard scrub");
            check(
                offline.index_peak > 1 && std::ranges::all_of(offline.runs, [](auto n) { return n; }),
                "replica scrub did not overlap member runs"
            );
            const auto report = shora_fs::fsck(*array, "v");
            check(report.clean() && report.extents == count && report.data_bytes == allocated, "incomplete fsck scan");
            check(
                offline.print("scrub and fsck", rig) < count / 10 && data_reads(rig) < count / 10,
                "fragmented fsck returned to per-page I/O"
            );
            check(!rig.metadata.scheduler->events, "offline verification wrote media");
        }
        rig.restart();
        late_damage(rig, arena);
        dead_gap();
        replay(rig);
        for (unsigned format : {2U, 3U, 4U})
        {
            demand_reads(format);
        }
    }
    if (!per_request_durability)
    {
        write_log::devices logs{};
        for (unsigned i = 0; i < 2; ++i)
        {
            logs[i] = std::make_shared<memory_device>(
                std::make_shared<media_image>("log" + std::to_string(i), 1_MiB),
                rig.metadata.scheduler
            );
        }
        write_log_fence::bind({rig.metadata.devices, rig.devices}, "v", logs);
        counts logged;
        logged.arena = arena;
        trace(rig, logged);
        logged_session session({rig.metadata.devices, rig.devices}, "v", logs, logged_session::mode::read_only);
        const auto reads = logged.print("logged", rig);
        check(session.stat(2)->allocated == allocated && !rig.metadata.scheduler->events, "changed logged base");
        check(reads < count / 10 && logged.index_peak > 1, "serial logged mount");
    }
    check(total < count / 10 && ordinary.index_peak > 1, "serial filesystem mount");
}
} // namespace tau::shora::test
