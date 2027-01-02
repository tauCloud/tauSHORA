// Stage 1 only. Counts are storage_device calls. Include periodic release
// in elapsed and process CPU time, but time each append + commit separately.
#include <tau/shora/meta/write_log.hpp>
#include "../tests/support/fixtures.hpp"

#include <chrono>
#include <ctime>
#include <iomanip>

using namespace tau::shora;

namespace
{
namespace wl = write_log;
using timer = std::chrono::steady_clock;

struct counts
{
    std::size_t reads = 0, writes = 0, flushes = 0, fua = 0;
    std::uint64_t body_bytes = 0, head_bytes = 0;
};

struct counted_device final : storage_device
{
    std::shared_ptr<storage_device> device;
    mutable counts calls;
    bool independent = false;

    const std::string& identity() const override
    {
        return device->identity();
    }

    std::uint64_t size() const override
    {
        return device->size();
    }

    bool independent_member_io() const override
    {
        return independent;
    }

    byte_buffer read(std::uint64_t offset, std::size_t length) const override
    {
        ++calls.reads;
        return device->read(offset, length);
    }

    void write(std::uint64_t offset, std::span<const std::uint8_t> data) override
    {
        ++calls.writes;
        calls.body_bytes += data.size();
        device->write(offset, data);
    }

    void flush() override
    {
        ++calls.flushes;
        device->flush();
    }

    void write_fua(std::uint64_t offset, std::span<const std::uint8_t> data) override
    {
        ++calls.fua;
        // A one-range body uses FUA too. Classify by position so
        // ring traffic includes isolated synchronous writes.
        if (offset < 2 * wl::block_bytes)
        {
            calls.head_bytes += data.size();
        }
        else
        {
            calls.body_bytes += data.size();
        }
        device->write_fua(offset, data);
    }
};

double cpu_us()
{
    timespec t{};
    require(::clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t) == 0, errc::io, "process CPU clock");
    return static_cast<double>(t.tv_sec) * 1e6 + static_cast<double>(t.tv_nsec) / 1e3;
}

void run(
    std::uint32_t log_block,
    std::uint32_t legs,
    unsigned pages,
    unsigned depth,
    unsigned commits,
    bool independent,
    bool files
)
{
    wl::binding config{
        .array = {1},
        .filesystem = {2},
        .log_set = {3},
        .epoch = {4},
        .geometry = {5},
        .volume = "bench",
        .segments = 5,
        .legs = legs,
        .roster = {},
        .alignment = log_block
    };
    auto capacity = 2 * wl::block_bytes + config.segments * config.segment_bytes;
    std::optional<test::temp_directory> dir;
    if (files)
    {
        dir.emplace();
    }
    auto scheduler = std::make_shared<simulation_scheduler>();
    wl::devices media;
    std::array<std::shared_ptr<counted_device>, 2> counted;
    for (unsigned leg = 0; leg < legs; ++leg)
    {
        auto name = "log-" + std::to_string(leg);
        auto counter = std::make_shared<counted_device>();
        if (files)
        {
            counter->device = file_device::create((dir->path / name).string(), capacity);
        }
        else
        {
            // Separate schedulers have no common operation order or lock.
            auto image = std::make_shared<media_image>(name, capacity);
            counter->device = std::make_shared<memory_device>(
                image,
                independent ? std::make_shared<simulation_scheduler>() : scheduler
            );
            counter->independent = independent;
        }
        config.roster[leg] = {{static_cast<std::uint8_t>(6 + leg)}, counter->identity()};
        media[leg] = counted[leg] = counter;
    }
    byte_buffer data(pages * wl::block_bytes, 0x5a);
    // A separate metadata item and page image for each small mutation.
    byte_buffer metadata(128, 0x17);
    std::vector<wl::item> items{{wl::item_type::metadata, metadata}};
    for (unsigned i = 0; i < pages; ++i)
    {
        auto offset = i * wl::block_bytes;
        items.push_back({wl::item_type::page, std::span(data).subspan(offset, wl::block_bytes), 1, offset});
    }
    wl::format(config, media);
    wl::writer log(config, media);
    auto commit = [&]
    {
        auto lsn = log.durable().committed.lsn + 1;
        for (unsigned i = 0; i < depth; ++i)
        {
            for (auto& item : std::span(items).subspan(1))
            {
                item.user_lsn = lsn;
            }
            data[0] = static_cast<std::uint8_t>(lsn++);
            log.append(wl::operation::write, items);
        }
        return log.commit();
    };
    for (unsigned i = 0; i < 20; ++i)
    {
        commit();
    }
    log.release(log.durable().committed);
    for (unsigned leg = 0; leg < legs; ++leg)
    {
        counted[leg]->calls = {};
    }
    std::vector<double> samples(commits);
    auto cpu = cpu_us();
    auto start = timer::now();
    for (unsigned i = 0; i < commits; ++i)
    {
        auto begin = timer::now();
        auto point = commit();
        samples[i] = std::chrono::duration<double, std::micro>(timer::now() - begin).count();
        if ((i + 1) % 20 == 0)
        {
            log.release(point);
        }
    }
    auto seconds = std::chrono::duration<double>(timer::now() - start).count();
    cpu = (cpu_us() - cpu) / commits;
    std::ranges::sort(samples);
    auto percentile = [&](unsigned p) { return samples[(commits * p + 99) / 100 - 1]; };
    const auto payload = data.size() * depth * static_cast<double>(commits);
    auto rate = payload / 1_MiB / seconds;
    for (unsigned leg = 0; leg < legs; ++leg)
    {
        auto c = counted[leg]->calls;
        double n = commits;
        std::cout
            << (files         ? "file"
                : independent ? "ram-independent"
                              : "ram")
            << ',' << log_block << ',' << legs << ',' << pages << ',' << depth << ',' << commits << ',' << cpu << ','
            << percentile(50) << ',' << percentile(95) << ',' << percentile(99) << ',' << rate << ',' << leg << ','
            << c.reads / n << ',' << c.writes / n << ',' << c.flushes / n << ',' << c.fua / n << ','
            << static_cast<double>(c.body_bytes) / payload << ','
            << static_cast<double>(c.body_bytes + c.head_bytes) / payload << '\n';
    }
}
} // namespace

int main(int argc, char** argv)
{
    try
    {
        bool files = argc == 2 && std::string_view(argv[1]) == "--file";
        require(argc == 1 || files, errc::invalid, "usage: shora_write_log [--file]");
        std::cout << std::fixed << std::setprecision(4)
                  << "device,log_block,legs,pages,depth,commits,cpu_us,p50_us,p95_us,p99_us,MiB_s,leg,reads,writes,"
                     "flushes,fua,"
                     "ring_bytes_per_byte,total_bytes_per_byte\n";
        for (auto [pages, depth] : {std::pair{1U, 1U}, {1U, 8U}, {1U, 32U}, {16U, 1U}, {256U, 1U}})
        {
            unsigned commits = files ? 100 : pages == 1 ? 20000 / depth : pages == 16 ? 4000 : 500;
            for (auto block : {512U, 4096U})
            {
                run(block, 1, pages, depth, commits, false, files);
                run(block, 2, pages, depth, commits, false, files);
                if (!files)
                {
                    run(block, 2, pages, depth, commits, true, false);
                }
            }
        }
    }
    catch (const std::exception& e)
    {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
