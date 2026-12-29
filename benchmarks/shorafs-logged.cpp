// RFC 0047. One serialized caller, a mirror and one sparse log leg.
#include <tau/shora/fs/logged_session.hpp>
#include "../tests/support/v9.hpp"

#include <chrono>
#include <iostream>
#include <random>

namespace
{
using namespace tau::shora;
using namespace tau::shora::test;
using clock_type = std::chrono::steady_clock;
constexpr auto page = write_log::block_bytes;
constexpr unsigned physical = 7;

struct traffic
{
    std::uint64_t writes = 0, bytes = 0;

    void add(std::size_t n)
    {
        ++writes;
        bytes += n;
    }
};

struct sample
{
    traffic data, tails, index, map, journal, preparations, certificates, log, copies;
    std::uint64_t pages = 0, edits = 0, carried = 0, oldest = 0, refusals = 0;
    std::int64_t pause = 0;

    void observe(v9_rig& rig, v9_device& leg, stripe_journal_layout layout)
    {
        leg.observe_write = [&](auto, auto n) { log.add(n); };
        for (auto& member : rig.simulated)
        {
            member->data.observe_write = [&](auto, auto n) { data.add(n); };
        }
        for (auto& dev : rig.metadata.simulated)
        {
            dev->observe_write = [this, layout](std::uint64_t at, std::size_t n)
            {
                using store = checkpoint_store;
                if (at < store::media_size)
                {
                    (at % store::bank_size ? preparations : certificates).add(n);
                    return;
                }
                // V9 mirror with 4 KiB units. Two 8 KiB tail slots per
                // band. Checksum and filesystem indexes flank journal + map.
                at -= store::media_size;
                const auto start = layout.region_offset;
                const auto end = start + layout.region_bytes;
                const auto limit = end + stripe_array::map_region_size(physical);
                const auto classify = [&](auto pos) -> traffic&
                {
                    if (pos < physical * 16_KiB)
                    {
                        return tails;
                    }
                    if (pos < start || pos >= limit)
                    {
                        return index;
                    }
                    return pos < end ? journal : map;
                };
                check(&classify(at) == &classify(at + n - 1), "mixed metadata command");
                classify(at).add(n);
            };
        }
    }

