// Reproduce the writable mount's guard and read path. Count submissions
// before completions, separately from synchronous index reads.
#include <tau/shora/fs/shora_fs.hpp>
#include <tau/shora/io/engine.hpp>
#include "../support/cases.hpp"
#include "../support/v9.hpp"

#include <future>
#include <iostream>
#include <latch>
#include <numeric>

namespace tau::shora::test
{
namespace
{
constexpr auto unit = 64_KiB, page = 4_KiB, length = 64_MiB;
constexpr unsigned clients = 32;

void label(byte_buffer& bytes, std::size_t offset)
{
    for (std::size_t i = 0; i < bytes.size(); i += page)
    {
        bytes[i] = static_cast<std::uint8_t>((offset + i) / page);
        bytes[i + 1] = static_cast<std::uint8_t>((offset + i) / 1_MiB);
    }
}

v9_rig seed(unsigned version)
{
    v9_rig rig({raid_layout::raid10, 4}, 12, 32_MiB);
    auto array = rig.create(8, unit);
    array->create_volume("files", 8);
    shora_fs fs(*array, "files", shora_fs::mode::format, 512, version);
    const auto ino = fs.create("large").ino;
    byte_buffer data(1_MiB);
    for (std::size_t pos = 0; pos < length; pos += data.size())
    {
        label(data, pos);
        fs.write(ino, pos, data);
    }
    fs.sync();
    array->close();
    return rig;
}

struct lane
{
    std::shared_ptr<native_io_counts> counts = std::make_shared<native_io_counts>();
    std::map<std::size_t, unsigned> sizes;
    unsigned depth = 0, peak = 0;
};

enum class workload
{
    scan,
    random,
    adjacent,
    small_index
};

void read_pass(const v9_rig& image, bool staged, std::size_t size, workload kind, bool retain = true)
{
    const bool random = kind != workload::scan;
    const bool pairs = kind == workload::adjacent;
    v9_rig rig(image);
    std::array<lane, 4> lanes;
    for (unsigned m = 0; m < 4; ++m)
    {
        rig.devices[m] = std::make_shared<counted_zoned_device>(rig.devices[m], lanes[m].counts);
    }
    const auto scratch = [](const char* id)
    {
        return std::make_shared<v9_device>(
            std::make_shared<v9_media>(id, 1_MiB),
            std::make_shared<simulation_scheduler>()
        );
    };
    array_options options;
    options.retain_single_shards = retain;
    if (kind == workload::small_index)
    {
        options.index_cache_id = "fs/files";
        options.index_cache_pages = 4;
    }
    options.io = std::make_shared<io::engine>(io::backend::simulated, 620);
    if (staged)
    {
        options.stripe_stage = scratch("stripe");
    }
    auto array = rig.open(true, options);
    shora_fs fs(*array, "files", shora_fs::mode::mount);
    if (staged)
    {
        fs.enable_staging(scratch("file"));
    }
    const auto ino = fs.lookup("large").value().ino;
    const auto first = options.io->trace().size();
    const auto before = array->read_stats();
    const auto prior = fs.tree_stats();
    const auto events = rig.metadata.scheduler->events;
    for (unsigned m = 0; m < 4; ++m)
    {
        auto& c = *lanes[m].counts;
        c.read = c.reads = 0;
        c.trace_read = [&, m](auto, std::size_t n) { ++lanes[m].sizes[n]; };
        auto& meta = *rig.metadata.simulated[m];
        meta.reads = meta.read_bytes = 0;
    }

    byte_buffer expected(size);
    std::size_t useful = 0;
    auto read = [&](std::size_t at)
    {
        label(expected, at);
        check(fs.read(ino, at, size) == expected, "incorrect read");
        fs.touch_access(ino);
        useful += size;
    };
    if (random)
    {
        std::array<std::size_t, length / unit> order{};
        std::iota(order.begin(), order.end(), std::size_t{0});
        std::mt19937 rng(620); // NOLINT(bugprone-random-generator-seed) Fixed addresses.
        std::shuffle(order.begin(), order.end(), rng);
        // Clients wait on the same guard as the default callbacks. Assign
        // positions in acquisition order so scheduling cannot change the trace.
        std::mutex owner;
        unsigned next = 0;
        std::latch ready(clients);
        std::array<std::future<void>, clients> pending;
        std::unique_lock guard(owner);
        for (auto& request : pending)
        {
            request = std::async(
                std::launch::async,
                [&]
                {
                    ready.count_down();
                    const std::scoped_lock lock(owner);
                    const auto i = next++;
                    read(order[pairs ? i / 2 : i] * unit + i % 16 * page);
                }
            );
        }
        ready.wait();
        guard.unlock();
        for (auto& request : pending)
        {
            request.get();
        }
    }
    else
    {
        for (std::size_t pos = 0; pos < length; pos += size)
        {
            read(pos);
        }
    }

    const auto trace = options.io->trace();
    unsigned active = 0;
    unsigned peak = 0;
    for (const auto& e : std::span(trace).subspan(first))
    {
        check(e.op == io::opcode::read, "unexpected read path mutation");
        for (unsigned m = 0; m < 4; ++m)
        {
            if (e.device == rig.devices[m].get())
            {
                auto& l = lanes[m];
                if (e.completion)
                {
                    check(l.depth > 0, "completion before submission");
                    --l.depth;
                    --active;
                }
                else
                {
                    l.peak = std::max(l.peak, ++l.depth);
                    peak = std::max(peak, ++active);
                }
            }
        }
    }
    check(events == rig.metadata.scheduler->events, "read issued persistent I/O");
    std::cout << "  format " << fs.format_version() << " index pages " << options.index_cache_pages << " retain "
              << retain
              << (pairs    ? " pairs "
                  : random ? " random "
                           : " sequential ")
              << size / 1_KiB << " KiB, useful " << useful / 1_KiB << " KiB, checked "
              << (fs.tree_stats().payload_read - prior.payload_read) / 1_KiB << " KiB, peak " << peak << '\n';
    std::size_t calls = 0;
    std::size_t bytes = 0;
    std::size_t metadata = 0;
    for (unsigned i = 0; i < 4; ++i)
    {
        const auto& l = lanes[i];
        const auto& meta = *rig.metadata.simulated[i];
        metadata += meta.reads;
        calls += l.counts->reads;
        bytes += l.counts->read;
        std::cout << "    " << i << " peak " << l.peak << " metadata calls/bytes " << meta.reads << '/'
                  << meta.read_bytes << " data calls/bytes " << l.counts->reads << '/' << l.counts->read
                  << " sizes (KiB)";
        for (auto [n, count] : l.sizes)
        {
            std::cout << ' ' << count << 'x' << n / 1_KiB;
        }
        std::cout << '\n';
    }
    check(!active && array->read_stats().member_reads - before.member_reads == calls, "unaccounted reads");
    check((metadata != 0) == (kind == workload::small_index), "unexpected index I/O");
    check(array->read_stats().cached_bytes <= options.stripe_cache_bytes, "exceeded native cache budget");
    if (random)
    {
        check(peak == 1 && useful == clients * page && bytes == calls * unit, "unexpected point reads");
        check(calls == (pairs && retain ? clients / 2 : clients), "wrong number of point reads");
    }
    else
    {
        check(bytes == useful, "sequential scan reread a shard");
        check(peak >= 4 && calls < 100, "mirror stream lost the large refills");
        for (const auto& l : lanes)
        {
            check(l.counts->read >= length / 8, "idle mirror");
        }
    }
}

} // namespace

void shorafs_stage_reads()
{
    if constexpr (!per_request_durability)
    {
        for (unsigned version : {3U, 4U})
        {
            const auto image = seed(version);
            for (auto size : {1_MiB, 128_KiB, page})
            {
                read_pass(image, version == 3, size, workload::scan);
            }
            read_pass(image, version == 3, page, workload::random);
            read_pass(image, version == 3, page, workload::adjacent, false);
            read_pass(image, version == 3, page, workload::adjacent);
            read_pass(image, version == 3, page, workload::small_index);
        }
    }
}
} // namespace tau::shora::test
