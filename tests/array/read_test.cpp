// RFC 0023 S1-15: the read path. Read oracles under member loss and CRC-caught corruption for every
// redundant layout, the stripe cache's invalidation and bounds, read-ahead, the RAID10 copy choice, and reads
// racing a reset, staging, a FLUSH and a replacement while they hold no lock across their member I/O.
#include <tau/shora/io/engine.hpp>
#include "../support/cases.hpp"
#include "../support/v9.hpp"

#include <array>
#include <chrono>
#include <condition_variable>
#include <thread>

namespace tau::shora::test
{
namespace
{
using namespace std::chrono_literals;

byte_buffer pattern(std::size_t bytes, std::uint8_t seed)
{
    byte_buffer out(bytes);
    for (std::size_t i = 0; i < bytes; ++i)
    {
        out[i] = static_cast<std::uint8_t>(i * 7 + std::size_t{seed} * 29 + (i >> 9));
    }
    return out;
}

byte_buffer joined(byte_buffer a, const byte_buffer& b)
{
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

// 2 MiB member zones without device zone limits.
native_rig large_rig(raid_config config, std::uint32_t zones = 6)
{
    native_rig rig(config);
    for (std::uint32_t i = 0; i < config.members; ++i)
    {
        rig.media[i] = std::make_shared<zoned_media_image>(
            "disk-" + std::to_string(i),
            physical_geometry{512, 4096, 4096, 0, 0},
            zones
        );
    }
    rig.restart();
    return rig;
}

// The first thread that reaches the armed test-hook point waits there until released.
class hold
{
public:
    void arm(const char* point)
    {
        const std::scoped_lock lock(mutex_);
        point_ = point;
        armed_ = true;
        reached_ = released_ = false;
    }

    bool operator()(const char* point, std::uint64_t)
    {
        std::unique_lock lock(mutex_);
        if (!armed_ || std::string_view(point) != point_)
        {
            return false;
        }
        armed_ = false;
        reached_ = true;
        cv_.notify_all();
        cv_.wait(lock, [&] { return released_; });
        return false;
    }

    void wait_reached()
    {
        std::unique_lock lock(mutex_);
        check(cv_.wait_for(lock, 30s, [&] { return reached_; }), "the held thread reaches its point");
    }

    void release()
    {
        const std::scoped_lock lock(mutex_);
        released_ = true;
        cv_.notify_all();
    }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    const char* point_ = "";
    bool armed_ = false, reached_ = false, released_ = false;
};

// A job drains requests (an exclusive section): it waits for a read held after its snapshot, which still
// returns `expected`.
template <class F>
void job_waits_for_read(const stripe_array& a, hold& h, std::uint64_t lba, const byte_buffer& expected, F job)
{
    byte_buffer seen;
    std::atomic<bool> done{false};
    h.arm("read.issued");
    std::thread reader([&] { seen = a.read(lba, static_cast<std::uint32_t>(expected.size() / 512)); });
    h.wait_reached();
    std::thread runner(
        [&]
        {
            job();
            done = true;
        }
    );
    std::this_thread::sleep_for(50ms);
    const bool waited = !done;
    h.release();
    reader.join();
    runner.join();
    check(waited, "a job waits for the read in flight");
    check(seen == expected, "a read racing a job returns its bytes");
}

array_options hooked(hold& h)
{
    array_options options;
    options.test_hook = [&h](const char* point, std::uint64_t value) { return h(point, value); };
    return options;
}

std::uint32_t blocks(std::size_t bytes)
{
    return static_cast<std::uint32_t>(bytes / 512);
}

// Flips a byte of member `member`'s shard of stripe `stripe` in the zone's band, on the durable image.
void damage(native_rig& rig, std::uint32_t band, std::uint32_t member, std::size_t stripe, std::size_t unit)
{
    rig.media[member]->data->bytes[std::size_t{band} * 4096 * 512 + stripe * unit + 9] ^= 0x40;
}
} // namespace

// Oracles: whatever the members lose or corrupt within the failure budget, a read returns the bytes written;
// RAID0 refuses. Without damage, partial reads match and sequential ones read ahead.
void native_read_oracles(unsigned layout)
{
    const std::array<raid_config, 5> configs{{
        {raid_layout::raid5, 4},
        {raid_layout::raid6, 5},
        {raid_layout::raid10, 4},
        {raid_layout::mirror, 2},
        {raid_layout::stripe, 4},
    }};
    const auto config = configs.at(layout);
    constexpr std::size_t unit = 1024;
    auto rig = large_rig(config);
    const auto stripe = config.data_members() * unit;
    const auto data = pattern(40 * stripe + 512, 3);
    std::uint32_t band = 0;
    {
        stripe_array a(rig.metadata.create(), rig.devices, 4, unit);
        a.append(0, data);
        a.flush();
        band = a.zone_bands()[0];
        check(a.read(0, blocks(data.size())) == data, "a whole-zone read returns what was written");
        std::mt19937_64 random(layout);
        for (int i = 0; i < 64; ++i)
        {
            const auto from = random() % (data.size() / 512) * 512;
            const auto count = std::min<std::size_t>(512 * (1 + random() % 9), data.size() - from);
            check(
                a.read(from / 512, blocks(count))
                    == byte_buffer(
                        data.begin() + static_cast<std::ptrdiff_t>(from),
                        data.begin() + static_cast<std::ptrdiff_t>(from + count)
                    ),
                "a partial read returns its slice"
            );
        }
        const auto before = a.read_stats();
        std::size_t reads = 0;
        for (std::size_t at = 0; at + 2048 <= data.size(); at += 2048, ++reads)
        {
            check(
                a.read(at / 512, 4)
                    == byte_buffer(
                        data.begin() + static_cast<std::ptrdiff_t>(at),
                        data.begin() + static_cast<std::ptrdiff_t>(at + 2048)
                    ),
                "a sequential read returns its slice"
            );
        }
        const auto after = a.read_stats();
        check(
            after.prefetched > before.prefetched && after.cache_hits > before.cache_hits
                && after.member_reads - before.member_reads < reads,
            "sequential reads are served by read-ahead"
        );
        check(after.cached_bytes <= 64_MiB && after.degraded == 0, "an intact zone reads without decoding");
        a.close();
    }
    // Corruption the CRC catches, on a fresh assembly (nothing cached): data shard 0 of stripe 6 on its
    // first copy and of stripe 5 on its second (RAID10's choice reads them first: by stripe parity).
    const auto second = config.layout == raid_layout::raid10 ? config.data_members() : 1U;
    damage(rig, band, 0, 6, unit);
    damage(rig, band, config.layout == raid_layout::stripe ? 1 : second, 5, unit);
    {
        stripe_array a(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
        if (config.layout == raid_layout::stripe)
        {
            rejects([&] { (void)a.read(0, blocks(data.size())); });
        }
        else
        {
            check(
                a.read(6 * stripe / 512, 1) == byte_buffer(data.begin() + 6 * stripe, data.begin() + 6 * stripe + 512),
                "a shard failing its CRC is decoded"
            );
            check(
                a.read(5 * stripe / 512, 1) == byte_buffer(data.begin() + 5 * stripe, data.begin() + 5 * stripe + 512),
                "a copy failing its CRC falls back"
            );
            check(a.read(0, blocks(data.size())) == data, "a whole-zone read survives corrupt shards");
            const auto decoded = config.layout == raid_layout::mirror ? 1U : 2U; // the mirror reads member 0 only
            check(a.read_stats().degraded >= decoded, "corrupt shards are decoded, never returned");
        }
    }
    damage(rig, band, 0, 6, unit);
    damage(rig, band, config.layout == raid_layout::stripe ? 1 : second, 5, unit);
    // Member loss: the failure budget's worth of members, data shards included.
    std::set<std::uint32_t> lost{0};
    if (config.parity() == 2)
    {
        lost.insert(1);
    }
    rig.restart(lost);
    if (config.layout == raid_layout::stripe)
    {
        rejects(
            [&]
            {
                const stripe_array a(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
                (void)a.read(0, blocks(data.size()));
            }
        );
        return;
    }
    {
        stripe_array a(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
        check(a.read(0, blocks(data.size())) == data, "a degraded read returns what was written");
        check(
            a.read(3, 5) == byte_buffer(data.begin() + 1536, data.begin() + 4096),
            "a degraded partial read returns its slice"
        );
        check(config.layout == raid_layout::raid10 || a.read_stats().degraded > 0, "lost data shards are decoded");
        check(config.layout != raid_layout::raid10 || a.read_stats().degraded == 0, "RAID10 reads the surviving copy");
    }
}

// No mirror run is involved. A pairwise permutation should form one
// forward RAID6 stream only with the explicit opt-in.
static void raid6_reordered_reads()
{
    constexpr auto request = 128_KiB;
    v9_rig rig({raid_layout::raid6, 4}, 12, 256_MiB, {4096, 2048, 2048, 4, 8});
    auto expected = pattern(16_MiB, 9);
    for (std::size_t i = 0; i < expected.size(); i += 64_KiB)
    {
        expected[i] = static_cast<std::uint8_t>(i / 64_KiB);
    }
    {
        auto array = rig.create(8);
        for (std::size_t at = 0; at < expected.size(); at += 1_MiB)
        {
            array->append(0, std::span(expected).subspan(at, 1_MiB));
        }
        array->close();
    }
    constexpr auto n = 16_MiB / request;
    const auto read = [&](stripe_array& a, std::size_t i)
    {
        const auto bytes = a.read(i * request / 4096, request / 4096);
        check(std::ranges::equal(bytes, std::span(expected).subspan(i * request, request)), "RAID6 ordered data");
    };
    for (bool join : {false, true})
    {
        array_options options;
        options.join_raid6_reads = join;
        for (bool reverse : {false, true})
        {
            rig.restart();
            auto a = rig.open(false, options);
            for (std::size_t i = 0; i < n; ++i)
            {
                read(*a, reverse ? n - 1 - i : (i ^ 1U));
            }
            const auto stats = a->read_stats();
            check((stats.prefetched > 0) == (join && !reverse), "only join forward RAID6 fragments on request");
            check(stats.cached_bytes <= options.stripe_cache_bytes, "RAID6 read-ahead budget");
            for (const auto& drive : rig.simulated)
            {
                check(drive->data.read_bytes <= expected.size() / 2, "no duplicate RAID6 reads");
            }
        }
    }
    array_options joined;
    joined.join_raid6_reads = true;
    rig.restart();
    std::array<std::shared_ptr<native_io_counts>, 3> counters;
    for (unsigned i = 0; i < counters.size(); ++i)
    {
        counters[i] = std::make_shared<native_io_counts>();
        rig.devices[i] = std::make_shared<counted_zoned_device>(rig.devices[i], counters[i]);
    }
    {
        auto a = rig.open(false, joined);
        for (auto i : {1U, 0U, 3U, 2U, 5U})
        {
            read(*a, i);
        }
        // The actual gap-filling read still needs valid data, even if
        // lookahead succeeds beyond the already consumed fragment.
        for (const auto& counter : counters)
        {
            counter->bad_shard = true;
        }
        rejects([&] { read(*a, 4); });
        for (const auto& counter : counters)
        {
            counter->bad_shard = false;
        }
        for (std::size_t i = 4; i < n; ++i)
        {
            read(*a, i);
        }
    }
    rig.restart();
    auto limited = joined;
    limited.read_inflight_bytes = request;
    {
        auto a = rig.open(false, limited);
        for (std::size_t i = 0; i < 16; ++i)
        {
            read(*a, i ^ 1U);
        }
        const auto stats = a->read_stats();
        check(stats.prefetch_dropped && !stats.prefetched, "over-budget RAID6 lookahead drops only speculation");
    }
    rig.restart({0, 1});
    auto degraded = rig.open(false, joined);
    for (std::size_t i = 0; i < 8; ++i)
    {
        read(*degraded, i ^ 1U);
    }
    check(degraded->read_stats().degraded > 0, "RAID6 joined stream must reconstruct missing data");
}

// Concurrent requests may arrive out of order. RAID0 joins them into one
// forward stream, reads every shard once and never prefetches in reverse.
static void raid0_reordered_reads()
{
    constexpr auto unit = 32_KiB;
    constexpr auto stripe = 4 * unit;
    constexpr std::size_t n = 48;
    auto rig = large_rig({raid_layout::stripe, 4});
    auto data = pattern(n * stripe, 13);
    for (std::size_t i = 0; i < n; ++i)
    {
        data[i * stripe] = static_cast<std::uint8_t>(i);
    }
    {
        stripe_array a(rig.metadata.create(), rig.devices, 4, unit);
        for (std::size_t at = 0; at < data.size(); at += 8 * stripe)
        {
            a.append(0, std::span(data).subspan(at, 8 * stripe));
        }
        a.close();
    }
    for (std::size_t flip : {0U, 1U, 3U, 47U})
    {
        rig.restart();
        stripe_array a(checkpoint_store::assemble(rig.metadata.devices), rig.devices);
        for (std::size_t i = 0; i < n; ++i)
        {
            const auto at = flip == 47 ? n - 1 - i : i ^ flip;
            const auto bytes = a.read(blocks(at * stripe), blocks(stripe));
            check(std::ranges::equal(bytes, std::span(data).subspan(at * stripe, stripe)), "RAID0 reordered data");
        }
        const auto stats = a.read_stats();
        check((stats.prefetched != 0) == (flip != 47), "only forward RAID0 fragments read ahead");
        check(stats.cache_hits == stats.prefetched, "every prefetched RAID0 shard is used once");
        check(stats.member_reads <= (flip == 47 ? 4 * n : 3 * n), "joined RAID0 reads are merged");
    }
}

// The stripe cache: bounded, served only with the reading snapshot's generation, band and CRC, freed at a
// reset or band change, never holding staged bytes; read-ahead is dropped over its budget.
void native_read_cache()
{
    raid6_reordered_reads();
    raid0_reordered_reads();
    // The third 1 MiB demand and the first speculative stripes share a
    // member buffer. Damage in a speculative shard must neither fail this
    // demand nor put the bad bytes in the cache for a later demand.
    {
        constexpr auto bytes = 1_MiB;
        constexpr auto piece = 64_KiB;
        auto rig = large_rig({raid_layout::stripe, 4});
        stripe_array a(rig.metadata.create(), rig.devices, 4, piece);
        const auto chunk = pattern(bytes, 91);
        for (unsigned i = 0; i < 4; ++i)
        {
            a.append(0, chunk);
        }
        a.flush();
        const auto band = a.zone_bands()[0];
        damage(rig, band, 0, 12, piece);
        for (unsigned i = 0; i < 3; ++i)
        {
            check(
                a.read(std::uint64_t{i} * blocks(bytes), blocks(bytes)) == chunk,
                "verified demand survives a damaged future shard"
            );
        }
        check(a.read_stats().prefetched == 7, "the seven other speculative shards verify independently");
        rejects([&] { (void)a.read(3ULL * blocks(bytes), blocks(bytes)); });
        damage(rig, band, 0, 12, piece);
        check(a.read(3ULL * blocks(bytes), blocks(bytes)) == chunk, "repaired future shard reads successfully");
    }
    const raid_config config{raid_layout::raid5, 4};
    constexpr std::size_t unit = 1024;
    const auto stripe = 3 * unit;
    {
        auto rig = large_rig(config);
        stripe_array a(rig.metadata.create(), rig.devices, 4, unit);
        const auto first = pattern(20 * stripe + 512, 1);
        a.append(0, first);
        a.flush();
        check(a.read(1, 1) == byte_buffer(first.begin() + 512, first.begin() + 1024), "a partial read");
        check(a.read_stats().cached_bytes == unit, "a partial read keeps its verified shard");
        const auto hits = a.read_stats().cache_hits;
        check(a.read(0, 1) == byte_buffer(first.begin(), first.begin() + 512), "the rest of the shard is cached");
        check(a.read_stats().cache_hits == hits + 1, "a cached shard serves the rest of it");
        // Staging (S1-12b): the newest completed bytes come from RAM, whatever is cached.
        const auto more = pattern(2 * stripe + 512, 2);
        a.append(0, more);
        check(a.read(0, blocks(first.size() + more.size())) == joined(first, more), "reads see staged bytes");
        // Finish changes no sealed stripe.
        a.manage(0, zone_op::finish);
        check(a.read(0, blocks(first.size() + more.size())) == joined(first, more), "a finished zone reads the same");
        // A reset frees the zone's shards; the new generation never sees them.
        a.manage(0, zone_op::reset);
        check(a.read_stats().cached_bytes == 0, "a reset frees the zone's cached shards");
        const auto fresh = pattern(20 * stripe, 3);
        a.append(0, fresh);
        a.flush();
        check(
            a.read(1, 1) == byte_buffer(fresh.begin() + 512, fresh.begin() + 1024),
            "a reset zone reads its new bytes"
        );
        // A maintenance relocation moves bands: the moved zones' shards go.
        a.append(1, first);
        a.flush();
        (void)a.read(a.report_zones()[1].start + 1, 1);
        const auto bands = a.zone_bands();
        a.begin_maintenance(stripe_maintenance_kind::rebalance);
        for (int step = 0; !a.step_maintenance(); ++step)
        {
            check(step < 10000, "the relocation terminates");
        }
        check(
            a.zone_bands()[0] != bands[0] && a.zone_bands()[1] != bands[1],
            "a rebalance relocates every zone with stripes"
        );
        check(a.read_stats().cached_bytes == 0, "a relocated zone's shards are freed");
        check(a.read(0, blocks(fresh.size())) == fresh, "zone 0 reads back after the relocation");
        check(a.read(a.report_zones()[1].start, blocks(first.size())) == first, "zone 1 reads back after it");
    }
    {
        auto rig = large_rig(config);
        array_options options;
        options.stripe_cache_bytes = 4 * unit; // the bound, and read-ahead windows of at most 2 KiB
        options.read_inflight_bytes = 1;       // every read-ahead window is over budget
        stripe_array a(rig.metadata.create(), rig.devices, 4, unit, false, options);
        const auto data = pattern(40 * stripe, 4);
        a.append(0, data);
        a.flush();
        for (std::size_t at = 0; at + 512 <= data.size(); at += 512)
        {
            check(
                a.read(at / 512, 1)
                    == byte_buffer(
                        data.begin() + static_cast<std::ptrdiff_t>(at),
                        data.begin() + static_cast<std::ptrdiff_t>(at + 512)
                    ),
                "a bounded cache reads correctly"
            );
            check(a.read_stats().cached_bytes <= 4 * unit, "the stripe cache stays within its bound");
        }
        check(
            a.read_stats().prefetch_dropped > 0 && a.read_stats().prefetched == 0,
            "read-ahead over budget is dropped"
        );
    }
    // Eight interleaved sequential streams with the default ratios scaled down by 1024 (cache = 8 windows,
    // 16 streams): the windows share the cache and a consumed read-ahead shard is dropped, so the members read
    // little more than what is asked for.
    {
        constexpr std::uint32_t streams = 8;
        constexpr std::size_t per_zone = 192_KiB;
        auto rig = large_rig({raid_layout::stripe, 4}, streams + 3);
        std::vector<std::shared_ptr<native_io_counts>> counts;
        for (auto& d : rig.devices)
        {
            counts.push_back(std::make_shared<native_io_counts>());
            d = std::make_shared<counted_zoned_device>(d, counts.back());
        }
        array_options options;
        options.stripe_cache_bytes = 64_KiB;
        options.readahead_window = 8_KiB;
        options.read_inflight_bytes = 64_KiB;
        stripe_array a(rig.metadata.create(), rig.devices, streams + 1, unit, false, options);
        const auto data = pattern(per_zone, 6);
        for (std::uint32_t z = 0; z < streams; ++z)
        {
            a.append(z, data);
        }
        a.flush();
        const auto reports = a.report_zones();
        std::size_t before = 0;
        for (const auto& c : counts)
        {
            before += c->read;
        }
        for (std::size_t at = 0; at < per_zone; at += unit)
        {
            for (std::uint32_t z = 0; z < streams; ++z)
            {
                check(
                    a.read(reports[z].start + at / 512, blocks(unit))
                        == byte_buffer(
                            data.begin() + static_cast<std::ptrdiff_t>(at),
                            data.begin() + static_cast<std::ptrdiff_t>(at + unit)
                        ),
                    "an interleaved stream reads its bytes"
                );
            }
        }
        std::size_t read = 0;
        for (const auto& c : counts)
        {
            read += c->read;
        }
        const auto demanded = std::size_t{streams} * per_zone;
        std::cout << "  8 streams: members read " << (read - before) * 100 / demanded << "% of demand, "
                  << a.read_stats().cache_hits << " hits, " << a.read_stats().prefetched << " read ahead\n";
        check((read - before) * 10 <= demanded * 11, "eight streams read at most 110% of what they ask for");
        check(a.read_stats().cache_hits * 2 > demanded / unit, "most of their reads are read-ahead hits");
    }
}

// Refill a long stream from both mirrors across a cached gap ahead of demand.
// Each physical byte should be read only once.
static void exercise_mirror_stream(bool nearby)
{
    const raid_config config{raid_layout::raid10, 4};
    native_rig rig(config);
    for (std::uint32_t i = 0; i < config.members; ++i)
    {
        rig.media[i] = std::make_shared<zoned_media_image>(
            "disk-" + std::to_string(i),
            physical_geometry{512, 16384, 16384, 0, 0},
            6
        );
    }
    array_options policy;
    policy.nearby_mirror_reads = nearby;
    auto data = pattern(16_MiB, 9);
    for (std::size_t i = 0; i < data.size(); i += 64_KiB)
    {
        data[i] = static_cast<std::uint8_t>(i / 64_KiB);
    }
    for (const bool missing : {false, true})
    {
        rig.restart(missing ? std::set<std::uint32_t>{0} : std::set<std::uint32_t>{});
        std::array<std::shared_ptr<native_io_counts>, 4> counts;
        rig.devices.clear();
        for (std::size_t i = 0; i < counts.size(); ++i)
        {
            counts[i] = std::make_shared<native_io_counts>();
            if (rig.simulated[i])
            {
                rig.devices.push_back(std::make_shared<counted_zoned_device>(rig.simulated[i], counts[i]));
            }
        }
        auto read_stream = [&](stripe_array& a)
        {
            // Probing many unrelated offsets before fio used to leave every
            // stream slot occupied, permanently capping read-ahead at 2 MiB.
            for (unsigned i = 0; i < 16; ++i)
            {
                (void)a.read(blocks(16_MiB) + 8 * i, 1);
            }
            for (const auto& c : counts)
            {
                c->read = 0;
            }
            for (std::size_t at = 0; at < data.size(); at += 1_MiB)
            {
                const auto bytes = a.read(at / 512, blocks(1_MiB));
                check(std::ranges::equal(bytes, std::span(data).subspan(at, 1_MiB)), "mirror stream bytes");
            }
            check(a.read_stats().degraded == 0, "no decode needed on a usable pair");
            for (std::size_t i = 0; i < 2; ++i)
            {
                const auto primary = counts[i]->read;
                const auto replica = counts[i + 2]->read;
                check(primary + replica == data.size() / 2, "no duplicate mirror I/O");
                if (missing && i == 0)
                {
                    check(primary == 0, "a missing mirror is never scheduled");
                }
                else
                {
                    check(std::min(primary, replica) >= 1_MiB, "a long refill uses both idle copies");
                }
            }
        };
        if (!missing)
        {
            stripe_array a(rig.metadata.create(), rig.devices, 4, 64_KiB, false, policy);
            for (std::size_t at = 0; at < data.size(); at += 1_MiB)
            {
                a.append(0, std::span(data).subspan(at, 1_MiB));
            }
            a.flush();
            read_stream(a);
            a.close();
        }
        else
        {
            stripe_array a(checkpoint_store::assemble(rig.metadata.devices), rig.devices, policy);
            read_stream(a);
        }
        // Replay on a cold array. Every other full-stripe request arrives
        // before its predecessor. There are no adjacent forward submissions.
        for (bool reverse : {false, true})
        {
            stripe_array a(checkpoint_store::assemble(rig.metadata.devices), rig.devices, policy);
            for (const auto& c : counts)
            {
                c->read = 0;
            }
            constexpr auto request = 128_KiB;
            const auto n = data.size() / request;
            for (std::size_t i = 0; i < n; ++i)
            {
                const auto at = (reverse ? n - 1 - i : (i ^ 1U)) * request;
                auto bytes = a.read(blocks(at), blocks(request));
                check(
                    std::ranges::equal(bytes, std::span(data).subspan(at, request)),
                    "disordered mirror stream bytes"
                );
            }
            check((a.read_stats().prefetched == 0) == reverse, "only forward progress may train mirror refill");
            for (std::size_t i = 0; i < 2; ++i)
            {
                const auto primary = counts[i]->read;
                const auto replica = counts[i + 2]->read;
                check(primary + replica == data.size() / 2, "no repeated reads of consumed shards");
                if (!reverse && (!missing || i != 0))
                {
                    check(std::min(primary, replica) >= 1_MiB, "disordered forward stream shares its refills");
                }
            }
        }
        if (!missing)
        {
            stripe_array a(checkpoint_store::assemble(rig.metadata.devices), rig.devices, policy);
            constexpr auto request = 128_KiB;
            // The third forward request bridges a previously observed fragment.
            // Reject corrupt data from both copies. The failed bridge cannot
            // mask the gap on retry, even after the cursor has moved beyond it.
            for (auto i : {1U, 0U, 3U, 2U, 5U})
            {
                (void)a.read(blocks(i * request), blocks(request));
            }
            counts[0]->bad_shard = true;
            counts[2]->bad_shard = true;
            rejects([&] { (void)a.read(blocks(4 * request), blocks(request)); });
            counts[0]->bad_shard = false;
            counts[2]->bad_shard = false;
            for (std::size_t at = 4 * request; at < data.size(); at += request)
            {
                auto bytes = a.read(blocks(at), blocks(request));
                check(std::ranges::equal(bytes, std::span(data).subspan(at, request)), "retry after corrupt gap");
            }
        }
    }
    rig.restart();
    auto options = policy;
    options.read_inflight_bytes = 3_MiB;
    options.readahead_window = 2_MiB;
    stripe_array limited(checkpoint_store::assemble(rig.metadata.devices), rig.devices, options);
    for (std::size_t at = 0; at < data.size(); at += 1_MiB)
    {
        auto bytes = limited.read(at / 512, blocks(1_MiB));
        check(std::ranges::equal(bytes, std::span(data).subspan(at, 1_MiB)), "optional mirror refill can be dropped");
    }
    const auto stats = limited.read_stats();
    check(stats.prefetch_dropped && stats.prefetched, "charge the second span to the same in-flight limit");
}

void native_raid10_stream()
{
    exercise_mirror_stream(false);
    exercise_mirror_stream(true);
}

// RAID10 (8): the copy with fewer reads in flight; on a tie the copy whose last read ends where this one
// starts, else the one the stripe's parity names. A missing member or pending target is never chosen.
static void exercise_mirror_choice(bool nearby)
{
    const raid_config config{raid_layout::raid10, 4};
    constexpr std::size_t unit = 1024;
    const auto stripe = 2 * unit;
    auto rig = large_rig(config);
    std::vector<std::shared_ptr<native_io_counts>> counts;
    for (auto& d : rig.devices)
    {
        counts.push_back(std::make_shared<native_io_counts>());
        d = std::make_shared<counted_zoned_device>(d, counts.back());
    }
    array_options options;
    options.nearby_mirror_reads = nearby;
    options.stripe_cache_bytes = 0; // every read reaches a member
    // A thread per member: inline queues run every member's I/O under one engine lock.
    options.io = std::make_shared<io::engine>(io::backend::threads);
    stripe_array a(rig.metadata.create(), rig.devices, 4, unit, false, options);
    const auto data = pattern(16 * stripe, 5);
    a.append(0, data);
    a.flush();
    // Reads of data shard 0 of `s`, one block: which of members 0 and 2 served it.
    auto served = [&](std::size_t s)
    {
        const auto r0 = counts[0]->reads;
        const auto r2 = counts[2]->reads;
        check(
            a.read(s * stripe / 512, 1)
                == byte_buffer(
                    data.begin() + static_cast<std::ptrdiff_t>(s * stripe),
                    data.begin() + static_cast<std::ptrdiff_t>(s * stripe + 512)
                ),
            "a RAID10 read returns its slice"
        );
        check(counts[0]->reads - r0 + counts[2]->reads - r2 == 1, "a one-shard read reads one copy");
        return counts[0]->reads != r0 ? 0U : 2U;
    };
    check(served(1) == 2, "on a tie the stripe's parity picks the copy");
    check(served(2) == 2, "on a tie the copy whose last read ends here wins (locality)");
    check(served(4) == 0, "with no locality the stripe's parity picks the copy again");
    check(served(7) == (nearby ? 0U : 2U), "a short idle jump uses the nearer copy only on request");
    // Load: a read held inside member 0 makes the next read of the same shard take member 2.
    std::mutex mutex;
    std::condition_variable cv;
    bool inside = false;
    bool go = false;
    counts[0]->before_read = [&]
    {
        std::unique_lock lock(mutex);
        if (inside)
        {
            return; // only the first read waits
        }
        inside = true;
        cv.notify_all();
        cv.wait(lock, [&] { return go; });
    };
    std::thread held([&] { (void)a.read(6 * stripe / 512, 1); });
    {
        std::unique_lock lock(mutex);
        check(cv.wait_for(lock, 30s, [&] { return inside; }), "the first read waits inside member 0");
    }
    check(served(6) == 2, "the copy with fewer reads in flight wins");
    {
        const std::scoped_lock lock(mutex);
        go = true;
        cv.notify_all();
    }
    held.join();
    if (nearby)
    {
        check(served(13) == 2, "equal distances preserve the usual tie breaker");
        // Member 0 is now closer. A multi-shard demand must retain the
        // usual stream placement on member 2, even with the policy on.
        auto reads = counts[2]->reads;
        const auto run = a.read(5 * stripe / 512, blocks(stripe));
        check(
            counts[2]->reads == reads + 1 && std::ranges::equal(run, std::span(data).subspan(5 * stripe, stripe)),
            "a full stripe keeps its ordinary placement and data"
        );

        // The nearer copy of stripe 15 is member 0, despite odd parity.
        const auto band = a.zone_bands()[0];
        damage(rig, band, 0, 15, unit);
        const auto before = a.read_stats().degraded;
        const auto recovered = a.read(15 * stripe / 512, 1);
        check(
            a.read_stats().degraded == before + 1
                && std::ranges::equal(recovered, std::span(data).subspan(15 * stripe, 512)),
            "bad nearby data must use verified recovery"
        );
        damage(rig, band, 2, 15, unit);
        rejects([&] { (void)a.read(15 * stripe / 512, 1); });
        damage(rig, band, 0, 15, unit);
        damage(rig, band, 2, 15, unit);

        check(served(1) == 2, "the other copy can be closer");
        for (unsigned i = 0; i < 32; ++i)
        {
            check(served(14) == 0, "stale-head refresh does not move short bursts");
        }
        check(served(15) == 0, "continue exact adjacency even during refresh");
        check(served(12) == 2, "a displaced hot set refreshes the other copy");
    }
    a.close();
    // A missing member: its copies are never chosen, so nothing is decoded.
    rig.restart({0});
    for (auto& d : rig.devices)
    {
        d = std::make_shared<counted_zoned_device>(d, std::make_shared<native_io_counts>());
    }
    array_options missing;
    missing.nearby_mirror_reads = nearby;
    stripe_array degraded(checkpoint_store::assemble(rig.metadata.devices), rig.devices, missing);
    check(std::ranges::equal(degraded.read(0, 1), std::span(data).first(512)), "single read skips the missing member");
    check(degraded.read(0, blocks(data.size())) == data, "RAID10 reads the surviving copies");
    check(degraded.read_stats().degraded == 0, "a missing copy is skipped, not decoded");
}

void native_raid10_choice()
{
    exercise_mirror_choice(false);
    exercise_mirror_choice(true);
}

// Reads hold no lock across their member I/O (6.2, S1-15): a reset, a FLUSH, staging and a replacement run
// while a read is held after its snapshot. A read racing a reset is redone against the new generation
// (zeros or new bytes, never the old ones); its pin keeps the old band from being reset under it (B1).
void native_read_races()
{
    const raid_config config{raid_layout::raid5, 4};
    constexpr std::size_t unit = 1024;
    const auto stripe = 3 * unit;
    {
        auto rig = large_rig(config, 8);
        hold h;
        stripe_array a(rig.metadata.create(), rig.devices, 4, unit, false, hooked(h));
        const auto old = pattern(10 * stripe + 512, 1);
        a.append(0, old);
        a.flush();
        const auto band = a.zone_bands()[0];
        byte_buffer seen;
        h.arm("read.issued");
        std::thread reader([&] { seen = a.read(0, blocks(old.size())); });
        h.wait_reached();
        a.manage(0, zone_op::reset); // its commit takes L4 exclusive: the read holds no lock now
        check(rig.devices[0]->report_zone(band).wp != 0, "B1: a band a read pinned is not reset under it");
        const auto fresh = pattern(3 * stripe, 2);
        a.append(0, fresh);
        h.release();
        reader.join();
        check(
            seen == joined(fresh, byte_buffer(old.size() - fresh.size())),
            "a read racing a reset is redone against the new generation"
        );
        check(a.read_stats().retries >= 1, "the raced read was redone");
        a.manage(0, zone_op::close); // its reclaim resets the band, unpinned now
        check(rig.devices[0]->report_zone(band).wp == 0, "the band is reset once no read pins it");

        // Staging and a FLUSH under a held read: it returns its snapshot, the next read the newest bytes.
        const auto base = pattern(4 * stripe + 512, 3);
        const auto start = a.report_zones()[1].start;
        a.append(1, base);
        h.arm("read.issued");
        std::thread staged([&] { seen = a.read(start, blocks(base.size() + 2 * stripe)); });
        h.wait_reached();
        const auto more = pattern(2 * stripe, 4);
        a.append(1, more);
        a.flush();
        h.release();
        staged.join();
        check(seen == joined(base, byte_buffer(2 * stripe)), "a read returns the bytes completed at its snapshot");
        check(
            a.read(start, blocks(base.size() + more.size())) == joined(base, more),
            "the next read sees the newest bytes"
        );

        // The cache's keys and CRCs: a held one-block read caches the old generation's shard when it resumes;
        // the redone read must not take it for the new bytes at the same place.
        const auto third = a.report_zones()[2].start;
        a.append(2, pattern(6 * stripe, 7));
        a.flush();
        h.arm("read.issued");
        std::thread partial([&] { seen = a.read(third + 1, 1); });
        h.wait_reached();
        a.manage(2, zone_op::reset);
        const auto renewed = pattern(6 * stripe, 8);
        a.append(2, renewed);
        a.flush();
        h.release();
        partial.join();
        check(
            seen == byte_buffer(renewed.begin() + 512, renewed.begin() + 1024),
            "a redone read never takes the old generation's cached shard"
        );

        // A maintenance step is a job: it waits for a held read.
        a.begin_maintenance(stripe_maintenance_kind::rebalance);
        job_waits_for_read(a, h, start, joined(base, more), [&] { (void)a.step_maintenance(); });
        for (int step = 0; !a.step_maintenance(); ++step)
        {
            check(step < 10000, "the relocation terminates");
        }
        check(a.read(start, blocks(base.size() + more.size())) == joined(base, more), "reads after the relocation");
        check(a.read(third, blocks(renewed.size())) == renewed, "the renewed zone reads after the relocation");
    }
    // A replacement drains requests: it waits for the held read, and the new roster drops the cache.
    native_rig source({raid_layout::raid5, 3});
    const auto data = pattern(std::size_t{12} * unit + 512, 5);
    {
        stripe_array a(source.metadata.create(), source.devices, 2, unit);
        a.append(0, data);
        a.close();
    }
    native_replacement_rig rig(source);
    hold h;
    auto a = std::make_unique<stripe_array>(
        checkpoint_store::assemble(rig.base.metadata.devices),
        rig.base.devices,
        hooked(h)
    );
    (void)a->read(1, 1);
    check(a->read_stats().cached_bytes > 0, "a partial read caches its shard");
    job_waits_for_read(*a, h, 0, data, [&] { a->begin_replacement(rig.replacements); });
    check(a->read_stats().cached_bytes == 0, "a new roster drops the stripe cache");
    while (!a->writable())
    {
        check(!a->step_rebuild(1024), "metadata enrollment comes first");
    }
    // A rebuild quantum is a job too.
    job_waits_for_read(*a, h, 0, data, [&] { (void)a->step_rebuild(1024); });
    check(a->read(0, blocks(data.size())) == data, "reads during the rebuild skip its targets");
    finish_native_rebuild(*a);
    check(a->read(0, blocks(data.size())) == data, "reads after the rebuild");
}
} // namespace tau::shora::test