    void print(std::size_t bytes, std::string_view trace, unsigned budget) const
    {
        std::cout << bytes / 1024 << ',' << trace << ',' << budget << ',' << edits << ',' << pages;
        traffic total;
        for (const auto& kind : {data, tails, index, map, journal, preparations, certificates})
        {
            total.writes += kind.writes;
            total.bytes += kind.bytes;
            std::cout << ',' << kind.writes << ',' << kind.bytes;
        }
        std::cout << ',' << total.writes << ',' << total.bytes << ',' << log.writes << ',' << log.bytes << ','
                  << carried << ',' << copies.writes << ',' << copies.bytes << ',' << refusals << ',' << pause << ','
                  << oldest << '\n';
    }
};

void trial(std::size_t bytes, std::string_view trace, unsigned budget)
{
    const bool mixed = trace == "mixed" || trace == "probe";
    const auto capacity = mixed ? 256U : 1024U;
    v9_rig rig({raid_layout::mirror, 2}, physical, 16_MiB, {4096, capacity, capacity, 2, 4});
    stripe_journal_layout layout;
    byte_buffer expected;
    {
        auto array = rig.create(5, page);
        layout = array->journal_layout();
        array->create_volume("vol", 5);
        shora_fs fs(*array, "vol", shora_fs::mode::format, mixed ? 160 : 512, 3);
        const auto ino = fs.create("base").ino;
        if (trace == "random")
        {
            expected.resize(1_MiB, 77);
            for (std::size_t at = 0; at < expected.size(); at += 64_KiB)
            {
                fs.write(ino, at, std::span(expected).subspan(at, 64_KiB));
            }
        }
        else if (mixed)
        {
            expected.resize(4096);
            expected.resize(9_KiB, 77);
            fs.write(ino, 4096, std::span(expected).subspan(4096));
        }
        fs.sync();
    }
    rig.restart();
    const zoned_file_set members{rig.metadata.devices, rig.devices};
    const auto leg = std::make_shared<v9_device>(std::make_shared<v9_media>("log-0", bytes), rig.metadata.scheduler);
    const write_log::devices logs{leg, nullptr};
    const auto binding = write_log_fence::bind(members, "vol", logs, write_log_fence::mode::single);
    sample result;
    std::uint64_t tick = 0;
    {
        auto now = [&] { return static_cast<std::int64_t>(tick) * 1000000; };
        logged_session fs(members, "vol", logs, logged_session::mode::writable, {}, now);
        result.observe(rig, *leg, layout);
        const auto service = [&](bool force, bool full)
        {
            // All frames are synced and these traces have no kills.
            // Even a consumed predecessor leaves its age on the next image.
            write_log::inspect(
                binding,
                logs,
                {},
                [&](const auto&, auto, auto frame)
                {
                    for (const auto& p : frame.subspan(1))
                    {
                        result.oldest = std::max(result.oldest, tick - p.dirty_since / 1000000);
                    }
                }
            );
            const auto before = result.log;
            const auto start = clock_type::now();
            const auto step = full ? fs.drain() : fs.drain_step(budget, force);
            const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(clock_type::now() - start);
            result.pause = std::max<std::int64_t>(result.pause, elapsed.count());
            result.edits += step.edits;
            result.pages += step.pages;
            result.carried += step.carried;
            // No pending user group. Only copies and floor updates
            // write the log here. Charge rollover to the issuing group.
            result.copies.writes += result.log.writes - before.writes - 2 * step.edits;
            result.copies.bytes += result.log.bytes - before.bytes - 2 * page * step.edits;
            check(!force || step.edits, "no pressure relief");
        };
        const auto issue = [&](auto request)
        {
            for (;;)
            {
                try
                {
                    request();
                    fs.sync();
                    return;
                }
                catch (const error& e)
                {
                    if (e.code != errc::no_space || fs.stats().applied == fs.stats().visible)
                    {
                        throw;
                    }
                    ++result.refusals;
                    service(true, !budget);
                }
            }
        };
        if (trace == "probe")
        {
            for (unsigned n : {1U, 1U, 8U, 32U, 64U})
            {
                result = {};
                for (unsigned i = 0; i < n; ++i)
                {
                    ++tick;
                    issue([&] { fs.write(2, i * 8_KiB, byte_buffer(page, 42)); });
                }
                service(true, false);
                result.print(bytes, trace, budget);
            }
            return;
        }
        std::mt19937 rng(47); // NOLINT(bugprone-random-generator-seed) Reproduce the same trace.
        for (unsigned i = 0; i < 800; ++i)
        {
            ++tick;
            const byte_buffer payload(trace == "append" ? 512 : page, static_cast<std::uint8_t>(tick));
            if (trace == "files")
            {
                issue([&] { fs.create(std::to_string(i)); });
                issue([&] { fs.write(i + 3, 0, payload); });
            }
            else
            {
                auto at = expected.size();
                if (mixed)
                {
                    at = i % 5 < 4 ? (i % 5) * page : (4 + (i / 5) * 37 % 160) * 8_KiB;
                }
                else if (trace == "random")
                {
                    at = rng() % 256 * page;
                }
                issue([&] { fs.write(2, at, payload); });
                expected.resize(std::max(expected.size(), at + payload.size()));
                std::ranges::copy(payload, std::span(expected).subspan(at).begin());
            }
            if (tick % 40 == 0)
            {
                service(false, !budget);
            }
        }
        service(false, true);
        check(fs.stats().visible == fs.stats().applied, "unpaid write-back debt");
    }
    result.print(bytes, trace, budget);
    write_log_fence::detach(members, "vol", logs);
    auto cold = rig.open(false);
    const shora_fs fs(*cold, "vol", shora_fs::mode::check);
    check(fs.read(2, 0, expected.size() + 1) == expected, "bad detached file");
    if (trace == "files")
    {
        for (unsigned i = 0; i < 800; ++i)
        {
            const auto ino = require_value(fs.lookup(std::to_string(i)), errc::corrupt, "lost name").ino;
            check(
                fs.read(ino, 0, page + 1) == byte_buffer(page, static_cast<std::uint8_t>(i + 1)),
                "bad detached file"
            );
        }
    }
}
} // namespace

int main()
try
{
    std::cout << std::unitbuf << "log_KiB,trace,budget,edits,pages";
    for (const auto* kind :
         {"data", "tails", "index", "map", "journal", "preparations", "certificates", "member", "log"})
    {
        std::cout << ',' << kind << "_writes," << kind << "_bytes";
    }
    std::cout << ",copies,copy_writes,copy_bytes,refusals,max_service_us,oldest_ms\n";
    trial(4_MiB, "probe", 64);
    for (auto bytes : {768_KiB, 4_MiB, 32_MiB})
    {
        for (const auto* trace : {"mixed", "random", "append", "files"})
        {
            for (auto budget : {0U, 12U, 64U})
            {
                trial(bytes, trace, budget);
            }
        }
    }
}
catch (const std::exception& e)
{
    std::cerr << e.what() << '\n';
    return 1;
}
