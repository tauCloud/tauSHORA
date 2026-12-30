#include <tau/shora/fs/logged_session.hpp>
#include "../support/cases.hpp"
#include "../support/v9.hpp"

namespace tau::shora::test
{
namespace
{
using mode = logged_session::mode;
using policy = power_cut_policy;
constexpr auto page = 4_KiB;
constexpr unsigned large = 8192;

struct installation
{
    v9_rig rig;
    std::array<std::shared_ptr<v9_media>, 2> media;
    std::array<std::shared_ptr<v9_device>, 2> legs;
    write_log::binding binding;

    explicit installation(raid_layout layout)
        : rig({layout, 4}, 7, 128_MiB, {4096, 4096, 4096, 0, 0})
    {
        {
            auto array = rig.create(5, 64_KiB);
            array->create_volume("vol", 5);
            shora_fs fs(*array, "vol", shora_fs::mode::format, 12288, 3);
            fs.create("file");
            fs.sync();
        }
        rig.restart();
        for (unsigned i = 0; i < 2; ++i)
        {
            media[i] = std::make_shared<v9_media>("leg" + std::to_string(i), 4_GiB);
            legs[i] = std::make_shared<v9_device>(media[i], rig.metadata.scheduler);
        }
        binding = write_log_fence::bind(members(), "vol", logs());
        logged_session fs(members(), "vol", logs(), mode::writable);
        fs.rename("file", "seed");
        fs.drain();
    }

    installation(const installation& live, policy how, std::size_t seed = 0)
        : rig(live.rig.fork(how, seed))
        , binding(live.binding)
    {
        for (unsigned i = 0; i < 2; ++i)
        {
            media[i] = std::make_shared<v9_media>(*live.media[i]);
            live.legs[i]->cut_into(*media[i], how, device_seed(seed, 2, i));
            legs[i] = std::make_shared<v9_device>(media[i], rig.metadata.scheduler);
        }
    }

    zoned_file_set members() const
    {
        return {rig.metadata.devices, rig.devices};
    }

