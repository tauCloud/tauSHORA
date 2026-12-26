#include "../tests/support/v9.hpp"

#include <iostream>
#include <random>

namespace
{
using namespace tau::shora;
using namespace tau::shora::test;

constexpr auto span_bytes = 32_GiB;
constexpr auto unit = 64_KiB;
constexpr auto block = 4_KiB;

void fill(v9_rig& rig)
{
    auto a = rig.create();
    a->create_volume("raw", span_bytes / 512_MiB);
    const auto lease = a->acquire_volume("raw");
    const byte_buffer zeros(1_MiB);
    for (std::uint64_t at = 0; at < span_bytes; at += zeros.size())
    {
        a->write_volume("raw", at / block, zeros, lease);
    }
    a->close();
}

struct counter
{
    std::uint64_t meta = 0, data = 0, meta_bytes = 0, data_bytes = 0;
    std::array<std::uint64_t, 4> heads{};

    explicit counter(const v9_rig& rig)
    {
        for (std::size_t i = 0; i < heads.size(); ++i)
        {
            meta += rig.metadata.simulated.at(i)->reads;
            meta_bytes += rig.metadata.simulated.at(i)->read_bytes;
            const auto& device = rig.simulated.at(i)->data;
            heads[i] = device.reads;
            data += device.reads;
            data_bytes += device.read_bytes;
        }
    }
};

paged_index::statistics stats(const stripe_array& array)
{
    const auto value = array.checksum_stats();
    if (!value)
    {
        throw error(errc::unavailable, "missing checksum statistics");
    }
    return *value;
}

void trace(
    const v9_rig& rig,
    stripe_array& array,
    unsigned pages,
    unsigned batch,
    unsigned count,
    std::mt19937& rng,
    bool hints
)
{
    const auto first = stats(array);
    const auto prefetch = array.read_stats().prefetched;
    const counter before(rig);
    const byte_buffer blank(block);
    std::uint64_t collisions = 0;
    std::uint64_t critical = 0;
    std::uint64_t balanced = 0;
    for (unsigned i = 0; i < count; i += batch)
    {
        auto next = [&] { return rng() % (span_bytes / block); };
        if (batch == 1)
        {
            require(array.read_volume("raw", next(), 1) == blank, errc::corrupt, "bad single read");
            continue;
        }
        // Like native_backend::batch, resolve all checksums on the owner first.
        // Run immutable data callbacks in submission order for deterministic LRU counts.
        const counter start(rig);
        stripe_read_batch plan;
        std::vector<std::function<byte_buffer()>> reads;
        for (unsigned j = 0; j < batch; ++j)
        {
            auto read = array.prepare_stripe_read("raw", next(), 1, hints ? &plan : nullptr);
            require(static_cast<bool>(read), errc::unavailable, "missing batch callback");
            reads.push_back(std::move(read));
        }
        const counter ready(rig);
        require(ready.data == start.data, errc::corrupt, "unexpected data I/O in preparation");
        for (auto& read : reads)
        {
            require(read() == blank, errc::corrupt, "bad prepared read");
        }
        const counter done(rig);
        require(done.meta == ready.meta, errc::corrupt, "unexpected metadata I/O after preparation");
        auto load = [&](unsigned slot) { return done.heads[slot] - start.heads[slot]; };
        // Members 0+2 and 1+3 mirror each other. Model the best count-only
        // distribution after cache hits are known, without changing placement.
        const auto peak = std::max({load(0), load(1), load(2), load(3)});
        const auto floor = (std::max(load(0) + load(2), load(1) + load(3)) + 1) / 2;
        collisions += peak > floor;
        critical += peak;
        balanced += floor;
    }
    const auto last = stats(array);
    const counter after(rig);
    const auto meta = after.meta - before.meta;
    const auto data = after.data - before.data;
    const auto ahead = array.read_stats().prefetched - prefetch;
    require(
        last.reads - first.reads == meta && after.meta_bytes - before.meta_bytes == meta * block,
        errc::corrupt,
        "unexpected metadata reads"
    );
    require(after.data_bytes - before.data_bytes == data * unit && !ahead, errc::corrupt, "unexpected data reads");
    require(pages < last.used_pages ? meta > 0 : meta == 0, errc::corrupt, "unexpected checksum cache behavior");
    std::cout << (hints ? "batch" : "parity") << ',' << pages << ',' << last.used_pages << ',' << last.cached_pages
              << ',' << batch << ',' << count << ',' << meta << ',' << data << ',' << ahead;
    for (std::size_t i = 0; i < after.heads.size(); ++i)
    {
        std::cout << ',' << after.heads[i] - before.heads[i];
    }
    std::cout << ',' << collisions << ',' << critical << ',' << balanced << '\n';
}

void run()
{
    v9_rig rig({raid_layout::raid10, 4});
    fill(rig);
    std::cout
        << std::unitbuf
        << "policy,pages,used,cached,batch,requests,cmr_4k,data_64k,prefetched,data_0,data_1,data_2,data_3,imbalanced_"
           "batches,sum_peak,sum_floor\n";
    for (bool hints : {false, true})
    {
        for (auto pages : {64U, 4096U, 8192U, 65536U})
        {
            rig.restart();
            for (auto& dev : rig.devices)
            {
                auto counts = std::make_shared<native_io_counts>();
                counts->subrange_reads = true;
                dev = std::make_shared<counted_zoned_device>(dev, counts);
            }
            array_options options;
            options.index_cache_pages = pages;
            options.stripe_cache_bytes = 1024_MiB;
            options.read_inflight_bytes = 256_MiB;
            options.readahead_window = 8_MiB;
            auto a = rig.open(true, options);
            std::mt19937 rng(47011); // NOLINT(bugprone-random-generator-seed) Reproducible trace.
            trace(rig, *a, pages, 1, 7500, rng, hints);
            trace(rig, *a, pages, 8, 20552, rng, hints);
            a->close();
        }
    }
}
} // namespace

int main()
{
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