    write_log::devices logs() const
    {
        return {legs[0], legs[1]};
    }
};

void scatter(logged_session& fs, unsigned count, unsigned pass)
{
    for (unsigned i = 0; i < count; ++i)
    {
        const auto pos = i * 7919U % count;
        fs.write(2, pos * 2ULL * page, byte_buffer(page, static_cast<std::uint8_t>(1 + (pos + pass) % 251)));
    }
    fs.sync();
}

void verify(const logged_session& fs, unsigned count, unsigned pass)
{
    check(fs.stat(2)->allocated == count * page, "bad allocation after installation");
    for (unsigned pos = 0; pos < count; ++pos)
    {
        auto want = byte_buffer(page, static_cast<std::uint8_t>(1 + (pos + pass) % 251));
        if (pos + 1 < count)
        {
            want.resize(2 * page);
        }
        check(fs.read(2, pos * 2ULL * page, 2 * page) == want, "lost scattered page or hole");
    }
}

void step(logged_session& fs, unsigned count)
{
    std::mutex mutex;
    std::unique_lock guard(mutex);
    const auto result = fs.background_step(guard, fs.background_budget(), count != large);
    check(result.pages == count && result.edits == 1 && result.appends == 1 && !result.carried, "short large turn");
    check(fs.stats().applied == fs.stats().visible && !fs.stats().reserved_pages, "incomplete retirement");
}
} // namespace

void logged_install_tests()
{
    if (per_request_durability)
    {
        return;
    }
    const installation disk(raid_layout::raid10);
    {
        const installation warm(disk, policy::drop_all);
        logged_session fs(warm.members(), "vol", warm.logs(), mode::writable);
        for (unsigned i = 0; i < 32; ++i)
        {
            fs.write(2, i * page, byte_buffer(page, 1));
            fs.write(2, i * page, byte_buffer(page, 2));
        }
        for (unsigned i = 32; i < 160; ++i)
        {
            fs.write(2, i * page, byte_buffer(page, 3));
        }
        std::mutex mutex;
        std::unique_lock guard(mutex);
        unsigned placed = 0;
        for (unsigned turn = 0; turn < 5 && placed < 128; ++turn)
        {
            const auto result = fs.background_step(guard, fs.background_budget());
            placed += result.pages;
            check(fs.stats().retained_bytes == 32 * page, "forced a hot prefix below pressure");
        }
        check(placed == 128, "hot prefix stalled cold placement");
    }
    {
        logged_session fs(disk.members(), "vol", disk.logs(), mode::writable);
        // End the last rewrite exactly at the evacuation reserve. Each
        // full-zone rewrite must spend only its outstanding charges.
        for (unsigned pass = 0; pass < 4; ++pass)
        {
            scatter(fs, large, pass);
            const auto before = fs.stats();
            check(
                before.reserved_pages == large && before.free_pages == (3ULL - pass) * large,
                "wrong charge before installation"
            );
            const auto first = disk.rig.metadata.scheduler->events;
            std::array<std::uint64_t, 4> reads{};
            for (unsigned m = 0; m < 4; ++m)
            {
                reads[m] = disk.rig.metadata.simulated[m]->reads + disk.rig.simulated[m]->data.reads;
            }
            step(fs, large);
            check(fs.stats().free_pages == before.free_pages, "wrong space after retirement");
            const auto& trace = disk.rig.metadata.scheduler->trace;
            for (unsigned m = 0; m < 4; ++m)
            {
                const auto prefix = "disk-" + std::to_string(m);
                const auto commands = [&](const std::string& op)
                {
                    return std::ranges::count_if(
                        std::span(trace).subspan(first),
                        [&](const auto& event) { return event.starts_with(prefix + op); }
                    );
                };
                const auto total = disk.rig.metadata.simulated[m]->reads + disk.rig.simulated[m]->data.reads - reads[m];
                check(
                    commands(":advance-wp") == 8 && commands(":write:") <= 14 && total <= 16,
                    "large turn I/O amplification"
                );
                // The bare sparse simulator has two separate flush domains.
                check(commands(":flush") == 2 && commands(":fua:") == 1, "extra checkpoint barrier");
            }
        }
        try
        {
            fs.write(2, 0, byte_buffer(page, 7));
            check(false, "overcommitted last zone");
        }
        catch (const error& e)
        {
            check(e.code == errc::no_space, "wrong admission error");
        }
    }
    const installation cold(disk, policy::drop_all);
    logged_session fs(cold.members(), "vol", cold.logs(), mode::writable);
    check(!fs.stats().free_pages, "lost evacuation reserve on restart");
    verify(fs, large, 3);
}

void logged_install_cuts(unsigned layout)
{
    if (per_request_durability)
    {
        return;
    }
    constexpr std::array layouts{raid_layout::raid10, raid_layout::raid5, raid_layout::raid6};
    constexpr unsigned count = 2048;
    const installation base(layouts.at(layout));
    {
        logged_session fs(base.members(), "vol", base.logs(), mode::writable);
        scatter(fs, count, 0);
        step(fs, count);
        scatter(fs, count, 1);
    }
    // Both legs have acknowledged the new bytes. The first cut is
    // immediately before any member write, the last at the second head.
    const installation control(base, policy::drop_all);
    std::size_t first = 0;
    {
        logged_session fs(control.members(), "vol", control.logs(), mode::writable);
        first = control.rig.metadata.scheduler->events;
        step(fs, count);
    }
    const auto& trace = control.rig.metadata.scheduler->trace;
    for (const auto* leg : {"leg0:fua:", "leg1:fua:"})
    {
        check(
            std::ranges::count_if(std::span(trace).subspan(first), [&](const auto& e) { return e.starts_with(leg); })
                == 2,
            "missing release phase"
        );
    }
    for (auto site = first; site < trace.size(); ++site)
    {
        for (auto fault : {fault_kind::crash_before, fault_kind::crash_after, fault_kind::torn, fault_kind::dropped})
        {
            const installation live(base, policy::drop_all);
            auto& scheduler = *live.rig.metadata.scheduler;
            scheduler.plan = fault_plan{site, fault, 513};
            try
            {
                logged_session fs(live.members(), "vol", live.logs(), mode::writable);
                step(fs, count);
                check(false, "missed large install cut");
            }
            catch (const power_cut_event&)
            {
                check(scheduler.events == site + 1, "wrong install cut");
            }
            for (auto how : {policy::drop_all, policy::persist_all, policy::prefix, policy::random_subset})
            {
                const installation cold(live, how, site + 13);
                logged_session fs(cold.members(), "vol", cold.logs(), mode::writable);
                verify(fs, count, 1);
                const auto stats = fs.stats();
                check(
                    (stats.reserved_pages == 0 || stats.reserved_pages == count)
                        && write_log::inspect(cold.binding, cold.logs()).selected.floor.lsn == stats.applied,
                    "partial install or early release"
                );
                if (how == policy::drop_all && fault == fault_kind::crash_before)
                {
                    fs.drain();
                    verify(fs, count, 1);
                    fs.audit();
                }
            }
        }
    }
    std::cout << trace.size() - first << " sites, " << (trace.size() - first) * 16 << " images\n";
}
} // namespace tau::shora::test
